// components/plog/src/plog.c
#include "plog.h"

#include <stdbool.h>
#include <stdio.h>
#include <string.h>

static plog_sink_t s_sink;
static void *s_user;
static plog_level_t s_level = PLOG_INFO;
static plog_stats_t s_stats;

void plog_init(void) {
    s_sink = 0;
    s_user = 0;
    s_level = PLOG_INFO;
    plog_reset_stats();
}

void plog_set_sink(plog_sink_t sink, void *user) {
    s_sink = sink;
    s_user = user;
}

void plog_set_level(plog_level_t level) {
    if (level > PLOG_DEBUG) level = PLOG_DEBUG;
    s_level = level;
}

plog_level_t plog_get_level(void) {
    return s_level;
}

plog_stats_t plog_get_stats(void) {
    return s_stats;
}

void plog_reset_stats(void) {
    memset(&s_stats, 0, sizeof(s_stats));
}

int plog_write(plog_level_t level, const char *tag, const char *fmt, ...) {
    if (fmt == 0) return 0;
    if (level > s_level) return 0;

    char line[PLOG_LINE_MAX];
    va_list args;
    va_start(args, fmt);
    const int written = vsnprintf(line, sizeof(line), fmt, args);
    va_end(args);

    if (written < 0) {
        s_stats.errors++;
        return 0;
    }
    if ((size_t)written >= sizeof(line)) {
        s_stats.truncated++;  // 内容已截断,但仍按一行输出
    }

    s_stats.lines++;
    if (level == PLOG_ERROR) s_stats.errors++;
    if (level == PLOG_WARN) s_stats.warns++;

    if (s_sink) s_sink(level, tag ? tag : "-", line, s_user);
    return 1;
}
