#ifndef LOG_FMT_H
#define LOG_FMT_H

/* Line formatting of log_printf (src/log.c), header only so the host test
 * (tests/host/test_log_fmt.c) runs the same code. */

#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>

/* Formats into buf (size >= 3). Returns the number of bytes to write. A line
 * that does not fit is cut at size - 1 characters and always ends with
 * "\r\n" (the last two characters are replaced), so it never runs into the
 * next line in the RTT log. Every LOG() format ends with "\r\n". */
static inline size_t log_format(char *buf, size_t size, const char *fmt, va_list ap) {
    int n = vsnprintf(buf, size, fmt, ap);
    if (n <= 0) {
        return 0;
    }
    if ((size_t)n > size - 1) {
        n          = (int)(size - 1);
        buf[n - 2] = '\r';
        buf[n - 1] = '\n';
    }
    return (size_t)n;
}

#endif
