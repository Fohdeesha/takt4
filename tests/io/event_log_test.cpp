#include "core/io/event_log.hpp"

#include "support/temp_dir.hpp"

#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <future>
#include <sstream>
#include <string>
#include <string_view>

using takt4::io::EventLog;
using takt4::io::EventLogWriter;
using takt4::test::TempDir;

namespace {

std::string textOf(const std::filesystem::path& file) {
    std::ifstream in(file, std::ios::binary);
    std::ostringstream out;
    out << in.rdbuf();
    return out.str();
}

} // namespace

TEST_CASE("the event log keeps a line each with its time, and only while it is on", "[io]") {
    const TempDir dir;
    EventLog log;
    const std::filesystem::path file = dir.path() / "takt4-events.txt";
    log.keepIn(file);
    CHECK(log.write(true, "nobody asked for this"));
    CHECK_FALSE(std::filesystem::exists(file));

    log.setOn(true);
    const auto at = std::chrono::system_clock::now();
    CHECK(log.write(true, "No audio for 64 s: an interface is not there.", at));
    CHECK(log.write(false, "Now listening\nlatency 5 ms", at));
    const std::string time = takt4::io::localTime(at, takt4::io::LocalTime::DateAndTime);
    REQUIRE(time.size() == 19);
    CHECK(time.ends_with(takt4::io::localTime(at, takt4::io::LocalTime::Time)));
    CHECK(time.substr(8, 2) == takt4::io::localTime(at, takt4::io::LocalTime::Day).substr(0, 2));
    CHECK(textOf(file) == time + "  warning  No audio for 64 s: an interface is not there.\n" +
                              time + "  Now listening / latency 5 ms\n");
    log.setOn(false);
    CHECK(log.write(false, "nor this"));
    CHECK(textOf(file).find("nor this") == std::string::npos);
    // On, with nowhere to write: nothing, and no complaint; and where it cannot: said.
    EventLog nowhere;
    nowhere.setOn(true);
    CHECK(nowhere.write(false, "anything"));
    nowhere.keepIn(dir.path() / "no such folder" / "events.txt");
    CHECK_FALSE(nowhere.write(false, "anything"));
}

TEST_CASE("the event log is kept to a size, the latest of it always there", "[io]") {
    // A rig up for a season says a lot. Past its size the file is put aside, over the one put
    // aside before: at least that much of the latest, and never more than twice it on the disk.
    const TempDir dir;
    EventLog log(4000);
    log.keepIn(dir.path() / "takt4-events.txt");
    log.setOn(true);
    for (int i = 0; i < 1000; ++i) {
        REQUIRE(log.write(false, "line " + std::to_string(i) + "."));
        CHECK(std::filesystem::file_size(log.file()) <= 4000);
    }
    CHECK(log.before().filename() == "takt4-events-before.txt");
    REQUIRE(std::filesystem::exists(log.before()));
    CHECK(std::filesystem::file_size(log.before()) <= 4000);
    std::size_t files = 0;
    for ([[maybe_unused]] const auto& entry : std::filesystem::directory_iterator(dir.path())) {
        ++files;
    }
    CHECK(files == 2);
    const std::string kept = textOf(log.before()) + textOf(log.file());
    CHECK(kept.size() > 4000);
    // One unbroken run up to the last line.
    int next = 1000;
    while (kept.find("  line " + std::to_string(next - 1) + ".\n") != std::string::npos) {
        --next;
    }
    CHECK(next < 900);
    CHECK(kept.find("line " + std::to_string(next - 1) + ".") == std::string::npos);
}

TEST_CASE("a log whose folder does not answer holds nobody who writes to it", "[io]") {
    // Written by the window's own thread, a line said while a share was away held PANIC with it.
    using namespace std::chrono_literals;
    const TempDir dir;
    const std::filesystem::path file = dir.path() / "takt4-events.txt";
    std::promise<void> release;
    const std::shared_future<void> released = release.get_future().share();
    std::atomic<int> tried{0};
    {
        EventLogWriter log;
        log.write(true, "nobody asked for this");
        log.keepIn(file);
        log.write(true, "nor this");
        log.setOn(true);
        log.setWriter([released, &tried](bool, std::string_view) {
            ++tried;
            released.wait();
            return false;
        });
        const auto began = std::chrono::steady_clock::now();
        for (int i = 0; i < 1500; ++i) {
            log.write(false, "line " + std::to_string(i));
        }
        CHECK_FALSE(log.wait(20ms));
        CHECK(std::chrono::steady_clock::now() - began < 500ms);
        CHECK_FALSE(log.failed()); // nothing has come out either way
        log.setWriter({});
        release.set_value();
        REQUIRE(log.wait(5s));
        CHECK(tried == 1);
        CHECK(log.failed()); // the first
        CHECK_FALSE(log.failed());
        log.write(false, "and on it goes");
    }
    // What could wait was kept, in order, what could not is counted, and the last line is there
    // though the log went straight after it.
    const std::string text = textOf(file);
    CHECK(text.find("nobody asked") == std::string::npos);
    CHECK(text.find("nor this") == std::string::npos);
    CHECK(text.find("  line 0\n") == std::string::npos);
    CHECK(text.find("  line 1\n") < text.find("  line 2\n"));
    CHECK(text.find("  line 999\n") != std::string::npos);
    CHECK(text.find(" lines were not kept") > text.find("  line 999\n"));
    CHECK(text.find(" lines were not kept") < text.find("  and on it goes\n"));
    CHECK(text.find("  line 1400\n") == std::string::npos);
    CHECK(text.find("  and on it goes\n") != std::string::npos);
}
