#include "ui/crash_report.hpp"

#include "core/io/utf8.hpp"

#include <algorithm>
#include <fstream>
#include <iterator>
#include <string>
#include <system_error>
#include <vector>

#if defined(_WIN32)

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
// dbghelp.h must follow windows.h. Only its types are used: the function itself is looked up
// at install time, so nothing has to be loaded while the process is falling over.
#include <dbghelp.h>

#include <fcntl.h>
#include <io.h>

#include <atomic>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cwchar>
#include <exception>

namespace takt4::ui {
namespace {

using MiniDumpWriteDumpFn = BOOL(WINAPI*)(HANDLE, DWORD, HANDLE, MINIDUMP_TYPE,
                                          PMINIDUMP_EXCEPTION_INFORMATION,
                                          PMINIDUMP_USER_STREAM_INFORMATION,
                                          PMINIDUMP_CALLBACK_INFORMATION);

/// Everything the handlers need, set once at install and never allocated again: a crash may
/// be a corrupted heap, and a handler that allocates can fall over inside it.
constexpr std::size_t kPathCapacity = 1024;
MiniDumpWriteDumpFn g_writeDump = nullptr;
wchar_t g_directory[kPathCapacity] = {};
wchar_t g_executable[kPathCapacity] = {};
wchar_t g_logPath[kPathCapacity] = {};
/// What the executable is started with to tell the operator; empty when nobody is to be told.
wchar_t g_notice[kPathCapacity] = {};
HANDLE g_log = INVALID_HANDLE_VALUE;

/// How the process that crashed hands itself to the one that tells the operator.
constexpr const wchar_t* kCrashedPidVariable = L"TAKT4_CRASHED_PID";
constexpr const wchar_t* kCrashDumpVariable = L"TAKT4_CRASH_DUMP";

/// How long a report may take before the process is ended anyway. Writing the dump is well
/// under a second; this is for the report that cannot finish — a crash inside the heap leaves
/// its lock held, and starting a process needs the heap — which would otherwise hang for good
/// the process it was meant to end.
constexpr DWORD kReportLimitMs = 60000;
/// How long the notice waits for the crashed process to go. It is ended as soon as the notice
/// has been started, so this only matters if something has gone badly wrong.
constexpr DWORD kCrashedGoneLimitMs = 60000;
/// Set by the first failure. A second one — another thread falling over at the same moment —
/// waits for the first report instead of racing it.
std::atomic<bool> g_crashing{false};
/// The thread writing the report. If *it* fails, nothing more can be done and the process is
/// ended at once rather than left waiting on itself.
std::atomic<DWORD> g_reporter{0};
/// See `CrashReport::letGoFirst`. The user first, so a hook seen always has its own.
std::atomic<void*> g_letGoUser{nullptr};
std::atomic<CrashReport::LetGo> g_letGo{nullptr};

struct Job {
    EXCEPTION_POINTERS* info = nullptr;
    DWORD threadId = 0;
    wchar_t path[kPathCapacity] = {};
    bool written = false;
};

/// Starts the process that tells the operator: this executable again, handed this process's id
/// and the dump through its environment. Nothing waits for it. This process is ended the
/// moment it returns, and the new one waits for that before it says anything — so it cannot
/// open the audio interface, if the operator starts again, while this one still holds it.
void startNotice(const Job& job) {
    if (g_notice[0] == L'\0') {
        return;
    }
    wchar_t pid[16] = {};
    swprintf_s(pid, L"%lu", static_cast<unsigned long>(GetCurrentProcessId()));
    SetEnvironmentVariableW(kCrashedPidVariable, pid);
    SetEnvironmentVariableW(kCrashDumpVariable, job.written ? job.path : L"");
    wchar_t command[kPathCapacity * 2 + 8] = {};
    swprintf_s(command, L"\"%ls\" %ls", g_executable, g_notice);
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION process{};
    // No handles inherited, so the notice holds nothing of this process's open. No window of
    // a console's own either: ignored for takt4.exe, which is a window application, and what
    // keeps a console test binary standing in for it from opening one.
    if (CreateProcessW(nullptr, command, nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr,
                       nullptr, &startup, &process) != 0) {
        CloseHandle(process.hThread);
        CloseHandle(process.hProcess);
    }
}

DWORD WINAPI writeAndTell(void* parameter) {
    Job& job = *static_cast<Job*>(parameter);
    if (g_writeDump != nullptr) {
        const HANDLE file = CreateFileW(job.path, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                                        FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file != INVALID_HANDLE_VALUE) {
            MINIDUMP_EXCEPTION_INFORMATION exception{};
            exception.ThreadId = job.threadId;
            exception.ExceptionPointers = job.info;
            exception.ClientPointers = FALSE;
            // Every thread's stack and whatever the stacks point at, which is what turns
            // `takt4.exe+0xf80723` into a function and a line — without the whole heap, which
            // would make each dump hundreds of megabytes.
            const auto type = static_cast<MINIDUMP_TYPE>(
                MiniDumpWithThreadInfo | MiniDumpWithIndirectlyReferencedMemory |
                MiniDumpWithUnloadedModules | MiniDumpWithHandleData);
            job.written = g_writeDump(GetCurrentProcess(), GetCurrentProcessId(), file, type,
                                      job.info != nullptr ? &exception : nullptr, nullptr,
                                      nullptr) != FALSE;
            CloseHandle(file);
            if (!job.written) {
                DeleteFileW(job.path);
            }
        }
    }
    startNotice(job);
    return 0;
}

[[noreturn]] void endProcess(UINT code) {
    TerminateProcess(GetCurrentProcess(), code);
    for (;;) {
        Sleep(INFINITE); // TerminateProcess does not return for the calling process
    }
}

/// `claimed`: the caller has already taken `g_crashing` for this report (`reportHere`).
[[noreturn]] void report(EXCEPTION_POINTERS* info, UINT exitCode, bool claimed = false) {
    if (!claimed && g_crashing.exchange(true)) {
        if (g_reporter.load() == GetCurrentThreadId()) {
            endProcess(exitCode); // the report itself fell over
        }
        for (;;) {
            Sleep(INFINITE); // the first failure is being reported; it ends the process
        }
    }
    // The rig before the report: writing the dump holds every other thread still while it goes.
    // `g_reporter` is not this thread yet, so a hook that fell over itself would be waited on for
    // good — claimed for the length of it.
    if (const CrashReport::LetGo letGo = g_letGo.load(std::memory_order_acquire)) {
        g_reporter.store(GetCurrentThreadId());
        const ULONGLONG asked = GetTickCount64();
        while (!letGo(g_letGoUser.load(std::memory_order_relaxed)) &&
               GetTickCount64() - asked < CrashReport::kLetGoLimitMs) {
            Sleep(2);
        }
        g_reporter.store(0);
    }
    if (g_log != INVALID_HANDLE_VALUE) {
        std::fflush(stderr);
        FlushFileBuffers(g_log);
    }
    static Job job; // static: the crashing thread's stack may be the thing that is gone
    job.info = info;
    job.threadId = GetCurrentThreadId();
    SYSTEMTIME now{};
    GetLocalTime(&now);
    swprintf_s(job.path, L"%ls\\takt4-crash-%04u%02u%02u-%02u%02u%02u.dmp", g_directory,
               now.wYear, now.wMonth, now.wDay, now.wHour, now.wMinute, now.wSecond);
    // Written from a fresh thread: a stack overflow leaves no stack to write a dump from, and
    // the dump is better taken of a thread that is stopped than of the one doing the writing.
    DWORD reporter = 0;
    const HANDLE worker = CreateThread(nullptr, 512 * 1024, writeAndTell, &job, 0, &reporter);
    if (worker != nullptr) {
        g_reporter.store(reporter);
        WaitForSingleObject(worker, kReportLimitMs);
        CloseHandle(worker);
    } else {
        g_reporter.store(GetCurrentThreadId());
        writeAndTell(&job);
    }
    endProcess(exitCode);
}

/// A failure that is not an SEH exception, reported as if it were one, with a context captured
/// here — so the dump's stack is the stack of whatever called `terminate` or `abort`.
[[noreturn]] void reportHere(DWORD code) {
    // A second failure while the first is being reported goes straight to waiting for it to
    // end the process: the statics below are what the first one's dump is being written from.
    // **Claimed here, before they are written**, not looked at: two threads failing together both
    // passed a look, and the second overwrote the context the first one's dump was taken from.
    if (g_crashing.exchange(true)) {
        report(nullptr, 3);
    }
    static CONTEXT context;
    static EXCEPTION_RECORD record;
    RtlCaptureContext(&context);
    record = EXCEPTION_RECORD{};
    record.ExceptionCode = code;
#if defined(_M_X64)
    record.ExceptionAddress = reinterpret_cast<void*>(context.Rip);
#endif
    static EXCEPTION_POINTERS pointers;
    pointers.ExceptionRecord = &record;
    pointers.ContextRecord = &context;
    report(&pointers, 3, true);
}

LONG WINAPI onUnhandled(EXCEPTION_POINTERS* info) {
    report(info, info != nullptr && info->ExceptionRecord != nullptr
                     ? info->ExceptionRecord->ExceptionCode
                     : 3);
}

void onTerminate() {
    reportHere(CrashReport::kTerminateCode);
}

void onAbort(int) {
    // **First, before anything that could take time.** The runtime puts SIGABRT back to its
    // default before it calls this, so a second `abort()` on another thread while this one is
    // being reported ended the process there and then — exit code 3, no dump and no message.
    (void)std::signal(SIGABRT, onAbort);
    reportHere(CrashReport::kAbortCode);
}

void onInvalidParameter(const wchar_t*, const wchar_t*, const wchar_t*, unsigned int, uintptr_t) {
    reportHere(CrashReport::kInvalidParameterCode);
}

void onPureCall() {
    reportHere(CrashReport::kPureCallCode);
}

/// Points stderr — the CRT's and the process's — at `takt4.log`, unless something is already
/// there to receive it: a console takt4 was started from, or a pipe.
void redirectStderr() {
    const HANDLE existing = GetStdHandle(STD_ERROR_HANDLE);
    if (existing != nullptr && existing != INVALID_HANDLE_VALUE) {
        return;
    }
    // **One open, by the CRT.** In a process with no console the CRT's `stderr` is attached to
    // no descriptor at all (`_fileno` says -2), so pointing descriptor 2 somewhere changes
    // nothing for it; `freopen` is the documented way to give it a file. The first version
    // opened the log itself as well and `freopen` then failed against that second handle,
    // leaving `stderr` closed — measured: the next write was an invalid-parameter failure
    // rather than a line in the log.
    FILE* stream = nullptr;
    if (_wfreopen_s(&stream, g_logPath, L"w", stderr) != 0) {
        // Give the stream *something*, so that a write to it is discarded rather than refused.
        (void)_wfreopen_s(&stream, L"NUL", L"w", stderr);
        return;
    }
    // Unbuffered, so a line printed just before a crash is on disk when the process goes.
    std::setvbuf(stderr, nullptr, _IONBF, 0);
    // And the same handle as the process's stderr, which is what Rust asks for on every write —
    // so a Slint panic message lands in the same file, at the same file position, in order.
    g_log = reinterpret_cast<HANDLE>(_get_osfhandle(_fileno(stderr)));
    if (g_log == INVALID_HANDLE_VALUE || g_log == nullptr) {
        g_log = INVALID_HANDLE_VALUE;
        return;
    }
    SetStdHandle(STD_ERROR_HANDLE, g_log);
}

void copyInto(wchar_t (&out)[kPathCapacity], const std::wstring& text) {
    wcsncpy_s(out, text.c_str(), _TRUNCATE);
}

} // namespace

void CrashReport::install(const std::filesystem::path& directory, std::string_view notice) {
    // ASCII — an option or a test's name — so widened a character at a time.
    copyInto(g_notice, std::wstring(notice.begin(), notice.end()));
    copyInto(g_directory, directory.native());
    copyInto(g_logPath, (directory / "takt4.log").native());
    GetModuleFileNameW(nullptr, g_executable, kPathCapacity);

    // Looked up now, while the process is healthy: loading a DLL from inside a crash is how a
    // crash handler becomes a hang.
    if (const HMODULE dbghelp = LoadLibraryW(L"dbghelp.dll")) {
        // Through `void (*)()`, the one function type any other is cast to and from without a
        // compiler saying the two do not match: GetProcAddress hands back one that does not.
        g_writeDump = reinterpret_cast<MiniDumpWriteDumpFn>(
            reinterpret_cast<void (*)()>(GetProcAddress(dbghelp, "MiniDumpWriteDump")));
    }

    redirectStderr();

    SetUnhandledExceptionFilter(onUnhandled);
    // Per thread in MSVC's runtime, so this covers the UI thread. The others reach `abort` when
    // they terminate, which the signal handler below covers — SIGABRT's handler is global.
    std::set_terminate(onTerminate);
    std::signal(SIGABRT, onAbort);
    _set_invalid_parameter_handler(onInvalidParameter);
    _set_purecall_handler(onPureCall);
    // No "abort() has been called" box of the runtime's own, and no Windows Error Reporting
    // pass after this one: the handler has said everything, and one dialog is enough.
    _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
}

void CrashReport::letGoFirst(LetGo hook, void* user) noexcept {
    if (hook != nullptr) {
        g_letGoUser.store(user, std::memory_order_relaxed);
    }
    g_letGo.store(hook, std::memory_order_release);
}

bool CrashReport::tellAfterCrash() {
    wchar_t pid[16] = {};
    wchar_t dump[kPathCapacity] = {};
    const DWORD pidLength = GetEnvironmentVariableW(kCrashedPidVariable, pid, 16);
    const DWORD dumpLength = GetEnvironmentVariableW(kCrashDumpVariable, dump, kPathCapacity);
    // Gone from here on, so a takt4 started from this process does not carry them — and nor
    // the bench switch that made the crash, or starting again would only crash again. From both
    // copies of the environment: the runtime keeps one of its own, which is what `ui::run` reads
    // the bench switch from, and SetEnvironmentVariable alone left it there (measured: the takt4
    // that Yes started crashed again 1.5 s in); and the runtime's removal leaves Windows's copy
    // alone for a variable its own copy never had.
    for (const wchar_t* name : {kCrashedPidVariable, kCrashDumpVariable, L"TAKT4_TEST_CRASH"}) {
        (void)_wputenv_s(name, L"");
        SetEnvironmentVariableW(name, nullptr);
    }
    const bool hasDump = dumpLength > 0 && dumpLength < kPathCapacity;
    if (pidLength > 0 && pidLength < 16) {
        const DWORD crashed = std::wcstoul(pid, nullptr, 10);
        if (const HANDLE process = OpenProcess(SYNCHRONIZE, FALSE, crashed)) {
            WaitForSingleObject(process, kCrashedGoneLimitMs);
            CloseHandle(process);
        }
    }
    wchar_t text[kPathCapacity * 2 + 512] = {};
    swprintf_s(text,
               L"takt4 has stopped because of an error, and is no longer sending anything.\n\n"
               L"%ls%ls%ls\n"
               L"Settings are saved automatically a few seconds after every change, so little "
               L"or nothing should be lost.\n\nStart takt4 again now?",
               hasDump ? L"A crash report was saved as:\n" : L"No crash report could be written.",
               hasDump ? dump : L"", hasDump ? L"\n" : L"");
    return MessageBoxW(nullptr, text, L"takt4 has stopped",
                       MB_YESNO | MB_ICONERROR | MB_SYSTEMMODAL | MB_SETFOREGROUND) == IDYES;
}

void CrashReport::cleanExit() {
    if (g_log == INVALID_HANDLE_VALUE) {
        return;
    }
    // Anything still writing to stderr from here on writes to nowhere, which is what a window
    // application's stderr always was. The stream's descriptor is moved onto the null device
    // with `_dup2`, which closes the log's handle and — unlike reopening the stream — leaves
    // the stream exactly as it was if it fails: a closed `stderr` turns the next write into an
    // invalid-parameter crash, which is the last thing a clean exit should do.
    std::fflush(stderr);
    SetStdHandle(STD_ERROR_HANDLE, nullptr);
    int nowhere = -1;
    if (_wsopen_s(&nowhere, L"NUL", _O_WRONLY, _SH_DENYNO, 0) == 0 && nowhere >= 0) {
        if (_dup2(nowhere, _fileno(stderr)) == 0) {
            DeleteFileW(g_logPath);
        }
        _close(nowhere);
    }
    g_log = INVALID_HANDLE_VALUE;
}

void CrashReport::markSettled() {
    if (g_log == INVALID_HANDLE_VALUE) {
        return; // stderr is a console or a pipe, and there is no log to leave
    }
    std::fprintf(stderr, "%.*s\n", static_cast<int>(kSettledLine.size()), kSettledLine.data());
}

std::filesystem::path CrashReport::takeLeftoverLog(const std::filesystem::path& directory) {
    const std::filesystem::path log = directory / "takt4.log";
    // Opened without sharing first: another takt4 running from the same folder holds its log
    // open, and renaming a live one would report a crash that has not happened.
    const HANDLE probe = CreateFileW(log.c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING,
                                     FILE_ATTRIBUTE_NORMAL, nullptr);
    if (probe == INVALID_HANDLE_VALUE) {
        return {};
    }
    CloseHandle(probe);
    SYSTEMTIME now{};
    GetLocalTime(&now);
    wchar_t stamp[32] = {};
    swprintf_s(stamp, L"%04u%02u%02u-%02u%02u%02u", now.wYear, now.wMonth, now.wDay, now.wHour,
               now.wMinute, now.wSecond);
    // Never over another: a launch that falls over at once and is started again can leave its log
    // in the same second as the one before, and that one used to stay where it was, unreported,
    // for the session after to start its own log over.
    for (int again = 0; again < 100; ++again) {
        wchar_t name[64] = {};
        if (again == 0) {
            swprintf_s(name, L"takt4-unclean-%ls.log", stamp);
        } else {
            swprintf_s(name, L"takt4-unclean-%ls-%d.log", stamp, again);
        }
        const std::filesystem::path kept = directory / name;
        if (MoveFileExW(log.c_str(), kept.c_str(), 0) != 0) {
            return kept;
        }
        if (const DWORD error = GetLastError();
            error != ERROR_ALREADY_EXISTS && error != ERROR_FILE_EXISTS) {
            return {};
        }
    }
    return {};
}

namespace {

/// Deeper until the stack runs out. Each frame writes an array of its own and adds to what the
/// next returns, so the optimiser can neither drop the frames nor turn the calls into a loop.
int deeper(int depth) {
    volatile int here = depth; // a volatile parameter is deprecated since C++20; a local is not
    volatile char frame[1024];
    frame[0] = static_cast<char>(here);
    return here < 0 ? frame[0] : deeper(here + 1) + frame[0];
}

} // namespace

void CrashReport::crashOnPurpose(const std::string& how) {
    if (how == "access-violation") {
        volatile int* nowhere = nullptr;
        *nowhere = 1;
    } else if (how == "stack-overflow") {
        (void)deeper(0);
    } else if (how == "terminate") {
        std::terminate();
    } else if (how == "abort") {
        std::abort();
    } else if (how == "invalid-parameter") {
        // A CRT function handed an argument it refuses, which is what reaches the handler.
        char buffer[4] = {};
        (void)strcpy_s(buffer, sizeof(buffer), nullptr);
    } else if (how == "pure-call") {
        // The classic way to reach one: a base constructor calling a pure virtual through a
        // non-virtual helper, while the object is still only a base.
        struct Base {
            Base() { start(); }
            virtual ~Base() = default;
            Base(const Base&) = delete;
            Base& operator=(const Base&) = delete;
            void start() { run(); }
            virtual void run() = 0;
        };
        struct Derived final : Base {
            void run() override {}
        };
        const Derived derived;
        (void)derived;
    }
}

} // namespace takt4::ui

#else

namespace takt4::ui {

void CrashReport::install(const std::filesystem::path&, std::string_view) {}
void CrashReport::letGoFirst(LetGo, void*) noexcept {}
bool CrashReport::tellAfterCrash() {
    return false;
}
void CrashReport::cleanExit() {}
std::filesystem::path CrashReport::takeLeftoverLog(const std::filesystem::path&) {
    return {};
}
void CrashReport::markSettled() {}
void CrashReport::crashOnPurpose(const std::string&) {}

} // namespace takt4::ui

#endif

namespace takt4::ui {

bool CrashReport::endedEarly(const std::filesystem::path& leftover) {
    std::ifstream in(leftover, std::ios::binary);
    if (!in) {
        return false; // nothing to tell by
    }
    const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    return text.find(kSettledLine) == std::string::npos;
}

void CrashReport::pruneReports(const std::filesystem::path& directory, std::size_t keep) {
    std::vector<std::filesystem::path> dumps;
    std::vector<std::filesystem::path> logs;
    std::error_code error;
    for (std::filesystem::directory_iterator it(directory, error), end; !error && it != end;
         it.increment(error)) {
        // **Not `path::string()`**, which throws on Windows for a name the ANSI code page cannot
        // spell: the folder is the exe's own, and a download opened beside "ライブ.mp3" crashed
        // here at every launch — the crash dialog's restart included (`io::pathText`).
        const std::string name = io::pathText(it->path().filename());
        if (name.rfind("takt4-crash-", 0) == 0 && it->path().extension() == ".dmp") {
            dumps.push_back(it->path());
        } else if (name.rfind("takt4-unclean-", 0) == 0 && it->path().extension() == ".log") {
            logs.push_back(it->path());
        }
    }
    // Named by when they were written, to the second and zero-padded: in order of name is in
    // order of time.
    for (std::vector<std::filesystem::path>* kind : {&dumps, &logs}) {
        std::sort(kind->begin(), kind->end());
        for (std::size_t i = 0; i + keep < kind->size(); ++i) {
            std::filesystem::remove((*kind)[i], error);
        }
    }
}

} // namespace takt4::ui
