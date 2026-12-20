// components/power/include/power.h
// 电量相关的两件事:
//   1. power_guard_* 是纯策略(低电降帧、临界关机提示),可在 PC 上测;
//   2. power_batt_* 是 CW2017 的轮询任务,依赖 bsp_battery,只能在固件里跑。
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

// ---------------------------------------------------------------------------
// 纯策略
// ---------------------------------------------------------------------------

#define POWER_SOC_UNKNOWN (-1)
#define POWER_SOC_LOW 20      // 低于此值把帧率上限降到一半
#define POWER_SOC_CRITICAL 5  // 低于此值停止接收并提示充电

// 返回当前允许的帧率上限;fps_max 是设备能力上限(默认 10)。
uint32_t power_guard_fps_cap(int soc, uint32_t fps_max);

// 是否应该把状态栏与提示改成"请充电"。
bool power_guard_needs_charge(int soc);

// 是否应该关屏省电(极低电且没有链路时可以整屏熄灭)。
bool power_guard_should_blank(int soc, bool link_connected);

// soc 变化是否值得上报(逐值比较:钳制后只要不同就上报,-1 与任何值也不相等)。
bool power_guard_should_report(int prev_soc, int soc);

// ---------------------------------------------------------------------------
// 轮询
// ---------------------------------------------------------------------------

typedef struct {
    int soc;          // 0..100,或 POWER_SOC_UNKNOWN
    int mv;           // mV,或 -1
    uint64_t updated_ms;
    bool present;     // CW2017 是否应答
} power_batt_t;

// 启动 30 s 周期轮询;bsp_battery_init 在这里自己尝试一次,失败只降级为 present=false。
esp_err_t power_batt_start(void);
void power_batt_stop(void);
power_batt_t power_batt_get(void);
// 立刻同步读一次(阻塞几十毫秒),给开机屏用。
power_batt_t power_batt_read_now(void);
