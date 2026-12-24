#include "ui/file_dialog.hpp"
#include "ui/native_window.hpp"
#include "ui/single_instance.hpp"

#include "support/temp_dir.hpp"

#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
// After windows.h, which it needs.
#include <cderr.h>

#include <cwctype>
#endif

using takt4::ui::SingleInstance;

TEST_CASE("one takt4 to a settings folder: a second is refused it until the first lets go",
          "[ui]") {
    // Two takt4s on one folder fought over everything — the patched universes, Link, the global
    // OSC messages, the log and the settings file, the last writer winning. The second is refused
    // the folder however it is spelled, and another folder is another rig.
    const takt4::test::TempDir dir;
    const std::filesystem::path folder = dir.path() / "rig";
    const std::filesystem::path other = dir.path() / "another rig";
    std::filesystem::create_directories(folder);
    std::filesystem::create_directories(other);
    {
        const SingleInstance first(folder);
        CHECK(first.claimed());
        const SingleInstance second(folder);
        CHECK_FALSE(second.claimed());
        const SingleInstance spelled(folder / ".");
        CHECK_FALSE(spelled.claimed());
        CHECK(SingleInstance::keyOf(folder / ".") == SingleInstance::keyOf(folder));
#if defined(_WIN32)
        // One folder on Windows whatever the case it is typed in.
        std::wstring upper = folder.wstring();
        for (wchar_t& c : upper) {
            c = static_cast<wchar_t>(std::towupper(static_cast<std::wint_t>(c)));
        }
        CHECK(SingleInstance::keyOf(upper) == SingleInstance::keyOf(folder));
        const SingleInstance shouted{std::filesystem::path(upper)};
        CHECK_FALSE(shouted.claimed());
#endif
        const SingleInstance elsewhere(other);
        CHECK(elsewhere.claimed());
        CHECK(SingleInstance::keyOf(other) != SingleInstance::keyOf(folder));
        // The first has not said which window is its own yet — still starting, as far as a second
        // launch can tell — so there is nothing to bring to the front.
        CHECK_FALSE(SingleInstance::bringOtherToFront(folder));
    }
    // Let go of with the first, as when it quits, or falls over.
    const SingleInstance after(folder);
    CHECK(after.claimed());
}

TEST_CASE("a launch refused the folder has it once the takt4 that had it has gone", "[ui]") {
    // A relaunch while the old takt4 closed was refused the folder, "brought forward" a window
    // already hidden, and went: nothing opened. It asks again now, and opens once the old one has
    // let go.
    const takt4::test::TempDir dir;
    const std::filesystem::path folder = dir.path() / "rig";
    std::filesystem::create_directories(folder);
    std::optional<SingleInstance> closing;
    closing.emplace(folder);
    REQUIRE(closing->claimed());
    SingleInstance relaunched(folder);
    CHECK_FALSE(relaunched.claimed());
    CHECK_FALSE(relaunched.claimAgain()); // still there
    closing.reset();
    CHECK(relaunched.claimAgain());
    CHECK(relaunched.claimed());
    // And held now: a third is refused.
    const SingleInstance third(folder);
    CHECK_FALSE(third.claimed());
}

#if defined(_WIN32)
TEST_CASE("the windows are fitted to the monitor the launch named, else the primary", "[ui]") {
    // A launch from a taskbar on another screen names that screen, and Windows opens the windows
    // there; they were fitted to the primary, so on a smaller screen PANIC opened under its
    // taskbar. Every monitor this machine has, named in turn.
    const auto primary =
        reinterpret_cast<std::uintptr_t>(MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY));
    REQUIRE(primary != 0);
    CHECK(takt4::ui::openingMonitor(0, 0) == primary);
    std::vector<std::uintptr_t> monitors;
    EnumDisplayMonitors(
        nullptr, nullptr,
        [](HMONITOR monitor, HDC, LPRECT, LPARAM out) -> BOOL {
            reinterpret_cast<std::vector<std::uintptr_t>*>(out)->push_back(
                reinterpret_cast<std::uintptr_t>(monitor));
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&monitors));
    REQUIRE_FALSE(monitors.empty());
    for (const std::uintptr_t monitor : monitors) {
        CHECK(takt4::ui::openingMonitor(takt4::ui::kStartupUsesMonitor, monitor) == monitor);
        // Named, but without the flag that says it is a monitor: the primary.
        CHECK(takt4::ui::openingMonitor(0, monitor) == primary);
    }
    // A handle that is no monitor at all: the primary.
    CHECK(takt4::ui::openingMonitor(takt4::ui::kStartupUsesMonitor, 0x7ff0) == primary);
}

TEST_CASE("a takt4 whose window is hidden is not brought forward", "[ui]") {
    // A takt4 closing hides its window and keeps it until it has stopped. A launch meanwhile
    // "brought it forward" and went, and the closing one went after it. A window that is never
    // shown, announced as the main window is.
    const takt4::test::TempDir dir;
    const std::filesystem::path folder = dir.path() / "rig";
    std::filesystem::create_directories(folder);
    WNDCLASSW kind{};
    kind.lpfnWndProc = DefWindowProcW;
    kind.hInstance = GetModuleHandleW(nullptr);
    kind.lpszClassName = L"takt4.test.hidden";
    (void)RegisterClassW(&kind);
    const HWND hidden = CreateWindowExW(0, kind.lpszClassName, L"takt4 hidden", WS_OVERLAPPEDWINDOW,
                                        0, 0, 100, 100, nullptr, nullptr, kind.hInstance, nullptr);
    REQUIRE(hidden != nullptr);
    REQUIRE(IsWindowVisible(hidden) == 0);
    {
        SingleInstance first(folder);
        REQUIRE(first.claimed());
        REQUIRE(first.announceWindow(hidden));
        CHECK_FALSE(SingleInstance::bringOtherToFront(folder));
    }
    DestroyWindow(hidden);
}
#endif

#if defined(_WIN32)
TEST_CASE("the end of the Windows session is passed on once, from whichever window hears of it",
          "[ui]") {
    // Shutting down, restarting or signing out ends the process once its windows have answered
    // WM_ENDSESSION, and nothing after that ran: the last edits unsaved, the lights left as they
    // were, and a next launch that said takt4 had not closed normally. Two windows that are never
    // shown, taken over as the redraw takes takt4's own over.
    WNDCLASSW kind{};
    kind.lpfnWndProc = DefWindowProcW;
    kind.hInstance = GetModuleHandleW(nullptr);
    kind.lpszClassName = L"takt4.test.session";
    (void)RegisterClassW(&kind);
    const auto make = [&] {
        return CreateWindowExW(0, kind.lpszClassName, L"session test", WS_OVERLAPPEDWINDOW, 0, 0,
                               100, 100, nullptr, nullptr, kind.hInstance, nullptr);
    };
    const HWND first = make();
    const HWND second = make();
    REQUIRE(first != nullptr);
    REQUIRE(second != nullptr);
    takt4::ui::keepPaintingWhileDragged(nullptr, nullptr);
    int ended = 0;
    takt4::ui::whenSessionEnds([](void* user) { ++*static_cast<int*>(user); }, &ended);

    // Asked first, and nothing here holds a shutdown up.
    CHECK(SendMessageW(first, WM_QUERYENDSESSION, 0, ENDSESSION_LOGOFF) != 0);
    CHECK(ended == 0);
    // Another program refused: the session goes on, and takt4 with it.
    SendMessageW(first, WM_ENDSESSION, FALSE, ENDSESSION_LOGOFF);
    CHECK(ended == 0);
    // It ends.
    SendMessageW(first, WM_ENDSESSION, TRUE, ENDSESSION_LOGOFF);
    CHECK(ended == 1);
    // Every window is told, and it is done once.
    SendMessageW(second, WM_ENDSESSION, TRUE, ENDSESSION_LOGOFF);
    CHECK(ended == 1);

    takt4::ui::whenSessionEnds(nullptr, nullptr);
    DestroyWindow(first);
    DestroyWindow(second);
}

TEST_CASE("the PC going to sleep and waking are each passed on once, from whichever window hears",
          "[ui]") {
    WNDCLASSW kind{};
    kind.lpfnWndProc = DefWindowProcW;
    kind.hInstance = GetModuleHandleW(nullptr);
    kind.lpszClassName = L"takt4.test.sleep";
    (void)RegisterClassW(&kind);
    const auto make = [&] {
        return CreateWindowExW(0, kind.lpszClassName, L"sleep test", WS_OVERLAPPEDWINDOW, 0, 0, 100,
                               100, nullptr, nullptr, kind.hInstance, nullptr);
    };
    const HWND first = make();
    const HWND second = make();
    REQUIRE(first != nullptr);
    REQUIRE(second != nullptr);
    takt4::ui::keepPaintingWhileDragged(nullptr, nullptr);
    std::vector<bool> heard;
    takt4::ui::whenSystemSleeps(
        [](bool asleep, void* user) { static_cast<std::vector<bool>*>(user)->push_back(asleep); },
        &heard);
    const auto tellBoth = [&](WPARAM what) {
        SendMessageW(first, WM_POWERBROADCAST, what, 0);
        SendMessageW(second, WM_POWERBROADCAST, what, 0);
    };
    tellBoth(PBT_APMPOWERSTATUSCHANGE); // a laptop unplugged: not a sleep
    CHECK(heard.empty());
    tellBoth(PBT_APMSUSPEND);
    CHECK(heard == std::vector<bool>{true});
    tellBoth(PBT_APMRESUMEAUTOMATIC);
    tellBoth(PBT_APMRESUMESUSPEND); // and again, when somebody touches it
    CHECK(heard == std::vector<bool>{true, false});
    tellBoth(PBT_APMSUSPEND);
    CHECK(heard == std::vector<bool>{true, false, true});

    takt4::ui::whenSystemSleeps(nullptr, nullptr);
    DestroyWindow(first);
    DestroyWindow(second);
}

TEST_CASE("something plugged in or pulled out is passed on, and nothing else the message can say",
          "[ui]") {
    WNDCLASSW kind{};
    kind.lpfnWndProc = DefWindowProcW;
    kind.hInstance = GetModuleHandleW(nullptr);
    kind.lpszClassName = L"takt4.test.devices";
    (void)RegisterClassW(&kind);
    const HWND window = CreateWindowExW(0, kind.lpszClassName, L"devices test", WS_OVERLAPPEDWINDOW,
                                        0, 0, 100, 100, nullptr, nullptr, kind.hInstance, nullptr);
    REQUIRE(window != nullptr);
    takt4::ui::keepPaintingWhileDragged(nullptr, nullptr);
    int heard = 0;
    takt4::ui::whenDevicesChange([](void* user) { ++*static_cast<int*>(user); }, &heard);
    SendMessageW(window, WM_DEVICECHANGE, 0x0018, 0); // DBT_CONFIGCHANGED: a dock, not a device
    CHECK(heard == 0);
    SendMessageW(window, WM_DEVICECHANGE, 0x0007, 0); // DBT_DEVNODES_CHANGED
    CHECK(heard == 1);
    takt4::ui::whenDevicesChange(nullptr, nullptr);
    SendMessageW(window, WM_DEVICECHANGE, 0x0007, 0);
    CHECK(heard == 1);
    DestroyWindow(window);
}

TEST_CASE("taking a window over asks Windows for no name, and is done once", "[ui]") {
    // The window's own procedure was kept in a property with a name, and a name is a slot in a
    // table the whole session shares. With none left the property was refused, the next redraw
    // took ours for the window's own, and closing it was a procedure calling itself.
    WNDCLASSW kind{};
    static int reached = 0;
    reached = 0;
    kind.lpfnWndProc = [](HWND window, UINT message, WPARAM wparam, LPARAM lparam) -> LRESULT {
        reached += message == WM_APP ? 1 : 0;
        return DefWindowProcW(window, message, wparam, lparam);
    };
    kind.hInstance = GetModuleHandleW(nullptr);
    kind.lpszClassName = L"takt4.test.names";
    (void)RegisterClassW(&kind);
    const HWND window = CreateWindowExW(0, kind.lpszClassName, L"names test", WS_OVERLAPPEDWINDOW,
                                        0, 0, 100, 100, nullptr, nullptr, kind.hInstance, nullptr);
    REQUIRE(window != nullptr);
    const auto names = [window] {
        std::wstring out;
        EnumPropsExW(
            window,
            [](HWND, LPWSTR name, HANDLE, ULONG_PTR to) -> BOOL {
                if (!IS_INTRESOURCE(name)) {
                    *reinterpret_cast<std::wstring*>(to) += std::wstring(name) + L" ";
                }
                return TRUE;
            },
            reinterpret_cast<LPARAM>(&out));
        return out;
    };
    const auto own = GetWindowLongPtrW(window, GWLP_WNDPROC);
    takt4::ui::keepPaintingWhileDragged(nullptr, nullptr);
    const auto taken = GetWindowLongPtrW(window, GWLP_WNDPROC);
    CHECK(taken != own);
    CHECK(names().find(L"takt4") == std::wstring::npos);
    // Every redraw asks again, and the window's own still hears everything, once.
    takt4::ui::keepPaintingWhileDragged(nullptr, nullptr);
    CHECK(GetWindowLongPtrW(window, GWLP_WNDPROC) == taken);
    SendMessageW(window, WM_APP, 0, 0);
    CHECK(reached == 1);
    DestroyWindow(window);
}

TEST_CASE("Windows is asked to stay awake, screen and all, and let go of", "[ui]") {
    // What the call before asked for is what this one answers with.
    takt4::ui::keepAwake(true);
    CHECK(takt4::ui::keptAwake());
    CHECK(SetThreadExecutionState(ES_CONTINUOUS | ES_SYSTEM_REQUIRED | ES_DISPLAY_REQUIRED) ==
          (ES_CONTINUOUS | ES_SYSTEM_REQUIRED | ES_DISPLAY_REQUIRED));
    takt4::ui::keepAwake(false);
    CHECK_FALSE(takt4::ui::keptAwake());
    CHECK(SetThreadExecutionState(ES_CONTINUOUS) == ES_CONTINUOUS);
}

TEST_CASE("a file dialog that could not do what was asked says so, and a cancel says nothing",
          "[ui]") {
    // Windows' dialogs come back with nothing for a cancel and for a failure alike, and every
    // failure read as a cancel: IMPORT pressed, a path too long for the dialog chosen, and
    // nothing happened with nothing said.
    CHECK(takt4::ui::fileDialogProblem(0).empty());
    const std::string tooLong = takt4::ui::fileDialogProblem(FNERR_BUFFERTOOSMALL);
    CHECK(tooLong.find("path that long") != std::string::npos);
    const std::string other = takt4::ui::fileDialogProblem(CDERR_INITIALIZATION);
    CHECK(other.find("could not be shown") != std::string::npos);
    CHECK(other.find(std::to_string(CDERR_INITIALIZATION)) != std::string::npos);
}
#endif
