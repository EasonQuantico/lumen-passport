// components/plog/include/plog.h
// 极小的日志包装层:一个可分派的输出口 + 级别过滤 + 错误计数。
//
// 为什么不直接用 ESP_LOGx:固件里最需要被 host 测试盯住的是"日志不该拖慢收帧",
// 所以这里只承诺"格式化进一个固定长度栈缓冲,再交给 sink",sink 由上层决定是
// esp_log_write 还是串口直写。计数器让 app 的 state 消息能报出内部错误数。
#pragma once

#include <stdarg.h>
#include <stdint.h>

typedef enum {
    PLOG_ERROR = 0,
    PLOG_WARN = 1,
    PLOG_INFO = 2,
    PLOG_DEBUG = 3,
} plog_level_t;

// sink 收到的是已格式化好的单行文本(不含换行)。user 由 plog_set_sink 传入。
typedef void (*plog_sink_t)(plog_level_t level, const char *tag, const char *line, void *user);

typedef struct {
    uint32_t errors;
    uint32_t warns;
    uint32_t lines;
    uint32_t truncated;  // 格式化结果超过内部缓冲被截断的次数
} plog_stats_t;

void plog_init(void);
void plog_set_sink(plog_sink_t sink, void *user);
void plog_set_level(plog_level_t level);
plog_level_t plog_get_level(void);
plog_stats_t plog_get_stats(void);
void plog_reset_stats(void);

// 低于当前级别的调用直接返回,不格式化。返回实际写入 sink 的行数(0 或 1)。
int plog_write(plog_level_t level, const char *tag, const char *fmt, ...);

#define PLOGE(tag, ...) plog_write(PLOG_ERROR, tag, __VA_ARGS__)
#define PLOGW(tag, ...) plog_write(PLOG_WARN, tag, __VA_ARGS__)
#define PLOGI(tag, ...) plog_write(PLOG_INFO, tag, __VA_ARGS__)
#define PLOGD(tag, ...) plog_write(PLOG_DEBUG, tag, __VA_ARGS__)

// 内部缓冲长度(含结尾 0)。给测试用,固件侧不必关心。
#define PLOG_LINE_MAX 160
