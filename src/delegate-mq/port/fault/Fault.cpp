// Default FaultHandler()/WatchdogHandler(). An application that provides its
// own defines DMQ_CUSTOM_FAULT_HANDLER, and this file compiles to nothing, so
// it can stay in a build that adds every DelegateMQ source (see src/DelegateMQ.cpp).
#include "delegate-mq/delegate/DelegateSelect.h"
#if !defined(DMQ_CUSTOM_FAULT_HANDLER)

#include "delegate-mq/extras/util/Fault.h"
// dmq::CriticalSection (the embedded halt), DMQ_LOG_ERR and the DMQ_* constants
#include "delegate-mq/delegate/DelegateOpt.h"
#include <atomic>
#include <cstdio>
#include <cstdlib>

#ifdef _WIN32
#include <windows.h>
#include <dbghelp.h>
#include <tlhelp32.h>
#pragma comment(lib, "dbghelp.lib")
#endif

#ifdef __linux__
#include <execinfo.h>
#include <csignal>
#include <sys/select.h>
#include <unistd.h>
#endif

namespace dmq::util {

// Set by the first FaultHandler() call: a fault while handling one (in the
// hook, the log handler, the stack trace, or abort()'s SIGABRT on Linux) goes
// straight to Halt(). Plain loads and stores: no libatomic call on cores
// without atomic instructions. Constant-initialized, so no guard.
static std::atomic<bool> s_inFault{false};

#if !defined(_WIN32) && !defined(__linux__) && !defined(__APPLE__) && !defined(ESP_PLATFORM)
// Written on every pass of the halt loop: an infinite loop with no side effect
// is undefined in C++ before P2809, and clang deletes it (the function then
// runs on into whatever code follows)
static volatile unsigned s_haltSpin;
#endif

/// Stop: end the process on a desktop OS, or stop the system on an MCU.
DMQ_NORETURN static void Halt()
{
#if defined(__linux__)
    // abort() raises SIGABRT, which InstallCrashHandlers() routes back here:
    // take the default action (end the process, core dump) instead
    std::signal(SIGABRT, SIG_DFL);
    abort();
#elif defined(_WIN32) || defined(__APPLE__)
    abort();
#elif defined(ESP_PLATFORM)
    // ESP-IDF: abort() is its panic path, which prints a backtrace and then
    // reboots or halts as the project configures (CONFIG_ESP_SYSTEM_PANIC_*).
    // Spinning here instead starves the idle task, and ESP-IDF's task
    // watchdog then repeats a warning every few seconds, burying this line.
    abort();
#else
    // Mask interrupts before spinning, so ISRs and other tasks stop running on
    // the corrupted state; a debugger can still attach. Never released. On
    // FreeRTOS this masks the interrupts at or below
    // configMAX_SYSCALL_INTERRUPT_PRIORITY (taskENTER_CRITICAL()); higher
    // priority ones keep running.
    dmq::CriticalSection haltLock;
    haltLock.lock();
    for (;;) {
        s_haltSpin = 0;
    }
#endif
}

#ifdef __linux__
static void LinuxSignalHandler(int sig) {
    const char* name = "Unknown Signal";
    switch (sig) {
        case SIGSEGV: name = "SIGSEGV (Segmentation Fault)"; break;
        case SIGABRT: name = "SIGABRT (Abort)"; break;
        case SIGFPE:  name = "SIGFPE (Floating Point Exception)"; break;
        case SIGILL:  name = "SIGILL (Illegal Instruction)"; break;
        case SIGBUS:  name = "SIGBUS (Bus Error)"; break;
    }
    FaultHandler(name, static_cast<unsigned short>(sig));
}

void InstallCrashHandlers() {
    // Not SIGTERM: a stop request (systemd, kill, CI) is not a crash
    std::signal(SIGSEGV, LinuxSignalHandler);
    std::signal(SIGABRT, LinuxSignalHandler);
    std::signal(SIGFPE,  LinuxSignalHandler);
    std::signal(SIGILL,  LinuxSignalHandler);
    std::signal(SIGBUS,  LinuxSignalHandler);
}
#endif

#ifdef _WIN32
// The faulting thread's registers at the exception, set by WindowsExceptionFilter()
// for PrintAllThreadsStackTraces(): the thread's own context inside the filter
// can't be unwound back past the exception dispatch to the faulting code.
static const CONTEXT* s_exceptionContext = nullptr;

static LONG WINAPI WindowsExceptionFilter(EXCEPTION_POINTERS* pExceptionPointers) {
    if (pExceptionPointers) {
        s_exceptionContext = pExceptionPointers->ContextRecord;
        const EXCEPTION_RECORD* rec = pExceptionPointers->ExceptionRecord;
        if (rec) {
            printf("\nException 0x%08lX at %p", static_cast<unsigned long>(rec->ExceptionCode), rec->ExceptionAddress);
            if (rec->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && rec->NumberParameters >= 2)
                printf(" (%s address %p)", rec->ExceptionInformation[0] == 0 ? "reading" :
                       rec->ExceptionInformation[0] == 1 ? "writing" : "executing",
                       reinterpret_cast<void*>(rec->ExceptionInformation[1]));
            printf("\n");
            fflush(stdout);
        }
    }
    FaultHandler("Windows Unhandled Exception", 0);
}

void InstallCrashHandlers() {
    SetUnhandledExceptionFilter(WindowsExceptionFilter);
}
#endif

#if !defined(_WIN32) && !defined(__linux__)
void InstallCrashHandlers() {
    // Stub for other platforms
}
#endif

#ifdef _WIN32
// Walks a thread's stack from `start`: another (suspended) thread's context,
// the calling thread's (RtlCaptureContext()), or the exception's.
static void PrintStackTraceWindows(HANDLE hThread, const char* threadName, const CONTEXT* start = nullptr) {

    DWORD tid = GetThreadId(hThread);
    printf("\n--- Stack Trace: %s (TID: %lu) ---\n", (threadName ? threadName : "Unknown"), tid);
    fflush(stdout);

    CONTEXT context = { 0 };
    if (start) {
        context = *start;   // StackWalk64() updates it
    } else if (GetThreadId(hThread) == GetCurrentThreadId()) {
        // GetThreadContext() isn't valid for the calling thread
        RtlCaptureContext(&context);
    } else {
        context.ContextFlags = CONTEXT_FULL;
        if (!GetThreadContext(hThread, &context)) {
            printf("  Failed to get thread context (Error: %lu)\n", GetLastError());
            fflush(stdout);
            return;
        }
    }

    STACKFRAME64 stackFrame = { 0 };
#ifdef _M_IX86
    DWORD machineType = IMAGE_FILE_MACHINE_I386;
    stackFrame.AddrPC.Offset = context.Eip;
    stackFrame.AddrPC.Mode = AddrModeFlat;
    stackFrame.AddrFrame.Offset = context.Ebp;
    stackFrame.AddrFrame.Mode = AddrModeFlat;
    stackFrame.AddrStack.Offset = context.Esp;
    stackFrame.AddrStack.Mode = AddrModeFlat;
#elif _M_X64
    DWORD machineType = IMAGE_FILE_MACHINE_AMD64;
    stackFrame.AddrPC.Offset = context.Rip;
    stackFrame.AddrPC.Mode = AddrModeFlat;
    stackFrame.AddrFrame.Offset = context.Rsp;
    stackFrame.AddrFrame.Mode = AddrModeFlat;
    stackFrame.AddrStack.Offset = context.Rsp;
    stackFrame.AddrStack.Mode = AddrModeFlat;
#else
    return;
#endif

    HANDLE hProcess = GetCurrentProcess();
    int frameCount = 0;
    while (StackWalk64(machineType, hProcess, hThread, &stackFrame, &context, NULL, SymFunctionTableAccess64, SymGetModuleBase64, NULL)) {
        if (stackFrame.AddrPC.Offset == 0 || frameCount++ > 50) break;

        alignas(SYMBOL_INFO) char buffer[sizeof(SYMBOL_INFO) + MAX_SYM_NAME * sizeof(TCHAR)];
        PSYMBOL_INFO pSymbol = reinterpret_cast<PSYMBOL_INFO>(buffer);
        pSymbol->SizeOfStruct = sizeof(SYMBOL_INFO);
        pSymbol->MaxNameLen = MAX_SYM_NAME;

        DWORD64 displacement = 0;
        if (SymFromAddr(hProcess, stackFrame.AddrPC.Offset, &displacement, pSymbol)) {
            IMAGEHLP_LINE64 line = { 0 };
            line.SizeOfStruct = sizeof(IMAGEHLP_LINE64);
            DWORD lineDisplacement = 0;
            if (SymGetLineFromAddr64(hProcess, stackFrame.AddrPC.Offset, &lineDisplacement, &line)) {
                printf("  %s [%s:%lu]\n", pSymbol->Name, line.FileName, line.LineNumber);
            } else {
                printf("  %s (no line info)\n", pSymbol->Name);
            }
        } else {
            printf("  0x%llX (no symbol info)\n", stackFrame.AddrPC.Offset);
        }
        fflush(stdout);
    }
}

static void PrintAllThreadsStackTraces() {
    printf("\nCapturing stack traces for all threads...\n");
    fflush(stdout);

    HANDLE hProcess = GetCurrentProcess();
    SymSetOptions(SYMOPT_LOAD_LINES | SYMOPT_UNDNAME);

    // Use FALSE for fInvadeProcess to avoid Error 87 in some environments.
    // Symbols will be loaded on-demand.
    if (!SymInitialize(hProcess, NULL, FALSE)) {
        printf("SymInitialize failed (Error: %lu)\n", GetLastError());
        fflush(stdout);
        return;
    }

    // Refresh modules manually since we didn't invade
    SymRefreshModuleList(hProcess);

    DWORD currentProcessId = GetCurrentProcessId();
    DWORD currentThreadId = GetCurrentThreadId();
    HANDLE hSnapshot = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);

    if (hSnapshot != INVALID_HANDLE_VALUE) {
        THREADENTRY32 te = { 0 };
        te.dwSize = sizeof(THREADENTRY32);

        if (Thread32First(hSnapshot, &te)) {
            do {
                if (te.th32OwnerProcessID == currentProcessId) {
                    if (te.th32ThreadID == currentThreadId) {
                        if (s_exceptionContext)
                            PrintStackTraceWindows(GetCurrentThread(), "Faulting Thread", s_exceptionContext);
                        else
                            PrintStackTraceWindows(GetCurrentThread(), "Fault/Watchdog Thread");
                    } else {
                        HANDLE hThread = OpenThread(THREAD_ALL_ACCESS, FALSE, te.th32ThreadID);
                        if (hThread) {
                            // A thread that couldn't be suspended would be walked while it runs
                            if (SuspendThread(hThread) != static_cast<DWORD>(-1)) {
                                PrintStackTraceWindows(hThread, "Suspended Thread");
                                ResumeThread(hThread);
                            } else {
                                printf("\n--- TID %lu: SuspendThread failed (Error: %lu) ---\n",
                                    te.th32ThreadID, GetLastError());
                            }
                            CloseHandle(hThread);
                        }
                    }
                }
            } while (Thread32Next(hSnapshot, &te));
        }
        CloseHandle(hSnapshot);
    }
    SymCleanup(hProcess);
    printf("\nStack trace capture complete.\n");
    fflush(stdout);
}
#endif

#ifdef __linux__
static void PrintStackTraceLinux() {
    void* array[50];
    const int size = backtrace(array, 50);
    printf("\n--- Stack Trace (Current Thread) ---\n");
    fflush(stdout);
    // backtrace_symbols_fd(), not backtrace_symbols(): no malloc, which may be
    // what faulted (a corrupted heap) or not safe in a signal handler
    backtrace_symbols_fd(array, size, STDOUT_FILENO);
}
#endif

//----------------------------------------------------------------------------
// FaultHandler
//----------------------------------------------------------------------------
DMQ_NORETURN void FaultHandler(const char* file, unsigned short line)
{
    if (file == nullptr)
        file = "?";

    // A fault while handling a fault: report it and stop at once
    if (s_inFault.load())
    {
        printf("\nFaultHandler: fault while handling a fault: %s line %u\n",
            file, static_cast<unsigned int>(line));
        fflush(stdout);
        Halt();
    }
    s_inFault.store(true);

    // 1. PRINT FIRST
    printf("\n************************************************\n");
    printf("FaultHandler called. Application terminated.\n");
    printf("File: %s Line: %u\n", file, static_cast<unsigned int>(line));
    printf("************************************************\n");
    fflush(stdout);

    // 2. The application's capture (SetFaultHook()), if any
    RunFaultHook(file, line);

#if defined(_WIN32) || defined(__linux__)
    DMQ_LOG_ERR("Fault", "FaultHandler File=%s Line=%u", file, static_cast<unsigned>(line));
#endif

    // 3. PRINT STACK TRACES
#ifdef _WIN32
    PrintAllThreadsStackTraces();
#elif defined(__linux__)
    PrintStackTraceLinux();
#endif

    // 4. Break only if interactive or specifically desired
#ifdef _WIN32
    if (IsDebuggerPresent()) {
        DebugBreak();
    }
#endif

    // 5. Force exit
#if defined(__linux__)
    printf("\nTerminating application...\n");
    fflush(stdout);

    // Under a terminal wrapper (like xterm -e) the console closes as soon as
    // the process ends: wait for Enter so the crash report can be read. Only
    // on a terminal: a daemon, systemd service or CI run ends at once.
    if (dmq::FAULT_EXIT_WAIT_SEC > 0 && isatty(STDIN_FILENO)) {
        printf("Press Enter to exit (or wait %us)...", static_cast<unsigned>(dmq::FAULT_EXIT_WAIT_SEC));
        fflush(stdout);
        struct timeval tv;
        fd_set fds;
        tv.tv_sec = static_cast<time_t>(dmq::FAULT_EXIT_WAIT_SEC);
        tv.tv_usec = 0;
        FD_ZERO(&fds);
        FD_SET(STDIN_FILENO, &fds);
        if (select(STDIN_FILENO + 1, &fds, NULL, NULL, &tv) > 0) {
            (void)getchar();
        }
    }
#elif defined(_WIN32)
    printf("\nTerminating application...\n");
    fflush(stdout);
#endif
    Halt();
}

} // namespace dmq::util

extern "C" DMQ_NORETURN void FaultHandler(const char* file, unsigned short line)
{
    dmq::util::FaultHandler(file, line);
}

extern "C" void InstallCrashHandlers()
{
    dmq::util::InstallCrashHandlers();
}

extern "C" DMQ_NORETURN void WatchdogHandler(const char* threadName)
{
    if (threadName == nullptr)
        threadName = "?";
#if defined(_WIN32) || defined(__linux__)
    printf("\n************************************************\n");
    printf("WATCHDOG EXPIRED: %s\n", threadName);
    printf("************************************************\n\n");
    fflush(stdout);
    // The watchdog hook has already run; DMQ_ASSERT() (for the stack traces)
    // mustn't also call the fault hook. The process ends here.
    dmq::util::SetFaultHook(nullptr);
    DMQ_ASSERT();
#else
    // ESP-IDF: its panic path; an MCU: interrupts masked (FaultHandler())
    printf("WATCHDOG EXPIRED: %s\r\n", threadName);
    fflush(stdout);
    dmq::util::Halt();
#endif
}

#endif // !DMQ_CUSTOM_FAULT_HANDLER
