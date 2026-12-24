// A frame the display driver refuses — a driver reset or update, a remote desktop taking the screen
// — ended takt4 with no report: Slint's event loop stopped on the error, and whoever ran it
// unwrapped the error, which is a fast fail past every handler. cmake/slint_patch.cmake makes the
// surface again instead. Proved here on a real window with a real event loop, in a process of its
// own, since the rest of these tests draw nothing on a screen.

#if defined(_WIN32)

#include "main_window.h" // generated; holds AboutWindow too
#include "support/temp_dir.hpp"
#include "ui/real_window.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <slint.h>

#include <windows.h>

#include <chrono>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <string>

namespace {

constexpr int kWentOn = 42;

/// This binary again, running the hidden case below with a real window, and with `variable` set to
/// `value` for it. Its exit code, with what it printed left in `log`.
DWORD runWindow(const char* variable, const std::string& value, const std::filesystem::path& log) {
    wchar_t self[MAX_PATH] = {};
    REQUIRE(GetModuleFileNameW(nullptr, self, MAX_PATH) > 0);
    std::wstring command = L"\"" + std::wstring(self) + L"\" \"refused frame child\"";
    SECURITY_ATTRIBUTES inherit{sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
    const HANDLE out = CreateFileW(log.c_str(), GENERIC_WRITE, FILE_SHARE_READ, &inherit,
                                   CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    REQUIRE(out != INVALID_HANDLE_VALUE);
    SetEnvironmentVariableA(takt4::tests::kRealWindowVariable, "1");
    SetEnvironmentVariableA(variable, value.c_str());
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    startup.dwFlags = STARTF_USESTDHANDLES;
    startup.hStdOutput = out;
    startup.hStdError = out;
    PROCESS_INFORMATION child{};
    const BOOL started = CreateProcessW(nullptr, command.data(), nullptr, nullptr, TRUE,
                                        CREATE_NO_WINDOW, nullptr, nullptr, &startup, &child);
    SetEnvironmentVariableA(takt4::tests::kRealWindowVariable, nullptr);
    SetEnvironmentVariableA(variable, nullptr);
    CloseHandle(out);
    REQUIRE(started != 0);
    const DWORD waited = WaitForSingleObject(child.hProcess, 30000);
    DWORD code = 0;
    GetExitCodeProcess(child.hProcess, &code);
    if (waited != WAIT_OBJECT_0) {
        TerminateProcess(child.hProcess, 1);
    }
    CloseHandle(child.hThread);
    CloseHandle(child.hProcess);
    REQUIRE(waited == WAIT_OBJECT_0);
    return code;
}

std::string textOf(const std::filesystem::path& file) {
    std::ifstream in(file, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

} // namespace

TEST_CASE("refused frame child", "[.child]") {
    if (!takt4::tests::wantsRealWindow()) {
        SKIP("run only as the child of the refused frame test");
    }
    slint::ComponentHandle<AboutWindow> window = AboutWindow::create();
    window->show();
    // A new frame every few milliseconds, as the running window's meters ask for, for long enough
    // for every refusal and what comes after it.
    slint::Timer redraw;
    redraw.start(slint::TimerMode::Repeated, std::chrono::milliseconds(20),
                 [&] { window->window().request_redraw(); });
    bool wentOn = false;
    slint::Timer::single_shot(std::chrono::milliseconds(3500), [&] {
        wentOn = true;
        window->hide();
        slint::quit_event_loop();
    });
    slint::run_event_loop();
    std::_Exit(wentOn ? kWentOn : 1);
}

TEST_CASE("a frame the display refuses is drawn again, and takt4 goes on", "[ui][hardware]") {
    const int refused = GENERATE(0, 1, 2, 4);
    INFO(refused << " frames refused");
    const takt4::test::TempDir dir;
    const std::filesystem::path log = dir.path() / "out.txt";
    // The first frames after the first one.
    const DWORD code = runWindow("TAKT4_TEST_REFUSED_FRAMES", std::to_string(refused), log);
    const std::string said = textOf(log);
    INFO(said);
    CHECK(code == kWentOn);
    // Drawn again on a surface of its own kind the first time, and on the processor after that.
    CHECK((said.find("the display refused a frame") != std::string::npos) == (refused > 0));
    CHECK((said.find("drawing again") != std::string::npos) == (refused > 0));
    CHECK((said.find("new software surface") != std::string::npos) == (refused > 1));
}

TEST_CASE("a window Windows has no name left for still opens, unseen by screen readers",
          "[ui][hardware]") {
    // The names of windows' properties are one table for every program of the session. On a PC up
    // for weeks it can be full, and takt4 died as it opened: what screen readers read a window
    // through unwrapped the refusal.
    const takt4::test::TempDir dir;
    const std::filesystem::path log = dir.path() / "out.txt";
    const DWORD code = runWindow("TAKT4_TEST_NO_WINDOW_NAMES", "1", log);
    const std::string said = textOf(log);
    INFO(said);
    CHECK(code == kWentOn);
    CHECK(said.find("no room left for the names of windows") != std::string::npos);
}

#endif
