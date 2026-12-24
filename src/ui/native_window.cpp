#include "ui/native_window.hpp"

#include <algorithm>
#include <atomic>

namespace takt4::ui {
namespace {

/// Room left around a window fitted to the work area, in logical pixels: the title bar and
/// the frame above and below, which `set_size` does not count, and a little either side.
constexpr float kFrameAllowanceHeight = 48.0f;
constexpr float kFrameAllowanceWidth = 16.0f;

std::atomic<bool> g_fitToScreen{false};

} // namespace

LogicalExtent fitWithin(LogicalExtent wanted, LogicalExtent work) noexcept {
    LogicalExtent out = wanted;
    if (work.width > kFrameAllowanceWidth) {
        out.width = std::min(wanted.width, work.width - kFrameAllowanceWidth);
    }
    if (work.height > kFrameAllowanceHeight) {
        out.height = std::min(wanted.height, work.height - kFrameAllowanceHeight);
    }
    return out;
}

void fitWindowsToScreen(bool fit) noexcept {
    g_fitToScreen.store(fit, std::memory_order_relaxed);
}

} // namespace takt4::ui

#if defined(_WIN32)

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>

#include <string>
#include <utility>
#include <vector>

namespace takt4::ui {
namespace {

/// Where each window's original procedure is kept while ours is in front of it.
///
/// **`SetWindowLongPtrW`, not comctl32's `SetWindowSubclass`.** The subclass API is the tidier
/// one and it cannot be used here: it is documented as comctl32 version 6, and the comctl32 in
/// system32 is 5.82, which exports those four functions **by ordinal only**. Linking against
/// them by name produces an executable that will not start at all — STATUS_ENTRYPOINT_NOT_FOUND
/// before `main`, measured on this machine. Reaching version 6 needs an application manifest,
/// which is a great deal of machinery to buy a helper that chains subclasses when takt4 is the
/// only thing subclassing its own windows.
///
/// A window property rather than a table: it is per window, the loader cleans it up, and there
/// is nothing to keep in step when a window opens or closes.
///
/// **By a number, not by a name.** A name takes a slot in a table every program of the session
/// shares, and on a PC that has been up for weeks Windows may have none to give: the property was
/// refused, the procedure it was to keep was lost, and the next call took our own for the
/// window's — a procedure calling itself until the stack ran out, on closing. A number below
/// 0xC000 is an atom that takes no slot.
const wchar_t* previousProcProp() noexcept {
    return reinterpret_cast<const wchar_t*>(ULONG_PTR{0x5434});
}
/// The timer that runs inside a modal drag. Arbitrary; only has to be unique per window.
constexpr UINT_PTR kPumpTimerId = 0x74616B75;
/// About 30 Hz, which is `WindowController::kRedrawInterval` — the point is that a drag looks
/// no different from not dragging, so it should not run at a different rate either.
constexpr UINT kPumpIntervalMs = 33;

/// The pump, as one process-wide pair. There is one `WindowController` and it owns both
/// windows, so a slot per window would be the same pointer twice.
DragPump g_pump = nullptr;
void* g_pumpUser = nullptr;

/// See `whenSessionEnds`: the same, for the end of the session — and whether it has been
/// called, since every window is told.
SessionEnd g_sessionEnd = nullptr;
void* g_sessionEndUser = nullptr;
bool g_sessionEnded = false;

/// See `whenSystemSleeps`: the same, and which way it was last told, since every window is.
SystemSleep g_systemSleep = nullptr;
void* g_systemSleepUser = nullptr;
bool g_systemAsleep = false;

void tellSystemSleep(bool asleep) {
    if (g_systemSleep != nullptr && g_systemAsleep != asleep) {
        g_systemAsleep = asleep;
        g_systemSleep(asleep, g_systemSleepUser);
    }
}

/// See `whenDevicesChange`.
DevicesChange g_devicesChange = nullptr;
void* g_devicesChangeUser = nullptr;

/// See `keepAwake`.
bool g_keptAwake = false;

/// Every top-level window belonging to *this thread*, which is the UI thread and the only one
/// that has any. Collected first rather than acted on inside the callback: subclassing while
/// enumerating is asking for trouble, and the list is two or three long.
BOOL CALLBACK collectWindow(HWND window, LPARAM out) {
    reinterpret_cast<std::vector<HWND>*>(out)->push_back(window);
    return TRUE;
}

std::vector<HWND> ownWindows() {
    std::vector<HWND> windows;
    EnumThreadWindows(GetCurrentThreadId(), collectWindow, reinterpret_cast<LPARAM>(&windows));
    return windows;
}

std::wstring titleOf(HWND window) {
    const int length = GetWindowTextLengthW(window);
    if (length <= 0) {
        return {};
    }
    std::wstring text(static_cast<std::size_t>(length) + 1, L'\0');
    const int written = GetWindowTextW(window, text.data(), length + 1);
    text.resize(written < 0 ? 0 : static_cast<std::size_t>(written));
    return text;
}

/// UTF-8 in, UTF-16 out. Used for both the title needle and the message box, and the second
/// is why it is a real decode rather than a byte-wise cast: a settings path can hold anything
/// a user called a folder, and `reportFatal` names one.
std::wstring widen(std::string_view text) {
    if (text.empty()) {
        return {};
    }
    const int length = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()),
                                           nullptr, 0);
    if (length <= 0) {
        return {};
    }
    std::wstring wide(static_cast<std::size_t>(length), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), wide.data(),
                        length);
    return wide;
}

WNDPROC previousProcOf(HWND window) {
    return reinterpret_cast<WNDPROC>(GetPropW(window, previousProcProp()));
}

LRESULT CALLBACK dragPumpProc(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
    const WNDPROC previous = previousProcOf(window);
    switch (message) {
    case WM_ENTERSIZEMOVE:
        // The modal loop is about to start. From here until WM_EXITSIZEMOVE, nothing but
        // messages dispatched by that loop runs — and a timer is one of them.
        SetTimer(window, kPumpTimerId, kPumpIntervalMs, nullptr);
        break;
    case WM_EXITSIZEMOVE:
        KillTimer(window, kPumpTimerId);
        break;
    case WM_TIMER:
        if (wparam == kPumpTimerId) {
            if (g_pump != nullptr) {
                // The pump reads the engine's rings and writes Slint properties. It also asks
                // Slint for a redraw, and **that is not enough on its own** — measured: the
                // round runs, the properties move, and nothing reaches the screen, because
                // Slint renders when its event loop dispatches a redraw and the event loop is
                // what this modal loop has displaced.
                g_pump(g_pumpUser);
            }
            // So the paint is forced. `RDW_UPDATENOW` sends WM_PAINT *synchronously* down the
            // chain to the window's own procedure, which is where the toolkit renders from —
            // no event loop involved. Every window of this thread, not just the one being
            // dragged: the whole thread is inside the loop, so the editor is as frozen as the
            // window somebody has hold of.
            for (const HWND other : ownWindows()) {
                RedrawWindow(other, nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW);
            }
            return 0;
        }
        break;
    case WM_ENDSESSION:
        // FALSE when a program refused, and the session goes on.
        if (wparam != FALSE && !g_sessionEnded && g_sessionEnd != nullptr) {
            g_sessionEnded = true;
            g_sessionEnd(g_sessionEndUser);
        }
        break;
    case WM_POWERBROADCAST:
        if (wparam == PBT_APMSUSPEND) {
            tellSystemSleep(true);
        } else if (wparam == PBT_APMRESUMEAUTOMATIC || wparam == PBT_APMRESUMESUSPEND) {
            tellSystemSleep(false);
        }
        break;
    case WM_DEVICECHANGE:
        // DBT_DEVNODES_CHANGED, of <dbt.h>: the one every top-level window is sent unasked.
        if (constexpr WPARAM kNodesChanged = 0x0007;
            wparam == kNodesChanged && g_devicesChange != nullptr) {
            g_devicesChange(g_devicesChangeUser);
        }
        break;
    case WM_NCDESTROY:
        // Put back before the window goes, and the property with it — a procedure pointing
        // into this module must not outlive the window it was installed on.
        KillTimer(window, kPumpTimerId);
        SetWindowLongPtrW(window, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(previous));
        RemovePropW(window, previousProcProp());
        break;
    default:
        break;
    }
    // The W form throughout: winit registers Unicode windows, and mixing the A and W calls
    // makes Windows insert a translation thunk that mangles text messages.
    return previous == nullptr ? DefWindowProcW(window, message, wparam, lparam)
                               : CallWindowProcW(previous, window, message, wparam, lparam);
}

} // namespace

bool bringWindowToFront(std::string_view titleContains) {
    const std::wstring needle = widen(titleContains);
    for (const HWND window : ownWindows()) {
        if (titleOf(window).find(needle) == std::wstring::npos) {
            continue;
        }
        if (IsIconic(window) != 0) {
            ShowWindow(window, SW_RESTORE);
        }
        // Both: `BringWindowToTop` moves it in the Z order and `SetForegroundWindow` gives it
        // the focus. Windows may refuse the second when the calling process is not already in
        // the foreground — which it is here, since this runs from a click on our own window —
        // and the first still leaves the editor visible if it does.
        BringWindowToTop(window);
        SetForegroundWindow(window);
        return true;
    }
    return false;
}

namespace {

/// What each thread timer of `pumpThroughModalLoops` calls. Thread timers belong to the thread
/// that set them, and so does this.
struct Pumped {
    DragPump pump = nullptr;
    void* user = nullptr;
};
thread_local std::vector<std::pair<UINT_PTR, Pumped>> g_pumped;

void CALLBACK pumpedTimerProc(HWND, UINT, UINT_PTR id, DWORD) {
    for (const auto& [timer, pumped] : g_pumped) {
        if (timer == id) {
            const Pumped call = pumped; // the list may change under the call
            call.pump(call.user);
            return;
        }
    }
}

} // namespace

std::uintptr_t pumpThroughModalLoops(DragPump pump, void* user, unsigned periodMs) {
    const UINT_PTR id = SetTimer(nullptr, 0, periodMs, &pumpedTimerProc);
    if (id != 0) {
        g_pumped.emplace_back(id, Pumped{pump, user});
    }
    return id;
}

void stopPumping(std::uintptr_t handle) {
    if (handle == 0) {
        return;
    }
    KillTimer(nullptr, handle);
    std::erase_if(g_pumped, [handle](const auto& pumped) { return pumped.first == handle; });
}

void whenSessionEnds(SessionEnd hook, void* user) {
    g_sessionEnd = hook;
    g_sessionEndUser = user;
    g_sessionEnded = false;
}

void whenSystemSleeps(SystemSleep hook, void* user) {
    g_systemSleep = hook;
    g_systemSleepUser = user;
    g_systemAsleep = false;
}

void whenDevicesChange(DevicesChange hook, void* user) {
    g_devicesChange = hook;
    g_devicesChangeUser = user;
}

void keepAwake(bool on) noexcept {
    g_keptAwake = on;
    (void)SetThreadExecutionState(on ? ES_CONTINUOUS | ES_SYSTEM_REQUIRED | ES_DISPLAY_REQUIRED
                                     : ES_CONTINUOUS);
}

bool keptAwake() noexcept {
    return g_keptAwake;
}

void keepPaintingWhileDragged(DragPump pump, void* user) {
    g_pump = pump;
    g_pumpUser = user;
    for (const HWND window : ownWindows()) {
        if (previousProcOf(window) != nullptr) {
            continue; // already ours
        }
        const auto previous = reinterpret_cast<WNDPROC>(
            SetWindowLongPtrW(window, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&dragPumpProc)));
        if (previous == nullptr) {
            continue; // it refused; the window keeps whatever procedure it had
        }
        if (SetPropW(window, previousProcProp(), reinterpret_cast<HANDLE>(previous)) == 0) {
            // Nowhere to keep it: the window has its own back, and is asked for again next time.
            SetWindowLongPtrW(window, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(previous));
        }
    }
}

void reportFatal(std::string_view message) {
    const std::wstring text = widen(message);
    MessageBoxW(nullptr, text.c_str(), L"takt4", MB_OK | MB_ICONERROR);
}

namespace {

constexpr wchar_t kSplashClass[] = L"takt4.splash";

/// The splash's whole procedure: its one line, light on the window's own dark, and the rest
/// left to Windows.
LRESULT CALLBACK splashProc(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
    if (message != WM_PAINT) {
        return DefWindowProcW(window, message, wparam, lparam);
    }
    PAINTSTRUCT paint{};
    const HDC dc = BeginPaint(window, &paint);
    RECT area{};
    GetClientRect(window, &area);
    const HBRUSH background = CreateSolidBrush(RGB(20, 20, 20));
    FillRect(dc, &area, background);
    DeleteObject(background);
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, RGB(236, 236, 236));
    const HFONT font = CreateFontW(-18, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                                   OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                                   DEFAULT_PITCH, L"Segoe UI");
    const HGDIOBJ before = SelectObject(dc, font);
    const auto* text = reinterpret_cast<const wchar_t*>(GetWindowLongPtrW(window, GWLP_USERDATA));
    DrawTextW(dc, text != nullptr ? text : L"takt4", -1, &area,
              DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
    SelectObject(dc, before);
    DeleteObject(font);
    EndPaint(window, &paint);
    return 0;
}

} // namespace

StartupSplash::StartupSplash(std::string_view text) : text_(widen(text)) {
    const HINSTANCE instance = GetModuleHandleW(nullptr);
    WNDCLASSW kind{};
    kind.lpfnWndProc = splashProc;
    kind.hInstance = instance;
    kind.lpszClassName = kSplashClass;
    // IDC_APPSTARTING, in its wide form: the macro is the narrow one in a build without UNICODE.
    kind.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32650));
    (void)RegisterClassW(&kind); // refused when it is already registered, which is as good
    RECT work{};
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
    constexpr int kWidth = 520;
    constexpr int kHeight = 90;
    // Titled so it is never taken for the main window (`SingleInstance::announceWindow`), and
    // listed on the taskbar, where an operator looks for a program that is starting.
    const HWND window =
        CreateWindowExW(WS_EX_APPWINDOW, kSplashClass, L"Starting takt4", WS_POPUP | WS_BORDER,
                        work.left + (work.right - work.left - kWidth) / 2,
                        work.top + (work.bottom - work.top - kHeight) / 2, kWidth, kHeight, nullptr,
                        nullptr, instance, nullptr);
    if (window == nullptr) {
        return;
    }
    SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(text_.c_str()));
    ShowWindow(window, SW_SHOWNORMAL);
    UpdateWindow(window);
    window_ = window;
}

StartupSplash::~StartupSplash() {
    if (window_ != nullptr) {
        DestroyWindow(static_cast<HWND>(window_));
    }
}

void StartupSplash::waitFor(std::thread& worker) {
    if (window_ != nullptr && worker.joinable()) {
        const HANDLE handle = static_cast<HANDLE>(worker.native_handle());
        // Woken by a message, or by the thread ending — which is the only other way out.
        while (MsgWaitForMultipleObjects(1, &handle, FALSE, INFINITE, QS_ALLINPUT) ==
               WAIT_OBJECT_0 + 1) {
            MSG message{};
            while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE) != 0) {
                TranslateMessage(&message);
                DispatchMessageW(&message);
            }
        }
    }
    if (worker.joinable()) {
        worker.join();
    }
}

std::uintptr_t openingMonitor(unsigned long startupFlags, std::uintptr_t startupOutput) noexcept {
    if ((startupFlags & kStartupUsesMonitor) != 0 && startupOutput != 0) {
        const auto named = reinterpret_cast<HMONITOR>(startupOutput);
        MONITORINFO info{};
        info.cbSize = sizeof info;
        if (GetMonitorInfoW(named, &info) != 0) {
            return startupOutput;
        }
    }
    return reinterpret_cast<std::uintptr_t>(
        MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY));
}

LogicalExtent fitToScreen(LogicalExtent wanted) noexcept {
    if (!g_fitToScreen.load(std::memory_order_relaxed)) {
        return wanted;
    }
    // The monitor a window opens on when nothing has placed it: the one the launch named, or the
    // primary (`openingMonitor`). Its work area and the DPI come in the same units whatever this
    // process's DPI awareness: physical pixels and the real DPI once winit has declared
    // per-monitor awareness, 96-DPI pixels and 96 before — so the ratio is the logical size
    // either way.
    STARTUPINFOW startup{};
    startup.cb = sizeof startup;
    GetStartupInfoW(&startup);
    const auto monitor = reinterpret_cast<HMONITOR>(
        openingMonitor(startup.dwFlags, reinterpret_cast<std::uintptr_t>(startup.hStdOutput)));
    MONITORINFO info{};
    info.cbSize = sizeof info;
    if (monitor == nullptr || GetMonitorInfoW(monitor, &info) == 0) {
        return wanted;
    }
    // **The monitor's own scale, as it is now.** `GetDpiForSystem` is the scale the machine was
    // signed in at: a laptop moved to 125 % since, or a primary screen scaled unlike the one
    // Windows started on, gave a work area converted at the wrong ratio — at 125 % read as
    // 100 %, a window 25 % taller than the screen, which is exactly the PANIC-under-the-taskbar
    // this exists to prevent. The effective DPI of the monitor is what winit, and so Slint,
    // sizes the window by. From shcore at run time rather than linked, and the system's DPI where
    // it cannot be had.
    UINT dpi = 0;
    if (const HMODULE shcore = LoadLibraryW(L"shcore.dll"); shcore != nullptr) {
        using GetDpiForMonitorFn = HRESULT(WINAPI*)(HMONITOR, int, UINT*, UINT*);
        // Through `void (*)()`, as `CrashReport::install` casts what GetProcAddress returns.
        const auto getDpi = reinterpret_cast<GetDpiForMonitorFn>(
            reinterpret_cast<void (*)()>(GetProcAddress(shcore, "GetDpiForMonitor")));
        UINT x = 0;
        UINT y = 0;
        constexpr int kEffectiveDpi = 0; // MDT_EFFECTIVE_DPI
        if (getDpi != nullptr && SUCCEEDED(getDpi(monitor, kEffectiveDpi, &x, &y))) {
            dpi = y;
        }
        FreeLibrary(shcore);
    }
    if (dpi == 0) {
        dpi = GetDpiForSystem();
    }
    const double scale = dpi > 0 ? static_cast<double>(dpi) / 96.0 : 1.0;
    const LogicalExtent work{
        static_cast<float>(static_cast<double>(info.rcWork.right - info.rcWork.left) / scale),
        static_cast<float>(static_cast<double>(info.rcWork.bottom - info.rcWork.top) / scale)};
    return fitWithin(wanted, work);
}

} // namespace takt4::ui

#else

#include <iostream>

namespace takt4::ui {

bool bringWindowToFront(std::string_view) {
    return false;
}

void keepPaintingWhileDragged(DragPump, void*) {}

std::uintptr_t pumpThroughModalLoops(DragPump, void*, unsigned) {
    return 0;
}

void stopPumping(std::uintptr_t) {}

void whenSessionEnds(SessionEnd, void*) {}

void whenSystemSleeps(SystemSleep, void*) {}

void whenDevicesChange(DevicesChange, void*) {}

#if !defined(__APPLE__) // native_window_mac.mm
namespace {
bool g_keptAwake = false; // asked for, and nothing on Linux to ask
} // namespace

void keepAwake(bool on) noexcept {
    g_keptAwake = on;
}

bool keptAwake() noexcept {
    return g_keptAwake;
}
#endif

void reportFatal(std::string_view message) {
    std::cerr << "takt4: " << message << '\n';
}

StartupSplash::StartupSplash(std::string_view) {}

StartupSplash::~StartupSplash() = default;

void StartupSplash::waitFor(std::thread& worker) {
    if (worker.joinable()) {
        worker.join();
    }
}

LogicalExtent fitToScreen(LogicalExtent wanted) noexcept {
    return wanted;
}

std::uintptr_t openingMonitor(unsigned long, std::uintptr_t) noexcept {
    return 0;
}

} // namespace takt4::ui

#endif
