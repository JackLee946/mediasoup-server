/************************************************************************
* @FileName: log.h
* @Desc    : stderr 日志（sfu 会把 worker stderr 重定向到
*            %TEMP%\caption_worker.log，格式与 python 版对齐）
*************************************************************************/

#pragma once

#include <cstdarg>
#include <cstdio>

namespace cap {

inline void logv(const char* fmt, va_list ap)
{
    char msg[2048];
    vsnprintf(msg, sizeof(msg), fmt, ap);
    fprintf(stderr, "[caption_asr] %s\n", msg);
    fflush(stderr);
}

inline void logf(const char* fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    logv(fmt, ap);
    va_end(ap);
}

} // namespace cap
