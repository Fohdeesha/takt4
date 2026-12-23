#include "core/io/atomic_file.hpp"
#include "core/settings/keeper.hpp"
#include "core/settings/settings.hpp"

#include "support/temp_dir.hpp"

#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <future>
#include <iterator>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

using takt4::settings::Keeper;
using takt4::test::TempDir;
using namespace std::chrono_literals;

namespace {

std::string bytesOf(const std::filesystem::path& file) {
    std::ifstream in(file, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), {});
}

void write(const std::filesystem::path& file, std::string_view bytes) {
    std::ofstream out(file, std::ios::binary | std::ios::trunc);
    out << bytes;
}

/// `text` saved, and how it came out.
Keeper::Result saved(Keeper& keeper, std::string text) {
    REQUIRE(keeper.wait(keeper.save(std::move(text)), 5s));
    const std::optional<Keeper::Result> out = keeper.result();
    REQUIRE(out);
    return *out;
}

std::vector<std::filesystem::path> filesIn(const TempDir& dir) {
    std::vector<std::filesystem::path> out;
    for (const auto& entry : std::filesystem::directory_iterator(dir.path())) {
        out.push_back(entry.path());
    }
    return out;
}

} // namespace

TEST_CASE("a save over what somebody else has written keeps theirs beside it",
          "[settings][keeper]") {
    // Two computers running takt4 from one shared folder: one left idle all evening wrote its old
    // show over the one edited on the other when it was closed, without a word.
    const TempDir dir;
    const std::filesystem::path file = dir.path() / "settings.json";
    write(file, "as it was read");
    Keeper keeper;
    keeper.keep(file, "as it was read");
    CHECK_FALSE(keeper.result());

    // Ours over ours, twice: nothing put aside.
    CHECK(saved(keeper, "one").aside.empty());
    CHECK(saved(keeper, "two").aside.empty());
    CHECK(bytesOf(file) == "two");
    CHECK(filesIn(dir).size() == 1);
    CHECK_FALSE(keeper.result()); // each said once

    write(file, "the other computer's show");
    const Keeper::Result over = saved(keeper, "three");
    CHECK(over.ok);
    CHECK(over.text == "three");
    CHECK(bytesOf(file) == "three");
    REQUIRE_FALSE(over.aside.empty());
    CHECK(over.aside.filename().string().rfind("settings.json.other-", 0) == 0);
    CHECK(bytesOf(over.aside) == "the other computer's show");
    // And from there on it is ours again.
    CHECK(saved(keeper, "four").aside.empty());
    CHECK(filesIn(dir).size() == 2);

    // The same show written there by somebody else is no quarrel.
    write(file, "five");
    CHECK(saved(keeper, "five").aside.empty());
    // One that has been taken away is written again.
    std::filesystem::remove(file);
    CHECK(saved(keeper, "six").aside.empty());
    CHECK(bytesOf(file) == "six");
    CHECK(filesIn(dir).size() == 2);
}

TEST_CASE("a save for want of a file leaves one that has turned up as it is",
          "[settings][keeper]") {
    const TempDir dir;
    const std::filesystem::path file = dir.path() / "settings.json";
    Keeper keeper;
    keeper.keep(file, std::nullopt);
    REQUIRE(keeper.wait(keeper.saveIfMissing("nearly empty"), std::chrono::seconds(5)));
    CHECK(bytesOf(file) == "nearly empty");
    write(file, "the real show");
    REQUIRE(keeper.wait(keeper.saveIfMissing("nearly empty"), std::chrono::seconds(5)));
    const std::optional<Keeper::Result> out = keeper.result();
    REQUIRE(out);
    CHECK(out->ok);
    CHECK(out->aside.empty());
    CHECK(bytesOf(file) == "the real show");
    CHECK(filesIn(dir).size() == 1);
    // And a save that is asked for puts it aside, as nothing is known of it.
    REQUIRE_FALSE(saved(keeper, "typed since").aside.empty());
}

TEST_CASE("a file takt4 did not read is put aside by the save that replaces it",
          "[settings][keeper]") {
    const TempDir dir;
    const std::filesystem::path file = dir.path() / "settings.json";
    write(file, "the real show");
    Keeper keeper;
    keeper.keep(file, std::nullopt);
    const Keeper::Result over = saved(keeper, "nearly empty");
    CHECK(over.ok);
    REQUIRE_FALSE(over.aside.empty());
    CHECK(bytesOf(over.aside) == "the real show");
    CHECK(bytesOf(file) == "nearly empty");
}

TEST_CASE("a folder that does not answer holds nobody but the one who writes",
          "[settings][keeper]") {
    // The settings were written on the window's thread: a share that had gone away held PANIC for
    // as long as Windows waits for a server.
    const TempDir dir;
    const std::filesystem::path file = dir.path() / "settings.json";
    std::promise<void> release;
    const std::shared_future<void> released = release.get_future().share();
    std::atomic<int> writes{0};
    Keeper keeper;
    keeper.keep(file, std::nullopt);
    keeper.setWriter([&, released](std::string_view text, const std::filesystem::path& path) {
        ++writes;
        released.wait();
        return takt4::settings::saveText(text, path);
    });
    const auto asked = std::chrono::steady_clock::now();
    const std::uint64_t first = keeper.save("one");
    for (int i = 0; i < 2000 && writes == 0; ++i) {
        std::this_thread::sleep_for(1ms);
    }
    REQUIRE(writes == 1);
    // More meanwhile: only the newest is worth writing.
    (void)keeper.save("two");
    (void)keeper.save("three");
    const std::uint64_t last = keeper.save("four");
    CHECK(keeper.busy());
    CHECK_FALSE(keeper.result());
    CHECK_FALSE(keeper.wait(first, 10ms));
    CHECK(std::chrono::steady_clock::now() - asked < 2s);

    release.set_value();
    REQUIRE(keeper.wait(last, 5s));
    CHECK(writes == 2);
    CHECK(bytesOf(file) == "four");
    CHECK_FALSE(keeper.busy());
    const std::optional<Keeper::Result> out = keeper.result();
    REQUIRE(out);
    CHECK(out->ticket == last);
    CHECK(out->ok);
}

TEST_CASE("the way out does not wait for a folder that never answers", "[settings][keeper]") {
    const TempDir dir;
    auto release = std::make_shared<std::promise<void>>();
    const std::shared_future<void> released = release->get_future().share();
    auto entered = std::make_shared<std::atomic<bool>>(false);
    std::chrono::steady_clock::time_point began;
    {
        Keeper keeper;
        keeper.keep(dir.path() / "settings.json", std::nullopt);
        keeper.setWriter([released, entered](std::string_view, const std::filesystem::path&) {
            *entered = true;
            released.wait();
            return false;
        });
        (void)keeper.save("one");
        for (int i = 0; i < 2000 && !*entered; ++i) {
            std::this_thread::sleep_for(1ms);
        }
        REQUIRE(*entered);
        began = std::chrono::steady_clock::now();
    }
    CHECK(std::chrono::steady_clock::now() - began < 4s);
    release->set_value();
    std::this_thread::sleep_for(100ms); // the thread left behind comes to its end
}

TEST_CASE("a save that fails says why, and the file stands", "[settings][keeper]") {
    const TempDir dir;
    const std::filesystem::path file = dir.path() / "settings.json";
    write(file, "mine");
    Keeper keeper;
    keeper.keep(file, "mine");
    keeper.setWriter([](std::string_view, const std::filesystem::path&) { return false; });
    const Keeper::Result failed = saved(keeper, "more");
    CHECK_FALSE(failed.ok);
    CHECK_FALSE(failed.problem.empty());
    CHECK(bytesOf(file) == "mine");
    keeper.setWriter({});
    CHECK(saved(keeper, "more").ok);
    CHECK(bytesOf(file) == "more");
    // **Over somebody else's, theirs is put back where it was**: moved aside for nothing, it left
    // no settings at all, and the next start was an empty show.
    write(file, "the other computer's show");
    keeper.setWriter([](std::string_view, const std::filesystem::path&) { return false; });
    const Keeper::Result over = saved(keeper, "even more");
    CHECK_FALSE(over.ok);
    CHECK(over.aside.empty());
    CHECK(bytesOf(file) == "the other computer's show");
    CHECK(filesIn(dir).size() == 1);
    // Still theirs, so it is kept beside the save that does come out.
    keeper.setWriter({});
    const Keeper::Result then = saved(keeper, "even more");
    CHECK(then.ok);
    REQUIRE_FALSE(then.aside.empty());
    CHECK(bytesOf(then.aside) == "the other computer's show");
    CHECK(bytesOf(file) == "even more");
    // A folder in its place is not written over, nor moved.
    std::filesystem::remove(file);
    std::filesystem::create_directory(file);
    const Keeper::Result folder = saved(keeper, "again");
    CHECK_FALSE(folder.ok);
    CHECK(folder.problem == "it is a folder, not a file");
    CHECK(std::filesystem::is_directory(file));
}

TEST_CASE("a start waits a moment for a settings file another program has open, and goes on from "
          "the last copy when it stays so",
          "[settings][keeper]") {
#if defined(_WIN32)
    // A sync client or a virus scanner has the file for a second as the computer starts. One try,
    // and takt4 came up on an empty show, and SAVE then put that over the real one.
    const TempDir dir;
    const std::filesystem::path file = dir.path() / "settings.json";
    takt4::settings::Settings rig;
    rig.machine.deviceName = "the rig";
    REQUIRE(takt4::settings::save(rig, file));
    (void)takt4::settings::openAtStartup(file, file); // the copy
    rig.machine.deviceName = "the rig, later";
    REQUIRE(takt4::settings::save(rig, file));
    const auto hold = [&file] {
        const HANDLE held = CreateFileW(file.c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING,
                                        FILE_ATTRIBUTE_NORMAL, nullptr);
        REQUIRE(held != INVALID_HANDLE_VALUE);
        return held;
    };
    SECTION("let go of in time") {
        const HANDLE held = hold();
        std::thread later([held] {
            std::this_thread::sleep_for(300ms);
            CloseHandle(held);
        });
        const takt4::settings::Startup start = takt4::settings::openAtStartup(file, file);
        later.join();
        CHECK(start.settings.machine.deviceName == "the rig, later");
        CHECK(start.notice.empty());
        CHECK(start.writable);
        REQUIRE(start.bytes);
        CHECK(*start.bytes == bytesOf(file));
    }
    SECTION("not let go of") {
        const HANDLE held = hold();
        const takt4::settings::Startup start =
            takt4::settings::openAtStartup(file, file, false, 200ms);
        CHECK(start.settings.machine.deviceName == "the rig");
        CHECK_FALSE(start.writable);
        CHECK_FALSE(start.bytes);
        INFO(start.notice);
        CHECK(start.notice.find("settings.json could not be opened, so takt4 started from "
                                "settings.json.bak") == 0);
        // SAVE while it is still held writes nothing, and says why.
        Keeper keeper;
        keeper.keep(file, start.bytes);
        CHECK_FALSE(saved(keeper, "nearly empty").ok);
        CloseHandle(held);
        // And once it is not, the real one is kept beside the new.
        const std::string real = bytesOf(file);
        const Keeper::Result over = saved(keeper, "nearly empty");
        CHECK(over.ok);
        REQUIRE_FALSE(over.aside.empty());
        CHECK(bytesOf(over.aside) == real);
    }
#else
    SKIP("a file another program has open is read all the same here");
#endif
}

#if defined(_WIN32)
TEST_CASE("a file on a share that is not there could not be read, and is no fresh start",
          "[settings][keeper]") {
    // The two were told apart by the standard library's "not found", which it says of both: a
    // server switched off read as no settings yet.
    std::string problem;
    CHECK_FALSE(takt4::io::readFile(R"(\\127.0.0.1\takt4-no-such-share\settings.json)", problem));
    INFO(problem);
    CHECK_FALSE(problem.empty());
    const TempDir dir;
    CHECK_FALSE(takt4::io::readFile(dir.path() / "none.json", problem));
    CHECK(problem.empty());
    CHECK_FALSE(takt4::io::readFile(dir.path() / "no folder" / "none.json", problem));
    CHECK(problem.empty());
}
#endif
