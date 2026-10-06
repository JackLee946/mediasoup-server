/************************************************************************
* @Copyright: 2023-2024
* @FileName: srv_crash_handler.cpp
* @Description: Native crash handler implementation.
* @Version: 1.0.0
* @Author: mediasoup-server
* @CreateTime: 2026-07-20
*************************************************************************/

#include "srv_crash_handler.h"
#include "srv_logger.h"

#include <cstdio>
#include <cstdlib>
#include <csignal>
#include <cstdint>

#if defined(_WIN32)
  #include <windows.h>
  #include <dbghelp.h>
  #pragma comment(lib, "dbghelp.lib")
#else
  #include <execinfo.h>
  #include <unistd.h>
#endif

namespace srv {

namespace {

// Write a mini dump next to the running executable. Best-effort: if it fails
// we still want to log the crash before exiting.
void writeMiniDump([[maybe_unused]] const char* tag)
{
#if defined(_WIN32)
    HMODULE dbghelp = ::LoadLibraryA("dbghelp.dll");
    if (!dbghelp) {
        return;
    }

    using MiniDumpWriteDumpFn = BOOL (WINAPI *)(
        HANDLE, DWORD, HANDLE, MINIDUMP_TYPE,
        PMINIDUMP_EXCEPTION_INFORMATION, PMINIDUMP_USER_STREAM_INFORMATION,
        PMINIDUMP_CALLBACK_INFORMATION);

    auto fn = reinterpret_cast<MiniDumpWriteDumpFn>(
        ::GetProcAddress(dbghelp, "MiniDumpWriteDump"));
    if (!fn) {
        return;
    }

    char dumpPath[MAX_PATH] = { 0 };
    ::GetModuleFileNameA(nullptr, dumpPath, MAX_PATH);
    // strip the .exe and append a tag + .dmp
    char* dot = nullptr;
    for (char* p = dumpPath; *p; ++p) {
        if (*p == '.') dot = p;
    }
    if (dot) *dot = '\0';
    std::snprintf(dumpPath + std::strlen(dumpPath),
                  sizeof(dumpPath) - std::strlen(dumpPath),
                  ".%s.dmp", tag);

    HANDLE file = ::CreateFileA(
        dumpPath, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
        FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        return;
    }

    MINIDUMP_EXCEPTION_INFORMATION mei{};
    mei.ThreadId = ::GetCurrentThreadId();
    mei.ExceptionPointers = nullptr; // not strictly needed for MiniDumpWithDataSegs
    mei.ClientPointers = FALSE;

    // MiniDumpWithDataSegs is small but includes globals/stack - enough to
    // inspect local variables in WinDbg for a release build.
    fn(::GetCurrentProcess(), ::GetCurrentProcessId(), file,
       static_cast<MINIDUMP_TYPE>(MiniDumpWithDataSegs | MiniDumpWithHandleData),
       nullptr, nullptr, nullptr);

    ::CloseHandle(file);
#endif
}

// Capture a backtrace into the log. We use a static buffer of addresses to
// avoid any allocation that could itself fail inside a crash handler.
void logBacktrace(const char* tag)
{
#if defined(_WIN32)
    void* addrs[64] = { nullptr };
    USHORT count = ::CaptureStackBackTrace(0, 64, addrs, nullptr);

    HANDLE process = ::GetCurrentProcess();
    HMODULE dbghelp = ::LoadLibraryA("dbghelp.dll");
    if (dbghelp) {
        using SymInitializeFn = BOOL (WINAPI *)(HANDLE, LPCSTR, BOOL);
        using SymFromAddrFn   = BOOL (WINAPI *)(HANDLE, DWORD64, PDWORD64, PSYMBOL_INFO);
        auto symInit = reinterpret_cast<SymInitializeFn>(::GetProcAddress(dbghelp, "SymInitialize"));
        auto symFromAddr = reinterpret_cast<SymFromAddrFn>(::GetProcAddress(dbghelp, "SymFromAddr"));
        if (symInit && symFromAddr) {
            symInit(process, nullptr, TRUE);

            SRV_LOGE("FATAL: backtrace (count=%u)", count);
            for (USHORT i = 0; i < count; ++i) {
                char buf[sizeof(SYMBOL_INFO) + MAX_SYM_NAME] = { 0 };
                auto info = reinterpret_cast<PSYMBOL_INFO>(buf);
                info->SizeOfStruct = sizeof(SYMBOL_INFO);
                info->MaxNameLen = MAX_SYM_NAME;
                DWORD64 disp = 0;
                if (symFromAddr(process,
                                reinterpret_cast<DWORD64>(addrs[i]),
                                &disp, info)) {
                    SRV_LOGE("  #%02u  %s + 0x%llx",
                             i, info->Name,
                             static_cast<unsigned long long>(disp));
                } else {
                    SRV_LOGE("  #%02u  0x%p", i, addrs[i]);
                }
            }
        } else {
            SRV_LOGE("FATAL: backtrace unavailable (dbghelp exports missing)");
        }
        ::FreeLibrary(dbghelp);
    } else {
        SRV_LOGE("FATAL: dbghelp.dll not loaded, raw addresses:");
        for (USHORT i = 0; i < count; ++i) {
            SRV_LOGE("  #%02u  0x%p", i, addrs[i]);
        }
    }
#else
    void* addrs[64] = { nullptr };
    int count = ::backtrace(addrs, 64);
    char** syms = ::backtrace_symbols(addrs, count);
    SRV_LOGE("FATAL: backtrace (count=%d, tag=%s)", count, tag);
    if (syms) {
        for (int i = 0; i < count; ++i) {
            SRV_LOGE("  #%02d  %s", i, syms[i]);
        }
        std::free(syms);
    }
#endif
}

void reportAndExit(const char* tag, unsigned long code, void* addr)
{
    // Don't use SRV_LOGE inside the SEH filter on Windows; fprintf is
    // safe(r) because our log file is a plain FILE*.
    if (::srv::g_srvLogFile) {
        std::fflush(::srv::g_srvLogFile);
    }
    SRV_LOGE("FATAL: unhandled %s (code=0x%lx, addr=%p)",
             tag, code, addr);
    logBacktrace(tag);
    writeMiniDump(tag);
    if (::srv::g_srvLogFile) {
        std::fflush(::srv::g_srvLogFile);
    }
    // Use _exit to skip C++ static destructors - they may crash again on
    // a corrupted heap.
#if defined(_WIN32)
    ::_exit(static_cast<int>(0xDEAD0000u | (code & 0xFFFFu)));
#else
    ::_exit(0xDEAD);
#endif
}

#if defined(_WIN32)
LONG WINAPI sehFilter(struct _EXCEPTION_POINTERS* ep)
{
    DWORD code = ep ? ep->ExceptionRecord->ExceptionCode
                    : static_cast<DWORD>(-1);
    void* addr = ep ? ep->ExceptionRecord->ExceptionAddress
                    : nullptr;
    reportAndExit("SEH exception", code, addr);
    return EXCEPTION_EXECUTE_HANDLER; // unreachable
}

void WINAPI invalidParamHandler(const wchar_t* expr,
                                const wchar_t* func,
                                const wchar_t* file,
                                unsigned int line,
                                uintptr_t /*reserved*/)
{
    char buf[512] = { 0 };
    std::snprintf(buf, sizeof(buf),
                  "CRT invalid parameter: expr=%S func=%S file=%S line=%u",
                  expr ? expr : L"(null)",
                  func ? func : L"(null)",
                  file ? file : L"(null)",
                  line);
    SRV_LOGE("FATAL: %s", buf);
    reportAndExit("CRT invalid parameter", 0, nullptr);
}

void WINAPI pureCallHandler()
{
    reportAndExit("pure virtual call", 0, nullptr);
}
#endif

void onSignal(int sig)
{
    void* addr = nullptr;
#if !defined(_WIN32)
    // On POSIX, raise(SIGSEGV) already gives us the faulting PC via ucontext.
    // We don't have a portable way here, so leave addr as nullptr.
#endif
    reportAndExit("signal", static_cast<unsigned long>(sig), addr);
}

} // namespace

void installCrashHandlers()
{
#if defined(_WIN32)
    ::SetUnhandledExceptionFilter(sehFilter);
    ::_set_invalid_parameter_handler(invalidParamHandler);
    ::_set_purecall_handler(pureCallHandler);
#endif
    std::signal(SIGABRT, onSignal);
    std::signal(SIGSEGV, onSignal);
    std::signal(SIGILL,  onSignal);
    std::signal(SIGFPE,  onSignal);
#if !defined(_WIN32)
    std::signal(SIGBUS,  onSignal);
#endif
}

} // namespace srv
