// components/power/src/power_batt.c
// CW2017 电量的后台轮询:30 s 一次的 esp_timer 周期回调 + 一份加锁的快照。
//
// 为什么是 esp_timer 而不是一个任务:CW2017 一次 I2C 读只有几毫秒,却要 30 s 才做一次,
// 为此常驻一个 3 KB 栈的任务不划算。回调跑在 esp_timer 的任务里,阻塞会拖到别的定时器,
// 但这里单次几十毫秒、30 s 一次,影响可以接受。
#include <stdbool.h>
#include <stdint.h>

#include "freertos/FreeRTOS.h"

#include "esp_err.h"
#include "esp_timer.h"

#include "bsp_battery.h"
#include "plog.h"
#include "power.h"

#define PB_TAG "power"
#define PB_PERIOD_US (30ULL * 1000ULL * 1000ULL)  /* 30 s */

// 快照:读侧(get)只拷 32 字节,写侧(read_now)整体覆盖,用自旋锁保证不会读到
// "soc 已更新、present 还是旧值"的中间态。
static portMUX_TYPE s_state_mux = portMUX_INITIALIZER_UNLOCKED;
static power_batt_t s_state = {
    .soc = POWER_SOC_UNKNOWN,
    .mv = -1,
    .updated_ms = 0,
    .present = false,
};

static esp_timer_handle_t s_timer = NULL;
static bool s_last_present = false;  // 只用来"状态翻转时打一条日志",避免长期刷屏

// ---------------------------------------------------------------------------
// 内部
// ---------------------------------------------------------------------------
static void pb_store(const power_batt_t *v)
{
    portENTER_CRITICAL(&s_state_mux);
    s_state = *v;
    portEXIT_CRITICAL(&s_state_mux);
}

// 30 s 周期回调:同步读一次并落库。
static void pb_timer_cb(void *arg)
{
    (void)arg;

    const power_batt_t v = power_batt_read_now();
    if (v.present != s_last_present) {
        if (v.present) {
            PLOGI(PB_TAG, "电量计恢复: %d%% (present)", v.soc);
        } else {
            PLOGW(PB_TAG, "电量计无应答,电量未知");
        }
        s_last_present = v.present;
    }
}

// ---------------------------------------------------------------------------
// 对外接口
// ---------------------------------------------------------------------------
power_batt_t power_batt_read_now(void)
{
    power_batt_t v;

    // 先继承上一份快照:读失败时要保留 updated_ms,它表示"最后一次成功读到的时刻"。
    portENTER_CRITICAL(&s_state_mux);
    v = s_state;
    portEXIT_CRITICAL(&s_state_mux);

    int soc = bsp_battery_soc();
    int mv = bsp_battery_mv();

    if (soc < 0) {
        v.soc = POWER_SOC_UNKNOWN;
        v.present = false;
    } else {
        if (soc > 100) {
            soc = 100;  // 脏值钳制,别让 UI 出现 103%
        }
        v.soc = soc;
        v.present = true;
        v.updated_ms = (uint64_t)(esp_timer_get_time() / 1000);  // µs -> ms
    }
    v.mv = (mv < 0) ? -1 : mv;

    pb_store(&v);
    return v;
}

esp_err_t power_batt_start(void)
{
    if (s_timer != NULL) {
        return ESP_OK;  // 幂等:已经在跑
    }

    // 芯片不在线也照样起轮询:profiles 写不进去、或者 I2C 上电顺序慢的时候,
    // 让它下次自己读通,比让整个启动流程失败更合适。错误通过 present=false 体现。
    esp_err_t err = bsp_battery_init();
    if (err != ESP_OK) {
        PLOGW(PB_TAG, "电量计初始化失败(%s),先起轮询等它恢复", esp_err_to_name(err));
    }

    const esp_timer_create_args_t args = {
        .callback = &pb_timer_cb,
        .arg = NULL,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "power_batt",
    };

    err = esp_timer_create(&args, &s_timer);
    if (err != ESP_OK) {
        PLOGE(PB_TAG, "esp_timer_create 失败: %s", esp_err_to_name(err));
        s_timer = NULL;
        return err;
    }

    err = esp_timer_start_periodic(s_timer, (uint64_t)PB_PERIOD_US);
    if (err != ESP_OK) {
        PLOGE(PB_TAG, "esp_timer_start_periodic 失败: %s", esp_err_to_name(err));
        (void)esp_timer_delete(s_timer);
        s_timer = NULL;
        return err;
    }

    // 首次立即读一次:开机页要在几百毫秒内显示电量,等不了 30 s。
    const power_batt_t v = power_batt_read_now();
    s_last_present = v.present;
    if (v.present) {
        PLOGI(PB_TAG, "电量 %d%%, %d mV", v.soc, v.mv);
    }

    PLOGI(PB_TAG, "电量轮询已启动(30 s)");
    return ESP_OK;
}

void power_batt_stop(void)
{
    if (s_timer == NULL) {
        return;  // 幂等
    }

    // 先摘句柄再停:并发调用 stop 时另一个调用者会直接返回,不会二次删同一个句柄。
    esp_timer_handle_t t = s_timer;
    s_timer = NULL;

    (void)esp_timer_stop(t);  // 没在跑会返回 ESP_ERR_INVALID_STATE,这里不关心
    esp_err_t err = esp_timer_delete(t);
    if (err != ESP_OK) {
        PLOGW(PB_TAG, "esp_timer_delete 失败: %s", esp_err_to_name(err));
    }
    // 注意:不碰 bsp_battery —— 它归 main 管,stop 只停自己起的定时器。
}

power_batt_t power_batt_get(void)
{
    power_batt_t v;
    portENTER_CRITICAL(&s_state_mux);
    v = s_state;
    portEXIT_CRITICAL(&s_state_mux);
    return v;
}
