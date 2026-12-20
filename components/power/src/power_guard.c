// components/power/src/power_guard.c
// 电量策略:四个纯函数,没有全局状态、不读硬件、不阻塞,可以在 PC 上直接单测。
// 所有阈值来自 power.h,这里只做"判断",不做任何动作,方便上层自由组合。
#include <stdbool.h>
#include <stdint.h>

#include "power.h"

// 统一收口:> 100 按 100 处理(驱动偶尔会吐出 101、255 之类的脏值,不该放大帧率),
// 负数一律当成"未知"。返回 -1 表示未知。
static int soc_clamp(int soc)
{
    if (soc < 0) {
        return POWER_SOC_UNKNOWN;
    }
    if (soc > 100) {
        return 100;
    }
    return soc;
}

uint32_t power_guard_fps_cap(int soc, uint32_t fps_max)
{
    const int s = soc_clamp(soc);

    if (s < 0) {
        return fps_max;  // 未知:别因为读不到电量就降体验
    }
    if (s >= POWER_SOC_LOW) {
        return fps_max;  // 20% 以上满速
    }
    if (s >= POWER_SOC_CRITICAL) {
        // 5..19%:砍一半,但至少给 1 fps,免得看起来"死机"
        const uint32_t half = (uint32_t)(((uint64_t)fps_max * 5u) / 10u);
        return (half < 1u) ? 1u : half;
    }
    return 0;  // < 5%:暂停推流,把最后的电留给提示与关机
}

bool power_guard_needs_charge(int soc)
{
    const int s = soc_clamp(soc);
    return (s >= 0) && (s <= POWER_SOC_LOW);
}

bool power_guard_should_blank(int soc, bool link_connected)
{
    // 参数保留是为了将来"有链路时别黑屏吓人"的可能,但按当前策略:
    // 电量低于临界值就一律关屏,链路在不在都一样 —— 这时推流已经停了,
    // 亮着的屏只会烧掉最后几个百分点。
    (void)link_connected;

    const int s = soc_clamp(soc);
    return (s >= 0) && (s < POWER_SOC_CRITICAL);
}

bool power_guard_should_report(int prev_soc, int soc)
{
    // 逐值变化就上报:上层拿这条推送去刷状态栏,-- 到 100 之间的每一步都值得看。
    // 未知(-1)与任何值都不相等,所以"读到了"和"读丢了"都会上报一次。
    return soc_clamp(prev_soc) != soc_clamp(soc);
}
