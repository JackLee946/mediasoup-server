/************************************************************************
* @Copyright: 2023-2024
* @FileName: srv_crash_handler.h
* @Description: Native crash handler (Windows SEH / Linux signals) that
*              captures unhandled exceptions, dumps context to the log,
*              and writes a minidump for post-mortem analysis.
* @Version: 1.0.0
* @Author: mediasoup-server
* @CreateTime: 2026-07-20
*************************************************************************/

#pragma once

namespace srv {

/**
 * Install process-wide crash handlers.
 *
 * Behavior:
 *  - Logs a clear FATAL entry with the exception code, faulting address,
 *    and a short stack trace (resolved via CaptureStackBackTrace / backtrace).
 *  - Writes a minidump (.dmp) file next to the executable so the crash can
 *    be opened in WinDbg / Visual Studio for full analysis.
 *  - Exits with code 0xDEAD so it is obvious the process was killed by a
 *    crash handler rather than a normal shutdown.
 *
 * Must be called once at program start, before any other initialization
 * that may itself crash.
 */
void installCrashHandlers();

} // namespace srv
