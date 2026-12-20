// main/main.c
// 「手机当背屏」固件入口。
//
// 这一层只做四件事:日志落地、外设初始化(单项失败只记 [FAIL] 不整体退出)、
// 按键回调入队、主循环把事件交给 app_backscreen。画面与状态机都在 app_backscreen.c
// 与 app_screen.c 里,这里不直接碰面板。
//
// 没有任何 demo 菜单入口,也不依赖 LVGL。
#include <stdio.h>
#include <string.h>

#include "app_backscreen.h"
#include "bsp_battery.h"
#include "bsp_button.h"
#include "bsp_display.h"
#include "bsp_i2c.h"
#include "bsp_pins.h"
#include "esp_idf_version.h"
#include "esp_log.h"
#include "esp_sleep.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "key_guard.h"
#include "plog.h"
#include "sdkconfig.h"

static const char *TAG = "main";

#define APP_FW_VER "0.2.0"   // 与 app_backscreen.c 的 FW_VER 保持一致
#define KEY_QUEUE_DEPTH 8

// ---------------------------------------------------------------------------
// 日志:plog 默认没有 sink(plog_init 里 s_sink = 0),不接一条的话所有 PLOGx 都是黑洞。
// ---------------------------------------------------------------------------

static void plog_to_esp_log(plog_level_t level, const char *tag, const char *line, void *user) {
    (void)user;
    esp_log_level_t lv = ESP_LOG_INFO;
    switch (level) {
        case PLOG_ERROR: lv = ESP_LOG_ERROR; break;
        case PLOG_WARN: lv = ESP_LOG_WARN; break;
        case PLOG_INFO: lv = ESP_LOG_INFO; break;
        case PLOG_DEBUG: lv = ESP_LOG_DEBUG; break;
        default: break;
    }
    // 行是 plog 已经格式化好的完整字符串(plog 自己不追加换行),这里补上 "\n";
    // esp_log_write 负责按运行时级别过滤,并加上 "I (1234) tag: " 前缀。
    esp_log_write(lv, (tag != NULL) ? tag : "plog", "%s\n", line);
}

// ---------------------------------------------------------------------------
// 按键:回调跑在 esp_timer 任务里,只允许入队
// ---------------------------------------------------------------------------

typedef struct {
    bsp_btn_t btn;
    bsp_btn_ev_t ev;
} key_event_t;

static QueueHandle_t s_key_queue;
static key_guard_t s_key_guard;
static volatile bool s_input_ready;

static void on_key(bsp_btn_t btn, bsp_btn_ev_t ev, void *user) {
    (void)user;
    // 深睡按键唤醒后,按键组件可能只看到"已按下"而看不到 release,会在按住时长
    // 达到阈值时补发一个长按。守卫必须在就绪检查之前消费,release 才能及时撤防。
    if (key_guard_consume(&s_key_guard, ev == BSP_BTN_RELEASE, esp_timer_get_time())) return;
    if (!s_input_ready) return;
    if (s_key_queue == NULL) return;
    const key_event_t k = {.btn = btn, .ev = ev};
    // 队列满就直接丢:按键事件丢了不影响状态机正确性,但阻塞会拖垮按键扫描。
    (void)xQueueSend(s_key_queue, &k, 0);
}

// ---------------------------------------------------------------------------
// 启动原因:deep sleep 唤醒与冷启动要分开看,否则现场排查会把"30 s 自检醒来"
// 误判成"掉电重启"。
// ---------------------------------------------------------------------------

static const char *wake_reason_str(void) {
    const uint32_t causes = esp_sleep_get_wakeup_causes();
    if ((causes & (1u << ESP_SLEEP_WAKEUP_TIMER)) != 0u) return "定时器(30 s 自检)";
    if ((causes & (1u << ESP_SLEEP_WAKEUP_EXT1)) != 0u) return "按键(GPIO0)";
    if ((causes & ~(1u << ESP_SLEEP_WAKEUP_UNDEFINED)) != 0u) return "其它唤醒源";
    return "上电/复位";
}

void app_main(void) {
    // ---- 1. 日志先落地,后面每一步的成败都要看得见 ----
    plog_init();
    plog_set_sink(plog_to_esp_log, NULL);

    PLOGI(TAG, "======================================");
    PLOGI(TAG, " AI Passport 背屏固件 %s", APP_FW_VER);
    PLOGI(TAG, " 目标芯片: %s | ESP-IDF %s", CONFIG_IDF_TARGET, IDF_VER);
    PLOGI(TAG, " 唤醒原因: %s", wake_reason_str());
    PLOGI(TAG, "======================================");

    // ---- 2. 外设:按依赖顺序初始化,单项失败只记 [FAIL] 继续往下走 ----
    // 仓库原有 demo 的风格:让能工作的部分先工作起来,失败原因留在日志与屏幕上。
    esp_err_t err = bsp_i2c_init();
    if (err != ESP_OK) {
        PLOGW(TAG, "[FAIL] I2C 初始化: %s", esp_err_to_name(err));
    } else {
        err = bsp_i2c_scan();
        if (err != ESP_OK) PLOGW(TAG, "[FAIL] I2C 扫描: %s", esp_err_to_name(err));
    }

    // 显示必须在 app_backscreen_start() 之前:render_panel_init 依赖面板句柄。
    err = bsp_display_init();
    if (err != ESP_OK) {
        PLOGW(TAG, "[FAIL] 显示初始化: %s(后面 render_panel_init 会失败并显示错误页)",
              esp_err_to_name(err));
    }

    err = bsp_battery_init();
    if (err != ESP_OK) {
        PLOGW(TAG, "[FAIL] 电量计: %s(状态栏将显示 --%%)", esp_err_to_name(err));
    }

    // 按键队列必须在 bsp_button_init 之前建好:按键中断随时可能进来。
    s_key_queue = xQueueCreate(KEY_QUEUE_DEPTH, sizeof(key_event_t));
    if (s_key_queue == NULL) {
        PLOGE(TAG, "[FAIL] 按键队列创建失败,按键功能不可用");
    } else {
        // 任意 deep sleep 唤醒后先架起守卫,吞掉唤醒键的"按下"和随之而来的长按。
        if (esp_sleep_get_wakeup_cause() != ESP_SLEEP_WAKEUP_UNDEFINED) {
            key_guard_arm(&s_key_guard, esp_timer_get_time(), 1000 * 1000);
        }
        err = bsp_button_init(on_key, NULL);
        if (err != ESP_OK) {
            PLOGE(TAG, "[FAIL] 按键初始化: %s", esp_err_to_name(err));
        } else {
            const int mv = bsp_button_read_mv();
            key_guard_sync_released(&s_key_guard, mv >= BSP_BTN_MV_RELEASED_MIN);
            s_input_ready = true;
        }
    }

    // ---- 3. 应用主体 ----
    err = app_backscreen_start();
    if (err != ESP_OK) {
        // 不 abort:屏幕上的错误页要让用户看清楚,长按 OK 还能进设置并再次长按休眠。
        PLOGE(TAG, "[FAIL] 背屏主体启动: %s —— 屏上错误页保持显示,长按 OK 可进设置",
              esp_err_to_name(err));
    }

    PLOGI(TAG, "空闲堆 %u B", (unsigned)esp_get_free_heap_size());

    // ---- 4. 主循环:只做事件分发 ----
    for (;;) {
        if (s_key_queue == NULL) {
            vTaskDelay(pdMS_TO_TICKS(1000));  // 没有按键可用,别空转
            continue;
        }
        key_event_t k;
        if (xQueueReceive(s_key_queue, &k, portMAX_DELAY) != pdTRUE) continue;
        PLOGD(TAG, "按键事件 btn=%d ev=%d", (int)k.btn, (int)k.ev);
        // 即使 app_backscreen_start() 失败也照样分发:长按 OK 进设置，再长按休眠。
        app_backscreen_on_button(k.btn, k.ev);
    }
}
