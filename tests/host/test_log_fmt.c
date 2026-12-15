/* Host test for the log line truncation, src/log_fmt.h. */
#include "log_fmt.h"

#include "test.h"

#include <string.h>

static size_t fmt(char *buf, size_t size, const char *f, ...) {
    va_list ap;
    va_start(ap, f);
    size_t n = log_format(buf, size, f, ap);
    va_end(ap);
    return n;
}

static void test_short_line(void) {
    char buf[32];
    CHECK_EQ(fmt(buf, sizeof buf, "a %d\r\n", 5), 5u);
    CHECK(memcmp(buf, "a 5\r\n", 5) == 0);
}

static void test_exact_fit(void) {
    char buf[8]; /* 7 characters fit */
    CHECK_EQ(fmt(buf, sizeof buf, "abcde\r\n"), 7u);
    CHECK(memcmp(buf, "abcde\r\n", 7) == 0);
}

static void test_truncated_line_keeps_line_end(void) {
    char buf[8];
    CHECK_EQ(fmt(buf, sizeof buf, "abcdefghij\r\n"), 7u);
    CHECK(memcmp(buf, "abcde\r\n", 7) == 0);
    char big[192];
    char src[400];
    memset(src, 'x', sizeof src);
    memcpy(src + 300, "\r\n", 3);
    CHECK_EQ(fmt(big, sizeof big, "%s", src), 191u);
    CHECK(big[189] == '\r' && big[190] == '\n');
}

int main(void) {
    test_short_line();
    test_exact_fit();
    test_truncated_line_keeps_line_end();
    return TEST_REPORT("test_log_fmt");
}
