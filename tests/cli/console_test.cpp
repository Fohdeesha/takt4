#include "core/output/link_session.hpp"

#include "cli/console.hpp"
#include "cli/service.hpp"
#include "support/link_network.hpp"
#include "support/scoped_env.hpp"
#include "support/temp_dir.hpp"

#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdlib>
#include <functional>
#include <string>
#include <thread>

namespace {

std::atomic<int> g_previousCalls{0};
void previousHandler(int) {
    g_previousCalls.fetch_add(1);
}

} // namespace

TEST_CASE("a Ctrl+C while the console is tapping along is a flag, not the end", "[cli]") {
    // `annotate` had no handler, so a Ctrl+C in the middle of tapping
    // killed it and every tap with it. Raised here as the console raises it, with a handler of
    // the caller's own already in place: the process goes on, the flag is up, and the caller's
    // handler is back once the session is over.
    using takt4::cli::Interrupts;
    const auto before = std::signal(SIGINT, previousHandler);
    {
        const Interrupts interrupts;
        CHECK_FALSE(Interrupts::requested());
        REQUIRE(std::raise(SIGINT) == 0);
        CHECK(Interrupts::requested());
        CHECK(g_previousCalls.load() == 0); // the session's, not the caller's
    }
    REQUIRE(std::raise(SIGINT) == 0);
    CHECK(g_previousCalls.load() == 1); // put back
    {
        // A fresh session starts with the flag down.
        const Interrupts again;
        CHECK_FALSE(Interrupts::requested());
    }
    (void)std::signal(SIGINT, before);
}

TEST_CASE("a second Ctrl+C is caught as the first was", "[cli]") {
    // Windows' runtime puts a signal back to its default before
    // it calls the handler, so the second Ctrl+C of an impatient operator ended the process —
    // before annotate wrote its taps, or `track --device` sent the MIDI clock its Stop. What is
    // in force after the first is looked at before a second is raised: with the default there,
    // the second would end this test binary.
    using takt4::cli::Interrupts;
    const auto before = std::signal(SIGINT, previousHandler);
    {
        const Interrupts interrupts;
        REQUIRE(std::raise(SIGINT) == 0);
        REQUIRE(Interrupts::requested());
        const auto inForce = std::signal(SIGINT, SIG_IGN);
        (void)std::signal(SIGINT, inForce);
        CHECK(inForce != SIG_DFL);
        CHECK(inForce != &previousHandler);
        if (inForce != SIG_DFL) {
            REQUIRE(std::raise(SIGINT) == 0);
            CHECK(Interrupts::requested());
        }
    }
    (void)std::signal(SIGINT, before);
}

TEST_CASE("a service manager is told, and nobody is where none asked", "[cli]") {
    using takt4::cli::notifyService;
    {
        const takt4::test::ScopedVariable none("NOTIFY_SOCKET", nullptr);
        CHECK_FALSE(notifyService("READY=1"));
    }
#if defined(__linux__)
    // The service manager's end of it, on both kinds of name it uses.
    const takt4::test::TempDir temp;
    const std::string path = (temp.path() / "notify").string();
    const std::string abstract = "@takt4-notify-" + std::to_string(::getpid());
    for (const std::string& name : {path, abstract}) {
        INFO(name);
        const int in = ::socket(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK, 0);
        REQUIRE(in >= 0);
        sockaddr_un at{};
        at.sun_family = AF_UNIX;
        REQUIRE(name.size() < sizeof(at.sun_path));
        name.copy(at.sun_path, name.size());
        if (name[0] == '@') {
            at.sun_path[0] = '\0';
        }
        const auto size = static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + name.size());
        REQUIRE(::bind(in, reinterpret_cast<const sockaddr*>(&at), size) == 0);
        const takt4::test::ScopedVariable named("NOTIFY_SOCKET", name.c_str());
        CHECK(notifyService("READY=1"));
        char got[64] = {};
        const ssize_t length = ::recv(in, got, sizeof(got), 0);
        CHECK(std::string(got, length > 0 ? static_cast<std::size_t>(length) : 0) == "READY=1");
        ::close(in);
        CHECK_FALSE(notifyService("STOPPING=1")); // gone: said, and nothing comes of it
    }
    // What is no address of either kind, and one too long to be one.
    for (const std::string& name : {std::string("notify"), "/" + std::string(200, 'x')}) {
        const takt4::test::ScopedVariable named("NOTIFY_SOCKET", name.c_str());
        CHECK_FALSE(notifyService("READY=1"));
    }
#endif
}

TEST_CASE("the console sends what it follows to Link", "[cli][link][network]") {
    // The program itself, beside a Link peer that was there first: a DAW already open, whose tempo
    // is its own until takt4 has beats to lead it with.
    takt4::testing::skipWhileLinkIsOnTheNetwork();
    const auto within = [](double seconds, const std::function<bool()>& what) {
        const auto until =
            std::chrono::steady_clock::now() + std::chrono::duration<double>(seconds);
        while (std::chrono::steady_clock::now() < until) {
            if (what()) {
                return true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds{20});
        }
        return what();
    };
    takt4::output::LinkSession daw(97.0);
    daw.enable(true);
    std::this_thread::sleep_for(std::chrono::seconds{1});

    const takt4::test::ScopedVariable open("TAKT4_TEST_SANDBOX", nullptr); // which it would inherit
    std::atomic<int> ended{-1};
    std::thread console([&ended] {
#if defined(_WIN32)
        // The whole line in quotes of its own, which cmd takes off again.
        const std::string line =
            "\"\"" TAKT4_CLI_PATH "\" follow --metronome 123 --link-out --seconds 8 > NUL\"";
#else
        const std::string line =
            "'" TAKT4_CLI_PATH "' follow --metronome 123 --link-out --seconds 8 > /dev/null";
#endif
        ended = std::system(line.c_str());
    });
    const bool met = within(6.0, [&] { return daw.numPeers() >= 1; });
    const bool led = met && within(3.0, [&] { return std::abs(daw.tempoBpm() - 123.0) < 0.01; });
    const double heard = daw.tempoBpm();
    console.join();
    CHECK(ended == 0);
    if (!met) {
        SKIP("the console and this test never found each other: multicast is blocked");
    }
    INFO("the session is at " << heard);
    CHECK(led);
    // And it leaves with nothing left behind but the tempo.
    CHECK(within(6.0, [&] { return daw.numPeers() == 0; }));
    CHECK(std::abs(daw.tempoBpm() - 123.0) < 0.01);
    daw.enable(false);
}
