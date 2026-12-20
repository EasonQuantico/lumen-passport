// main/app_backscreen.c
// 「手机当背屏」的状态机核心:链路生命周期、帧回调校验、1 s 定时刷新、按键分发、休眠。
//
// 线程模型(决定了下面每一个锁的位置):
//   - on_frame / on_ctrl / on_connect / on_disconnect 由 link 内部调用,任务不定
//     (httpd / WS 任务),而且 link 是"持锁回调",所以回调里绝不能阻塞。
//   - tick 跑在 esp_timer 任务里,每秒一次。
//   - app_backscreen_on_button() 由 main 的主循环(队列消费者)调用。
//   面板不是线程安全的:凡是"碰 panel"的地方都串行到 s_screen_lock 上。
//   锁序固定为 link 锁 → 屏锁(回调里先拿 link 锁再进屏锁),所以 tick/按键里
//   **绝不**在持有屏锁时调 link_xxx(),否则会和回调反向加锁。
#include "app_backscreen.h"

#include <stdarg.h>

#include "app_lut_store.h"
#include "app_shutter_sound.h"

#include <stdio.h>
#include <string.h>

#include "app_screen.h"
#include "cJSON.h"
#include "bsp_battery.h"
#include "bsp_button.h"
#include "bsp_display.h"
#include "bsp_pins.h"
#include "esp_efuse.h"
#include "esp_mac.h"
#include "esp_partition.h"
#include "esp_random.h"
#include "esp_sleep.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "link.h"
#include "link_proto.h"
#include "plog.h"
#include "power.h"
#include "render.h"
#include "render_panel.h"
#include "sdkconfig.h"

static const char *TAG = "backscreen";

#define FW_VER "0.2.0"                                   // 与 main.c 的横幅保持一致
#define FPS_MAX 6u                                       // 与 link.c 的 LINK_FPS_CEILING 一致;3:4 取景面每张 86 KB,实际节奏由页面按 230 ms 控
#define STREAM_IDLE_MS 2000u                             // 超过 2 s 没帧即认为手机停推
#define TICK_INTERVAL_US (1000 * 1000)                    // 1 s 周期
#define WAKE_TIMER_US (30ULL * 1000ULL * 1000ULL)         // 兜底唤醒:30 s 后自检一次
#define BACKLIGHT_STEPS 3
#define PASS_ALPHABET "abcdefghijkmnpqrstuvwxyz23456789"  // 去掉 0/o/1/l,避免屏幕上看错
#define PASS_ALPHABET_LEN 32u                             // 必须是 2 的幂:按位取模无偏
#define PASS_LEN 8                                        // WPA2 下限正好是 8

// 任务里用到的常量断言:密码表长度是 2 的幂,才能用 & (len-1) 取无偏随机下标。
_Static_assert(sizeof(PASS_ALPHABET) - 1 == PASS_ALPHABET_LEN, "密码表长度必须为 32");

// ---------------------------------------------------------------------------
// 静态状态(契约里点名的五项 + 状态机必需的少量补充)
// ---------------------------------------------------------------------------

static app_boot_info_t s_info;
static app_status_t s_status;
static bool s_streaming;
static uint32_t s_last_frame_ms;
static esp_timer_handle_t s_tick;
static bool s_web_session;        // 已通过 hello；与 Web 设置事件状态共用下方所有权利

// 补充状态。注释写明各自"为什么必须存在"。
static bool s_started;            // link_start 已成功:启动失败时仍可进设置页/休眠
static bool s_showing_info;       // 屏上当前是开机信息页(OK 键在两个视图间切换)
static bool s_sleeping;           // 已进入休眠收尾:tick 不再碰屏
static bool s_warned_bad_band;    // 越界条带只 WARN 一次(坏客户端会每秒几十条)
static bool s_ble_ready;          // BLE 是否按配置启用(link 没暴露运行态,见下方注释)
static uint32_t s_fps_cap_applied;// 上次下发的帧率上限,只在变化时打日志
static uint32_t s_tick_count;     // tick 计数:仅用于每 30 s 一条 DEBUG 记录
static uint32_t s_state_id;       // 心跳消息序号:手机端据此确认 1 Hz 心跳没丢
// 过片(胶片语言):边码右侧的 NNA 就是"这一卷拍到第几张"。24 张一卷，拍满后
// 从 01 重新走 —— 纯粹是使用上的仪式感,不参与任何协议语义。
#define ROLL_FRAMES 24u
static uint16_t s_frame_no;       // 本卷已拍张数
static uint32_t s_idle_ticks;     // 无客户端持续秒数:≥60 s 降背光、降到 1 fps
static uint8_t s_backlight_pct;   // 用户档位,默认 100
static uint8_t s_backlight_applied;  // 真正写进硬件的值:避免每秒重复写 LEDC
static uint8_t s_backlight_step;  // DOWN 键循环 25/50/100 的下标
static SemaphoreHandle_t s_screen_lock;  // 面板互斥(见文件头的线程模型)
static SemaphoreHandle_t s_settings_notify_lock;
// 手机同步过来的滤镜状态。由 link 回调写、按键/界面读,都受 s_screen_lock 保护。
static app_filter_state_t s_filter;
// 拍照后的"保存/删除"浮层:OK 第二次按下打开,UP/DOWN 选,OK 确认。
static bool s_confirm_open;
static uint8_t s_confirm_choice;  // bit0: 0=保存 1=删除
static uint16_t s_confirm_photo_id;
static uint32_t s_toast_until_ms; // 一次性提示卡的到期时刻(0=没有提示)
// 硬件设置页。进入后丢弃手机条带，不让取景画面盖住信息；短按 OK 返回。
static bool s_settings_open;
static app_settings_page_t s_settings_page; // 根页/滤镜/辅助线/系统信息
static int s_settings_lut_first;  // LUT 目录当前第一行的记录序号
static int s_settings_lut_selected; // 选中行的绝对记录序号
static bool s_settings_delete_confirm;
static uint8_t s_settings_delete_choice; // 0=取消 1=删除
static char s_settings_notice[64];       // 删除失败等短提示
static esp_timer_handle_t s_settings_anim; // 8 fps，仅设置页内溢出名字运行
static uint32_t s_marquee_start_ms;
static int s_marquee_last_offset;
static int s_marquee_name_px;
static int s_marquee_avail_px;
static lut_meta_t s_marquee_meta;
static bool s_settings_web_open; // 当前 Web 会话是否已收到 settings:true
static bool s_settings_web_want; // 最近一次实际页面切换的目标状态（锁内更新）
// 构图辅助线是硬件保存的运行偏好；仅在认证会话上广播 prefs。显示固定为物理竖屏。
static uint8_t s_guides;
static bool s_prefs_pending;
// 启动失败时保留错误页文案，进设置再返回时不能误换成“等待连接”而丢掉故障信息。
static bool s_error_page;
static char s_error_title[48];
static char s_error_detail[80];
static char s_error_hint[64];

// 屏上要显示的字符串:app_boot_info_t 存的是指针,所以实体必须活到运行期结束。
static char s_ssid[32];
static char s_pass[16];
static char s_token[20];
static char s_devid[16];

// ---------------------------------------------------------------------------
// 小工具
// ---------------------------------------------------------------------------

static uint32_t now_ms(void) {
    return (uint32_t)(esp_timer_get_time() / 1000);
}

static void screen_lock(void) {
    if (s_screen_lock != NULL) (void)xSemaphoreTake(s_screen_lock, portMAX_DELAY);
}

static void screen_unlock(void) {
    if (s_screen_lock != NULL) (void)xSemaphoreGive(s_screen_lock);
}

// 帧间隔统计交给 link(它按整秒窗口折算),这里只是取"上一次"的值。
static void status_refresh_locked(void) {
    app_screen_draw_status(&s_status);
}

static void show_error_page_locked(const char *title, const char *detail, const char *hint) {
    snprintf(s_error_title, sizeof(s_error_title), "%s", (title != NULL) ? title : "出错了");
    snprintf(s_error_detail, sizeof(s_error_detail), "%s", (detail != NULL) ? detail : "-");
    snprintf(s_error_hint, sizeof(s_error_hint), "%s", (hint != NULL) ? hint : "-");
    s_error_page = true;
    app_screen_show_error(s_error_title, s_error_detail, s_error_hint);
}

// ---------------------------------------------------------------------------
// link 回调(全部跑在 link 的持锁上下文,只能做短事)
// ---------------------------------------------------------------------------

static void on_frame(const link_frame_t *frame, void *user) {
    (void)user;
    if (frame == NULL || frame->payload == NULL) return;

    const link_frame_hdr_t *h = &frame->hdr;
    const uint32_t y0 = h->y0;
    const uint32_t rows = h->rows;

    // 三重校验全部是"防止越界写面板":
    //   w 必须是 3:4 取景面宽 / y0 起于取景面(顶 20 行归设备,手机写了也丢) /
    //   末行不出取景面 / 另外核对 payload_len,别让解码层给出的长度比 rows 需要的小。
    const bool bad = (h->w != RENDER_VIEW_W) || (rows == 0u) ||
                     (y0 < (uint32_t)RENDER_VIEW_Y) ||
                     (y0 + rows > (uint32_t)RENDER_VIEW_BOTTOM) ||
                     ((uint32_t)h->payload_len < (uint32_t)RENDER_VIEW_W * rows * 2u);    if (bad) {
        if (!s_warned_bad_band) {
            s_warned_bad_band = true;
            PLOGW(TAG, "丢弃越界条带: w=%u y0=%u rows=%u len=%u", (unsigned)h->w,
                  (unsigned)y0, (unsigned)rows, (unsigned)h->payload_len);
        }
        return;
    }

    // 会话活着就把状态记下来(即使这一帧不画,见下面的 s_showing_info 分支)。
    s_streaming = true;
    s_last_frame_ms = now_ms();
    s_status.seq_last = h->seq;

    if (s_showing_info) {
        // 用户在翻开机信息页(要读令牌/密码)。此时若照常推条带,一帧就会把那页吃掉,
        // 所以丢弃画面但保留"一直在推流"的状态。返回投屏区时会整屏清黑,靠手机的
        // 下一轮全屏条带重新铺满 —— 这是"看得清信息"和"少画一帧"之间的取舍。
        PLOGD(TAG, "信息页期间丢弃条带 y0=%u rows=%u", (unsigned)y0, (unsigned)rows);
        return;
    }

    // 拍照确认浮层、保存提示卡、硬件设置页都盖在取景面上；此时丢新帧，否则下一帧
    // 就会把用户正在看/选的界面冲掉。状态统计仍然更新，退出后下一轮条带自然铺回。
    if (s_confirm_open || s_settings_open || s_toast_until_ms != 0u || s_sleeping) return;

    screen_lock();
    esp_err_t err = ESP_OK;
    const uint8_t guides = s_guides;
    if (guides == 0u) {
        err = render_panel_push_view(frame->payload, (int)y0, (int)rows);
    } else {
        // 只把当前条带解到 RAM 混色，不修改链路入帧；再按硬件现有 20 行路径推屏。
        // 顶部 20 行设备状态栏不属于取景面，构图线坐标始终相对 180x240 画面。
        const uint8_t *src = frame->payload;
        uint16_t *guide_px = render_panel_scratch();
        if (guide_px == NULL) err = ESP_ERR_INVALID_STATE;
        for (uint32_t dy = 0; guide_px != NULL && dy < rows && err == ESP_OK; dy += 20u) {
            const uint32_t n = (rows - dy < 20u) ? rows - dy : 20u;
            for (uint32_t i = 0; i < n * (uint32_t)RENDER_VIEW_W; i++) {
                guide_px[i] = (uint16_t)((uint16_t)src[2u * i] |
                                         ((uint16_t)src[2u * i + 1u] << 8));
            }
            for (uint32_t r = 0; r < n; r++) {
                const int fy = (int)(y0 + dy + r - (uint32_t)RENDER_VIEW_Y);
                for (int x = 0; x < RENDER_VIEW_W; x++) {
                    const uint8_t a = app_guides_pixel_alpha(guides, x, fy);
                    if (a != 0u) {
                        const unsigned i = (unsigned)(r * (uint32_t)RENDER_VIEW_W + (uint32_t)x);
                        guide_px[i] = app_guides_blend_rgb565(guide_px[i],
                                                               app_guides_pixel_color(guides, x, fy), a);
                    }
                }
            }
            // 不是整 20 行倍数的客户端仍可工作：push_scratch_rect 支持任意行数。
            err = render_panel_push_scratch_rect(0, (int)(y0 + dy), RENDER_VIEW_W, (int)n);
            src += n * (uint32_t)RENDER_VIEW_W * 2u;
        }
    }
    screen_unlock();
    if (err != ESP_OK) PLOGW(TAG, "条带写入失败: %s", esp_err_to_name(err));
}

static void draw_filter_bar_locked(void) {
    // 设置页/保存提示卡是整屏或浮层状态；回调晚到也不能把普通 chrome 画上去。
    if (s_settings_open || s_toast_until_ms != 0u) return;
    // 手机改滤镜/进出取景/拖强度时,串口能看到设备拿到的状态,便于现场核对
    // "屏上是不是真的显示了这个名字",不用靠拍照。这些都是低频操作,音量可控。
    PLOGI(TAG, "info name=\"%s\" %u/%u live=%d idle=%d photo=%d orig=%d str=%u",
          s_filter.name, (unsigned)(s_filter.index + 1u), (unsigned)s_filter.count,
          (int)s_filter.live, (int)s_filter.idle, (int)s_filter.has_photo, (int)s_filter.original,
          (unsigned)s_filter.strength);
    // 信息列与底部边码必须同一帧一起画:分两次重绘会在屏上留半秒的旧值。
    app_screen_draw_chrome(&s_filter);
    if (s_confirm_open) app_screen_draw_confirm(s_confirm_choice, &s_filter);
}

// 浮层退出后恢复主界面：未连接回到开机/等待页；连接但未出画面回到待机页；
// 有取景或静帧则先清掉整屏旧设置，再画状态栏与 chrome，等手机下一轮条带铺满。
static void redraw_after_overlay_locked(void) {
    if (s_error_page) {
        app_screen_show_error(s_error_title, s_error_detail, s_error_hint);
        return;
    }
    if (!s_status.connected) {
        // 未连接时 boot 与 waiting 是同一张入网页；无论从设置页还是信息页回来，
        // 都必须把 AP/密码/网址重新摆到用户眼前，不能只留一块黑屏。
        app_screen_show_waiting(&s_info);
        return;
    }
    if (!s_filter.active || s_filter.idle) {
        app_screen_show_standby(&s_info, true);
        status_refresh_locked();
        return;
    }
    app_screen_clear(RENDER_BLACK);
    status_refresh_locked();
    app_screen_draw_chrome(&s_filter);
}

static void settings_anim_cb(void *arg);
static bool lut_send(const char *fmt, ...);

// 只告诉已连接的对端；发送成功才记为已告知，断线时清除，重连后 on_connect
// 会为仍打开的设置页重发 true。所有调用都在屏锁之外（link 自己加锁）。
// 调用者持有 s_settings_notify_lock。只让 link 发送，不碰屏或 store。
static void settings_send_locked(bool open) {
    if (!s_web_session) {
        s_settings_web_open = false;
        return;
    }
    if (open == s_settings_web_open) return;
    char msg[64];
    const int n = snprintf(msg, sizeof(msg), "{\"t\":\"lut\",\"a\":\"settings\",\"open\":%s}",
                           open ? "true" : "false");
    if (n > 0 && n < (int)sizeof(msg)) {
        if (lut_send("%s", msg)) s_settings_web_open = open;
    }
}

static void settings_notify_web(bool open) {
    if (s_settings_notify_lock == NULL) return;
    (void)xSemaphoreTake(s_settings_notify_lock, portMAX_DELAY);
    s_settings_web_want = open;
    settings_send_locked(open);
    (void)xSemaphoreGive(s_settings_notify_lock);
}

static void settings_notify_retry(void) {
    if (s_settings_notify_lock == NULL) return;
    (void)xSemaphoreTake(s_settings_notify_lock, portMAX_DELAY);
    settings_send_locked(s_settings_web_want);
    (void)xSemaphoreGive(s_settings_notify_lock);
}

// 构图辅助线偏好：独立于滤镜运行态保存在 NVS。
// 命名空间 passport_ui，只读写 guides；旧版方向键原样保留，不读取也不写回。
#define PREFS_NVS_NS "passport_ui"
#define PREFS_KEY_GUIDES "guides"

static void settings_load_prefs(void) {
    nvs_handle_t h;
    uint8_t g = 0u;
    if (nvs_open(PREFS_NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        uint8_t value = 0u;
        if (nvs_get_u8(h, PREFS_KEY_GUIDES, &value) == ESP_OK && app_guides_mask_valid(value))
            g = value;
        nvs_close(h);
    }
    s_guides = g;
}

static bool settings_save_prefs(uint8_t guides) {
    nvs_handle_t h;
    if (nvs_open(PREFS_NVS_NS, NVS_READWRITE, &h) != ESP_OK) return false;
    esp_err_t err = nvs_set_u8(h, PREFS_KEY_GUIDES, guides);
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    return err == ESP_OK;
}

// 发送成功才清除 pending；断线期间不发送也不排队旧值，重连时必发当前快照。
// or 固定为 0：显示始终竖屏，仅保留该字段兼容旧网页的能力探测。
static void prefs_send_locked(void) {
    if (!s_web_session) {
        s_prefs_pending = false;
        return;
    }
    if (!s_prefs_pending) return;
    if (lut_send("{\"t\":\"lut\",\"a\":\"prefs\",\"g\":%u,\"or\":0}",
                 (unsigned)s_guides)) {
        s_prefs_pending = false;
    }
}

// force=false 仅用于会话已认证；true 也用于 guides 命令的“同值也必须回复”。
static void prefs_notify_web(void) {
    if (s_settings_notify_lock == NULL) return;
    (void)xSemaphoreTake(s_settings_notify_lock, portMAX_DELAY);
    s_prefs_pending = true;
    prefs_send_locked();
    (void)xSemaphoreGive(s_settings_notify_lock);
}

static void prefs_notify_retry(void) {
    if (s_settings_notify_lock == NULL) return;
    (void)xSemaphoreTake(s_settings_notify_lock, portMAX_DELAY);
    prefs_send_locked();
    (void)xSemaphoreGive(s_settings_notify_lock);
}

static void settings_marquee_sync_locked(void) {
    const bool want = s_settings_anim != NULL && s_settings_open &&
                      s_settings_page == APP_SETTINGS_PAGE_FILTERS &&
                      !s_settings_delete_confirm && s_marquee_name_px > s_marquee_avail_px;
    const bool active = s_settings_anim != NULL && esp_timer_is_active(s_settings_anim);
    if (want && !active) {
        const esp_err_t err = esp_timer_start_periodic(s_settings_anim, 1000000u / APP_SETTINGS_MARQUEE_FPS);
        if (err != ESP_OK) PLOGD(TAG, "settings animation timer start failed: %s", esp_err_to_name(err));
    }
}

static void settings_marquee_stop(void) {
    if (s_settings_anim != NULL && esp_timer_is_active(s_settings_anim))
        (void)esp_timer_stop(s_settings_anim);
}

static void settings_draw_locked(void) {
    const int count = app_lut_store_count() > 0 ? app_lut_store_count() : 0;
    const int page = app_settings_page_rows((int)s_settings_page, count) > 0
                         ? (int)s_settings_page : (int)APP_SETTINGS_PAGE_ROOT;
    if (page != (int)s_settings_page) s_settings_page = (app_settings_page_t)page;
    const int total = app_settings_page_rows(page, count);
    if (s_settings_lut_selected < 0) s_settings_lut_selected = 0;
    if (s_settings_lut_selected >= total) s_settings_lut_selected = total - 1;
    if (page != (int)APP_SETTINGS_PAGE_FILTERS) {
        s_settings_lut_first = 0;
        s_settings_delete_confirm = false;
        s_settings_delete_choice = 0;
    } else {
        s_settings_lut_first = app_settings_scroll_first(s_settings_lut_selected,
                                                        s_settings_lut_first, total);
    }
    lut_meta_t metas[APP_SETTINGS_LUT_ROWS];
    memset(metas, 0, sizeof(metas));
    int shown = 0;
    if (page == (int)APP_SETTINGS_PAGE_FILTERS) {
        for (int r = s_settings_lut_first; r < total; r++) {
            const int slot = r - s_settings_lut_first;
            if (slot >= APP_SETTINGS_LUT_ROWS) break;
            if (r < APP_SETTINGS_BUILTIN_ROWS) {
                const app_settings_builtin_t *b = app_settings_builtin_at(r);
                snprintf(metas[slot].name, sizeof(metas[slot].name), "%s", b->name);
                metas[slot].grid = b->grid;
            }
        }
        shown = total < APP_SETTINGS_LUT_ROWS ? total : APP_SETTINGS_LUT_ROWS;
        const int stored_row = s_settings_lut_first > APP_SETTINGS_STORED_BASE
                                   ? s_settings_lut_first : APP_SETTINGS_STORED_BASE;
        const int stored_slot = stored_row - s_settings_lut_first;
        if (stored_slot < shown && count > 0) {
            const int n = app_lut_store_list_range(&metas[stored_slot], shown - stored_slot,
                                                   stored_row - APP_SETTINGS_STORED_BASE);
            if (n <= 0) {
                for (int i = stored_slot; i < shown; i++) memset(&metas[i], 0, sizeof(metas[i]));
                shown = stored_slot;
            }
        } else if (stored_slot < shown) {
            shown = stored_slot;
        }
    }
    s_marquee_start_ms = now_ms();
    s_marquee_last_offset = 0;
    s_marquee_name_px = 0;
    s_marquee_avail_px = 0;
    memset(&s_marquee_meta, 0, sizeof(s_marquee_meta));
    const int selected_row = s_settings_lut_selected - s_settings_lut_first;
    if (page == (int)APP_SETTINGS_PAGE_FILTERS &&
        app_settings_row_is_stored(s_settings_lut_selected, count) &&
        selected_row >= 0 && selected_row < shown && metas[selected_row].name[0] != '\0') {
        s_marquee_meta = metas[selected_row];
        s_marquee_name_px = app_screen_settings_lut_name_width(s_marquee_meta.name);
        s_marquee_avail_px = app_screen_settings_lut_name_avail(s_settings_lut_selected,
                                                                s_marquee_meta.grid);
    }
    if (!((page == (int)APP_SETTINGS_PAGE_FILTERS) &&
          app_settings_row_is_stored(s_settings_lut_selected, count) &&
          selected_row >= 0 && selected_row < shown && s_marquee_meta.name[0] != '\0')) {
        s_settings_delete_confirm = false;
        s_settings_delete_choice = 0;
    }

    app_settings_view_t view;
    memset(&view, 0, sizeof(view));
    view.boot = &s_info;
    view.status = &s_status;
    view.soc = "ESP32-C3";
    view.flash_size = CONFIG_ESPTOOLPY_FLASHSIZE;
    view.heap_kb = (uint32_t)(esp_get_free_heap_size() / 1024u);
    view.page = (uint8_t)page;
    view.guides = s_guides;
    view.lut_count = total;
    view.lut_stored_count = count;
    view.lut_capacity = app_lut_store_capacity();
    view.lut_first = s_settings_lut_first;
    view.luts = metas;
    view.lut_shown = shown;
    view.lut_selected = s_settings_lut_selected;
    view.lut_marquee_px = 0;
    view.lut_delete_confirm = s_settings_delete_confirm;
    view.lut_delete_choice = s_settings_delete_choice;
    view.shutter_sound_on = app_shutter_sound_enabled();
    view.lut_notice = s_settings_notice[0] != '\0' ? s_settings_notice : NULL;
    app_screen_show_settings(&view);
    settings_marquee_sync_locked();
}

static void settings_open_locked(void) {
    s_settings_open = true;
    s_settings_page = APP_SETTINGS_PAGE_ROOT;
    s_settings_lut_first = 0;
    s_settings_lut_selected = 0;
    s_settings_delete_confirm = false;
    s_settings_delete_choice = 0;
    s_settings_notice[0] = '\0';
    s_confirm_open = false;
    s_toast_until_ms = 0u;
    settings_draw_locked();
    PLOGI(TAG, "进入硬件设置");
}

static void settings_move_locked(int dir) {
    if (s_settings_delete_confirm) return;
    const int total = app_settings_page_rows((int)s_settings_page, app_lut_store_count());
    if (s_settings_lut_selected < 0) s_settings_lut_selected = 0;
    const int next = app_settings_move_index(s_settings_lut_selected, dir, total);
    if (next == s_settings_lut_selected) return;
    s_settings_lut_selected = next;
    s_settings_notice[0] = '\0';
    settings_draw_locked();
}

static void settings_confirm_open_locked(void) {
    const int count = app_lut_store_count();
    if (s_settings_page != APP_SETTINGS_PAGE_FILTERS || s_settings_delete_confirm ||
        !app_settings_row_is_stored(s_settings_lut_selected, count) ||
        s_marquee_meta.name[0] == '\0') return;
    s_settings_delete_confirm = true;
    s_settings_delete_choice = 0;
    s_settings_notice[0] = '\0';
    settings_draw_locked();
}

static void settings_refresh_locked(void) {
    s_settings_delete_confirm = false;
    s_settings_delete_choice = 0;
    s_settings_notice[0] = '\0';
    settings_draw_locked();
}

static void settings_store_changed(void) {
    screen_lock();
    if (!s_sleeping && s_started && s_settings_open) settings_refresh_locked();
    screen_unlock();
}

static void settings_anim_cb(void *arg) {
    (void)arg;
    if (s_sleeping) return;
    screen_lock();
    if (s_sleeping || !s_settings_open || s_settings_page != APP_SETTINGS_PAGE_FILTERS ||
        s_settings_delete_confirm || s_marquee_name_px <= s_marquee_avail_px) {
        screen_unlock();
        return;
    }
    const int off = (int)app_settings_marquee_offset(s_marquee_name_px, s_marquee_avail_px,
                                                     now_ms() - s_marquee_start_ms);
    if (off != s_marquee_last_offset) {
        s_marquee_last_offset = off;
        lut_meta_t metas[APP_SETTINGS_LUT_ROWS];
        memset(metas, 0, sizeof(metas));
        const int row = s_settings_lut_selected - s_settings_lut_first;
        if (row < 0 || row >= APP_SETTINGS_LUT_ROWS) {
            screen_unlock();
            return;
        }
        metas[row] = s_marquee_meta;
        app_settings_view_t view;
        memset(&view, 0, sizeof(view));
        view.page = APP_SETTINGS_PAGE_FILTERS;
        view.lut_count = app_settings_row_count(app_lut_store_count());
        view.lut_stored_count = app_lut_store_count();
        view.lut_capacity = app_lut_store_capacity();
        view.lut_first = s_settings_lut_first;
        view.lut_selected = s_settings_lut_selected;
        view.luts = metas;
        view.lut_shown = APP_SETTINGS_LUT_ROWS;
        view.lut_marquee_px = off;
        view.shutter_sound_on = app_shutter_sound_enabled();
        app_screen_redraw_settings_lut(&view);
    }
    screen_unlock();
}

static void settings_close_locked(void) {
    s_settings_open = false;
    s_settings_delete_confirm = false;
    s_settings_notice[0] = '\0';
    redraw_after_overlay_locked();
}

static void lut_send_del(const char *name, int count);

static void settings_delete_selected(void) {
    char name[LUT_NAME_MAX + 1];
    screen_lock();
    if (!s_settings_open || !s_settings_delete_confirm || s_settings_delete_choice != 1u ||
        s_settings_page != APP_SETTINGS_PAGE_FILTERS ||
        !app_settings_row_is_stored(s_settings_lut_selected, app_lut_store_count()) ||
        s_marquee_meta.name[0] == '\0') {
        screen_unlock();
        return;
    }
    snprintf(name, sizeof(name), "%s", s_marquee_meta.name);
    screen_unlock();

    const esp_err_t err = app_lut_store_remove(name);
    if (err == ESP_OK) {
        const int count = app_lut_store_count();
        screen_lock();
        if (s_settings_open) {
            s_settings_delete_confirm = false;
            s_settings_delete_choice = 0;
            s_settings_notice[0] = '\0';
            settings_draw_locked();
        }
        screen_unlock();
        PLOGI(TAG, "settings delete LUT \"%s\", count %d", name, count);
        lut_send_del(name, count);
    } else {
        PLOGW(TAG, "设置页删除 LUT \"%s\" 失败: %s", name, esp_err_to_name(err));
        screen_lock();
        if (s_settings_open) {
            snprintf(s_settings_notice, sizeof(s_settings_notice), "删除失败，请重试");
            settings_draw_locked();
        }
        screen_unlock();
    }
}
// 手机送来的滤镜名可能任意长、任意字符。截到 name 缓冲并按 UTF-8 边界回退一次,
// 避免把多字节字符切一半;能不能真的画出来由渲染层判断(不能画就退回序号)。
static void copy_filter_name(char *dst, size_t cap, const char *src) {
    if (dst == NULL || cap == 0u) return;
    dst[0] = '\0';
    if (src == NULL) return;

    size_t n = strlen(src);
    if (n > cap - 1u) {
        n = cap - 1u;
        while (n > 0u && (((unsigned char)src[n]) & 0xC0u) == 0x80u) {
            n--;
        }
    }
    memcpy(dst, src, n);
    dst[n] = '\0';
}

// 手机只发极小的状态消息;解析失败就当没收到,不能让一条坏 JSON 影响投屏。
// ---- 滤镜仓(LUT 本地保存)的传输层 -------------------------------------------
// 17³ 网格是 14,739 B，base64 后 19,652 字符，必须按 768 字符一片传输。设备不把整张
// LUT 攒在 RAM（无 PSRAM，TLS 会话后堆只剩十几 KB），而是逐片解码后直接写 flash 的
// 连续槽位，最后写头部提交；下载也按片从 flash 读，内存占用与网格大小无关。
static const char kB64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

static int b64_encode(const uint8_t *src, int n, char *dst, int cap) {
    const int out = ((n + 2) / 3) * 4;
    if (cap < out + 1) return -1;
    int o = 0;
    for (int i = 0; i < n; i += 3) {
        const int rem = n - i;
        const uint32_t v = ((uint32_t)src[i] << 16) |
                           ((rem > 1) ? ((uint32_t)src[i + 1] << 8) : 0u) |
                           ((rem > 2) ? (uint32_t)src[i + 2] : 0u);
        dst[o++] = kB64[(v >> 18) & 0x3Fu];
        dst[o++] = kB64[(v >> 12) & 0x3Fu];
        dst[o++] = (rem > 1) ? kB64[(v >> 6) & 0x3Fu] : '=';
        dst[o++] = (rem > 2) ? kB64[v & 0x3Fu] : '=';
    }
    dst[o] = '\0';
    return o;
}

static int b64_decode(const char *src, uint8_t *dst, int cap) {
    uint32_t acc = 0;
    int bits = 0;
    int o = 0;
    for (const char *p = src; *p != '\0'; p++) {
        const char c = *p;
        int v = -1;
        if (c >= 'A' && c <= 'Z') {
            v = c - 'A';
        } else if (c >= 'a' && c <= 'z') {
            v = c - 'a' + 26;
        } else if (c >= '0' && c <= '9') {
            v = c - '0' + 52;
        } else if (c == '+') {
            v = 62;
        } else if (c == '/') {
            v = 63;
        } else if (c == '=') {
            break;
        } else {
            continue;  // 空白/换行忽略
        }
        acc = (acc << 6) | (uint32_t)v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            if (o >= cap) return -1;
            dst[o++] = (uint8_t)((acc >> bits) & 0xFFu);
        }
    }
    return o;
}

// 设备→手机的滤镜回包。文本控制帧上限 1 KB，固定缓冲 1024 B；最长的一条是 768 字符
// base64 的 get 分片（约 900 B），装不下就丢弃并记日志，绝不发半截 JSON。
static bool lut_send(const char *fmt, ...) {
    char buf[1024]; // 局部缓冲：设置页回调与 link 任务可能并发发送，不能共用 static
    va_list ap;
    va_start(ap, fmt);
    const int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n <= 0 || n >= (int)sizeof(buf)) {
        PLOGW(TAG, "滤镜回包超长或格式化失败(%d B)", n);
        return false;
    }
    const esp_err_t err = link_send_text(buf, (size_t)n);
    if (err != ESP_OK) {
        PLOGW(TAG, "滤镜回包发送失败(%d B): %s", n, esp_err_to_name(err));
        return false;
    }
    return true;
}

static const char *s_lut_err_op = "lut";

static void lut_send_err(const char *msg) {
    // 带上失败的操作名，手机才能只清掉对应状态，不会把正在进行的上传/下载一起取消。
    lut_send("{\"t\":\"lut\",\"a\":\"err\",\"op\":\"%s\",\"msg\":\"%s\"}", s_lut_err_op, msg);
}

// 删除真正落盘后广播目录项变化，设备设置页与其它 Web 会话据此刷新。
static void lut_send_del(const char *name, int count) {
    (void)lut_send("{\"t\":\"lut\",\"a\":\"del\",\"nm\":\"%s\",\"count\":%d}", name, count);
}

// 17³ 的 base64 有 19,652 字符，而文本控制帧上限 1 KB，所以按 768 字符一片传：
// 发送方标 i(第几片)/n(共几片)，接收方按 576 B 一片直接写进目标槽位。
#define LUT_CHUNK_B64 768
#define LUT_CHUNK_RAW (LUT_CHUNK_B64 / 4 * 3)  // 576 B
#define LUT_LIST_PAGE_MAX 12
static uint8_t s_lut_raw[LUT_CHUNK_RAW];   // 上传解码 / 下载编码共用的小块缓冲
static char s_lut_b64[LUT_CHUNK_B64 + 8];
static lut_write_t s_put;
static int s_put_next;
static int s_put_total;

// 名字会原样出现在 JSON 回包和 | 分隔的清单里；禁止控制字符、引号、反斜杠和 |，
// 避免出现无法解析的回包或清单串位。中文 UTF-8 正常放行。
static bool lut_name_valid(const char *s) {
    if (s == NULL) return false;
    const size_t n = strlen(s);
    if (n == 0u || n > LUT_NAME_MAX) return false;
    for (const unsigned char *p = (const unsigned char *)s; *p != '\0'; p++) {
        if (*p < 0x20u || *p == 0x7Fu || *p == '"' || *p == '\\' || *p == '|') return false;
    }
    return true;
}

static void lut_put_reset(void) {
    app_lut_store_abort(&s_put);
    s_put_next = 0;
    s_put_total = 0;
}

static void settings_store_changed(void);

static void lut_store_ctrl(cJSON *root, const char *action) {
    s_lut_err_op = action;
    const cJSON *name = cJSON_GetObjectItemCaseSensitive(root, "nm");

    if (strcmp(action, "put") == 0) {
        const cJSON *grid = cJSON_GetObjectItemCaseSensitive(root, "grid");
        const cJSON *data = cJSON_GetObjectItemCaseSensitive(root, "d");
        if (!cJSON_IsString(name) || !cJSON_IsNumber(grid) || !cJSON_IsString(data)) {
            lut_send_err("bad request");
            return;
        }
        if (!lut_name_valid(name->valuestring)) {
            lut_send_err("bad name");
            return;
        }
        const int g = grid->valueint;
        if (g < 2 || g > LUT_GRID_MAX) {
            lut_send_err("grid out of range");
            return;
        }
        const int want = g * g * g * 3;
        const cJSON *ci = cJSON_GetObjectItemCaseSensitive(root, "i");
        const cJSON *cn = cJSON_GetObjectItemCaseSensitive(root, "n");
        const int idx = cJSON_IsNumber(ci) ? ci->valueint : 0;
        const int total = cJSON_IsNumber(cn) ? cn->valueint : 1;
        const int chunks = (int)((((want + 2) / 3) * 4 + LUT_CHUNK_B64 - 1) / LUT_CHUNK_B64);
        if (idx < 0 || total != chunks || idx >= total) {
            lut_send_err("bad chunk");
            return;
        }
        if (idx == 0) {
            lut_put_reset();
            const esp_err_t berr = app_lut_store_begin(&s_put, name->valuestring, (uint16_t)g);
            if (berr != ESP_OK) {
                lut_send_err(esp_err_to_name(berr));
                return;
            }
            s_put_next = 0;
            s_put_total = total;
        } else if (!s_put.active || idx != s_put_next || s_put_total != total ||
                   s_put.grid != (uint16_t)g || s_put.data_len != (uint16_t)want ||
                   strcmp(s_put.name, name->valuestring) != 0) {
            lut_put_reset();
            lut_send_err("chunk without start");
            return;
        }
        const size_t off = (size_t)idx * LUT_CHUNK_RAW;
        if (off >= (size_t)want) {
            lut_put_reset();
            lut_send_err("chunk offset");
            return;
        }
        const size_t remaining = (size_t)want - off;
        const size_t expect = (remaining > LUT_CHUNK_RAW) ? LUT_CHUNK_RAW : remaining;
        const int got = b64_decode(data->valuestring, s_lut_raw, (int)sizeof(s_lut_raw));
        if (got <= 0 || (size_t)got != expect) {
            lut_put_reset();
            lut_send_err("bad chunk data");
            return;
        }
        const esp_err_t werr = app_lut_store_write(&s_put, s_lut_raw, (size_t)got);
        if (werr != ESP_OK) {
            lut_put_reset();
            lut_send_err(esp_err_to_name(werr));
            return;
        }
        s_put_next++;
        if (idx + 1 < total) return;  // 还没收完，静默

        char nm[LUT_NAME_MAX + 1];
        snprintf(nm, sizeof(nm), "%s", s_put.name);
        const esp_err_t ferr = app_lut_store_finish(&s_put);
        s_put_next = 0;
        s_put_total = 0;
        if (ferr == ESP_OK) {
            lut_send("{\"t\":\"lut\",\"a\":\"ok\",\"nm\":\"%s\",\"count\":%d}", nm,
                     app_lut_store_count());
            settings_store_changed();
        } else {
            app_lut_store_abort(&s_put);
            lut_send_err(esp_err_to_name(ferr));
        }
        return;
    }

    if (strcmp(action, "list") == 0) {
        const cJSON *offj = cJSON_GetObjectItemCaseSensitive(root, "i");
        const cJSON *limj = cJSON_GetObjectItemCaseSensitive(root, "n");
        int off = cJSON_IsNumber(offj) ? offj->valueint : 0;
        int lim = cJSON_IsNumber(limj) ? limj->valueint : LUT_LIST_PAGE_MAX;
        if (off < 0) off = 0;
        if (lim < 1) lim = 1;
        if (lim > LUT_LIST_PAGE_MAX) lim = LUT_LIST_PAGE_MAX;

        lut_meta_t metas[LUT_LIST_PAGE_MAX];
        const int n = app_lut_store_list_range(metas, lim, off);
        char names[LUT_LIST_PAGE_MAX * (LUT_NAME_MAX + 2)];
        int o = 0;
        names[0] = '\0';
        for (int i = 0; i < n; i++) {
            const int w = snprintf(names + o, sizeof(names) - (size_t)o, "%s%s",
                                   (i > 0) ? "|" : "", metas[i].name);
            if (w <= 0 || (size_t)(o + w) >= sizeof(names)) break;
            o += w;
        }
        lut_send("{\"t\":\"lut\",\"a\":\"list\",\"count\":%d,\"total\":%d,\"off\":%d,"
                 "\"cap\":%d,\"items\":\"%s\"}",
                 n, app_lut_store_count(), off, app_lut_store_capacity(), names);
        return;
    }

    if (strcmp(action, "get") == 0) {
        if (!cJSON_IsString(name)) {
            lut_send_err("bad request");
            return;
        }
        if (!lut_name_valid(name->valuestring)) {
            lut_send_err("bad name");
            return;
        }
        lut_meta_t meta;
        if (!app_lut_store_find(name->valuestring, &meta)) {
            lut_send_err("not found");
            return;
        }
        const int chunks = (int)(((((meta.data_len + 2u) / 3u) * 4u) + LUT_CHUNK_B64 - 1u) /
                                 LUT_CHUNK_B64);
        const cJSON *ci = cJSON_GetObjectItemCaseSensitive(root, "i");
        const cJSON *qj = cJSON_GetObjectItemCaseSensitive(root, "q");
        int idx = cJSON_IsNumber(ci) ? ci->valueint : 0;
        const int query_id = cJSON_IsNumber(qj) ? qj->valueint : 0;
        if (idx < 0) idx = 0;
        if (idx >= chunks) idx = chunks - 1;
        if (idx == 0) {
            // 开始拉一张 LUT 时校验整张 CRC；失败则手机保留旧缓存并提示重存。
            const esp_err_t verr = app_lut_store_verify(name->valuestring);
            if (verr != ESP_OK) {
                lut_send_err(esp_err_to_name(verr));
                return;
            }
        }
        const uint32_t raw_off = (uint32_t)idx * LUT_CHUNK_RAW;
        if (raw_off >= meta.data_len) {
            lut_send_err("chunk offset");
            return;
        }
        uint32_t raw_len = (uint32_t)meta.data_len - raw_off;
        if (raw_len > LUT_CHUNK_RAW) raw_len = LUT_CHUNK_RAW;
        const esp_err_t rerr = app_lut_store_read_range(name->valuestring, raw_off, s_lut_raw,
                                                         raw_len);
        if (rerr != ESP_OK) {
            lut_send_err(esp_err_to_name(rerr));
            return;
        }
        const int n = b64_encode(s_lut_raw, (int)raw_len, s_lut_b64, (int)sizeof(s_lut_b64));
        if (n < 0) {
            lut_send_err("encode failed");
            return;
        }
        lut_send("{\"t\":\"lut\",\"a\":\"data\",\"nm\":\"%s\",\"grid\":%u,"
                 "\"i\":%d,\"n\":%d,\"q\":%d,\"d\":\"%.*s\"}",
                 meta.name, (unsigned)meta.grid, idx, chunks, query_id, n, s_lut_b64);
        return;
    }

    if (strcmp(action, "del") == 0) {
        if (!cJSON_IsString(name)) {
            lut_send_err("bad request");
            return;
        }
        if (!lut_name_valid(name->valuestring)) {
            lut_send_err("bad name");
            return;
        }
        // remove 可能释放/擦除待提交写入正在使用的地址段，先明确取消旧上传。
        if (s_put.active) lut_put_reset();
        const esp_err_t err = app_lut_store_remove(name->valuestring);
        if (err == ESP_OK) {
            const int count = app_lut_store_count();
            lut_send("{\"t\":\"lut\",\"a\":\"ok\",\"nm\":\"%s\",\"count\":%d}", name->valuestring,
                     count);
            lut_send_del(name->valuestring, count);
            settings_store_changed();
        } else {
            lut_send_err(esp_err_to_name(err));
        }
        return;
    }

    if (strcmp(action, "rename") == 0) {
        const cJSON *from = cJSON_GetObjectItemCaseSensitive(root, "from");
        const cJSON *to = cJSON_GetObjectItemCaseSensitive(root, "to");
        if (!cJSON_IsString(from) || !cJSON_IsString(to)) {
            lut_send_err("bad request");
            return;
        }
        if (!lut_name_valid(from->valuestring) || !lut_name_valid(to->valuestring)) {
            lut_send_err("bad name");
            return;
        }
        if (strcmp(from->valuestring, to->valuestring) == 0) {
            lut_send_err("same name");
            return;
        }
        // rename 会在 flash 上搬移数据，不能和半截上传共用可能的空闲槽。
        if (s_put.active) lut_put_reset();
        const esp_err_t err = app_lut_store_rename(from->valuestring, to->valuestring);
        if (err == ESP_OK) {
            const int count = app_lut_store_count();
            lut_send("{\"t\":\"lut\",\"a\":\"ok\",\"nm\":\"%s\",\"count\":%d}", to->valuestring,
                     count);
            (void)lut_send("{\"t\":\"lut\",\"a\":\"renamed\",\"from\":\"%s\",\"nm\":\"%s\","
                           "\"count\":%d}",
                           from->valuestring, to->valuestring, count);
            settings_store_changed();
        } else if (err == ESP_ERR_INVALID_STATE) {
            lut_send_err("name exists");
        } else if (err == ESP_ERR_NOT_FOUND) {
            lut_send_err("not found");
        } else if (err == ESP_ERR_INVALID_ARG) {
            lut_send_err("bad name");
        } else {
            lut_send_err(esp_err_to_name(err));
        }
        return;
    }
}

static void on_ctrl(const char *json, size_t len, void *user) {
    (void)user;
    if (json == NULL || len == 0u) return;

    cJSON *root = cJSON_ParseWithLength(json, len);
    if (root == NULL) {
        PLOGD(TAG, "忽略非 JSON 控制面消息(%u B)", (unsigned)len);
        return;
    }

    const cJSON *type = cJSON_GetObjectItemCaseSensitive(root, "t");
    if (!cJSON_IsString(type) || strcmp(type->valuestring, "lut") != 0) {
        const int shown = (len > 96u) ? 96 : (int)len;
        PLOGD(TAG, "控制面 %u B: %.*s", (unsigned)len, shown, json);
        cJSON_Delete(root);
        return;
    }

    const cJSON *action = cJSON_GetObjectItemCaseSensitive(root, "a");
    if (!cJSON_IsString(action)) {
        cJSON_Delete(root);
        return;
    }

    if (strcmp(action->valuestring, "put") == 0 || strcmp(action->valuestring, "list") == 0 ||
        strcmp(action->valuestring, "get") == 0 || strcmp(action->valuestring, "del") == 0 ||
        strcmp(action->valuestring, "rename") == 0) {
        lut_store_ctrl(root, action->valuestring);
        cJSON_Delete(root);
        return;
    }

    if (strcmp(action->valuestring, "off") == 0) {
        screen_lock();
        s_filter.active = false;
        s_filter.original = false;
        s_filter.has_photo = false;
        s_filter.name[0] = '\0';
        draw_filter_bar_locked();
        screen_unlock();
        cJSON_Delete(root);
        return;
    }

    // 构图辅助线：命令仅携带 g（0..7）。当前值本来就相同也必须回复 prefs。
    if (strcmp(action->valuestring, "guides") == 0) {
        const cJSON *item = cJSON_GetObjectItemCaseSensitive(root, "g");
        int next = 0;
        if (cJSON_IsNumber(item) &&
            app_prefs_decode_int(item->valuedouble, 0, (int)APP_GUIDE_MASK, &next)) {
            screen_lock();
            const bool changed = (uint8_t)next != s_guides;
            if (changed) {
                s_guides = (uint8_t)next;
                if (!settings_save_prefs(s_guides))
                    PLOGW(TAG, "辅助线偏好写入 NVS 失败");
                if (s_settings_open) settings_draw_locked();
            }
            screen_unlock();
            prefs_notify_web(); // 无论是否变化，有效 guides 都广播当前快照。
        }
        cJSON_Delete(root);
        return;
    }

    if (strcmp(action->valuestring, "state") == 0) {
        const cJSON *idx = cJSON_GetObjectItemCaseSensitive(root, "i");
        const cJSON *count = cJSON_GetObjectItemCaseSensitive(root, "n");
        const cJSON *orig = cJSON_GetObjectItemCaseSensitive(root, "orig");
        const cJSON *mode = cJSON_GetObjectItemCaseSensitive(root, "mode");
        const cJSON *name = cJSON_GetObjectItemCaseSensitive(root, "nm");
        const cJSON *photo = cJSON_GetObjectItemCaseSensitive(root, "ph");
        const cJSON *photo_id = cJSON_GetObjectItemCaseSensitive(root, "pid");
        const cJSON *strength = cJSON_GetObjectItemCaseSensitive(root, "st");
        const cJSON *guide_item = cJSON_GetObjectItemCaseSensitive(root, "g");
        if (!cJSON_IsNumber(count) || count->valueint <= 0) {
            cJSON_Delete(root);
            return;
        }

        int n = count->valueint;
        if (n > 999) n = 999;
        int i = cJSON_IsNumber(idx) ? idx->valueint : 0;
        if (i < 0) i = 0;
        if (i >= n) i = n - 1;

        screen_lock();
        const bool was_idle = s_filter.idle;
        s_filter.active = true;
        s_filter.count = (uint16_t)n;
        s_filter.index = (uint16_t)i;
        s_filter.original = cJSON_IsTrue(orig) ||
                            (cJSON_IsNumber(orig) && orig->valueint != 0);
        // 手机把相机关了(或从没开过)会送 mode="idle":设备退回待机页,别让上一帧
        // 静帧一直挂在取景区,用户会以为预览卡住了。旧版网页不带 mode 时按实时取景处理。
        s_filter.idle = cJSON_IsString(mode) && strcmp(mode->valuestring, "idle") == 0;
        s_filter.live = !s_filter.idle &&
                        (!cJSON_IsString(mode) || strcmp(mode->valuestring, "still") != 0);
        // 过滤镜名:手机在选择滤镜/切换时随状态一起送,设备在取景区下沿显示它。
        // 摄像头预览期间用户看不到手机屏,屏上的名字是唯一"我现在套的是哪种光"的提示。
        if (cJSON_IsString(name)) {
            copy_filter_name(s_filter.name, sizeof(s_filter.name), name->valuestring);
        } else {
            s_filter.name[0] = '\0';
        }
        // 有静帧才谈得上"对比";旧版网页不带 ph 时保守地认为没有。
        s_filter.has_photo = cJSON_IsTrue(photo) ||
                             (cJSON_IsNumber(photo) && photo->valueint != 0);
        s_filter.photo_id = cJSON_IsNumber(photo_id) ? (uint16_t)photo_id->valueint : 0u;
        // 强度:手机端滑块 0..100,缺省按 100(旧版网页不带 st)。
        int str = cJSON_IsNumber(strength) ? strength->valueint : 100;
        if (str < 0) str = 0;
        if (str > 100) str = 100;
        s_filter.strength = (uint8_t)str;
        // 胶卷名(手机按当前 LUT 的 film 字段送,例如 "P800"):边码上替代画幅字样,
        // 让"我现在装的是哪一卷"一眼可见。只收可打印 ASCII —— 中文点阵是按字符串
        // 表生成的,手机随便送一个汉字会画成空心方框。
        const cJSON *film = cJSON_GetObjectItemCaseSensitive(root, "fs");
        if (cJSON_IsString(film)) {
            const char *src = film->valuestring;
            size_t k = 0;
            for (; src[k] != '\0' && (k + 1u) < sizeof(s_filter.stock); k++) {
                const unsigned char c = (unsigned char)src[k];
                if (c < 0x20u || c > 0x7Eu) break;
                s_filter.stock[k] = (char)c;
            }
            s_filter.stock[k] = '\0';
        } else {
            s_filter.stock[0] = '\0';
        }
        // 手机那边已经把静帧清掉了(保存/放弃完成),浮层就该收起来。
        if (!s_filter.has_photo ||
            (s_confirm_open && s_filter.photo_id != s_confirm_photo_id)) {
            s_confirm_open = false;  // 手机换图/清图后，旧确认浮层自动失效
        }
        // 刚进入"待机"(手机把相机停了):把取景区换成待机页,顺手清掉上一帧残影。
        // 第一帧画面到来后会由手机的条带重新铺满取景区,不需要额外清屏。
        if (s_filter.idle && !was_idle && !s_settings_open && s_toast_until_ms == 0u) {
            app_screen_show_standby(&s_info, s_status.connected);
            status_refresh_locked();
        }
        bool prefs_changed = false;
        int next = 0;
        if (cJSON_IsNumber(guide_item) &&
            app_prefs_decode_int(guide_item->valuedouble, 0, (int)APP_GUIDE_MASK, &next) &&
            (uint8_t)next != s_guides) {
            s_guides = (uint8_t)next;
            prefs_changed = true;
        }
        // 显示固定为物理竖屏。旧会话可能仍在 state 中携带 or，这里不读取、不保存、不执行。
        if (s_settings_open) settings_draw_locked();
        else draw_filter_bar_locked();
        if (prefs_changed && !settings_save_prefs(s_guides))
            PLOGW(TAG, "界面偏好写入 NVS 失败");
        screen_unlock();
        if (prefs_changed) prefs_notify_web();
        cJSON_Delete(root);
        return;
    }

    cJSON_Delete(root);
}

// 按键 → 手机。调用者不能持有屏锁或 link 锁(link_send_text 内部会拿 link 锁)。
static bool send_lut_action(const char *action) {
    char msg[48];
    const int n = snprintf(msg, sizeof(msg), "{\"t\":\"lut\",\"a\":\"%s\"}", action);
    if (n <= 0) return false;
    const esp_err_t err = link_send_text(msg, (size_t)n);
    if (err != ESP_OK) PLOGD(TAG, "LUT 控制发送失败(%s): %s", action, esp_err_to_name(err));
    return err == ESP_OK;
}

// 设备上的 OK 在实时取景时就是快门。拍照由手机执行(它持有摄像头),设备只发意图。
static bool send_capture_action(void) {
    static const char msg[] = "{\"t\":\"capture\",\"a\":\"shot\"}";
    const esp_err_t err = link_send_text(msg, sizeof(msg) - 1u);
    if (err != ESP_OK) PLOGD(TAG, "拍照控制发送失败: %s", esp_err_to_name(err));
    return err == ESP_OK;
}

// 拍完之后的"存/弃"结论。手机收到 save 才导出 PNG 到相册,收到 discard 直接丢帧。
static bool send_capture_result(bool save, uint16_t photo_id) {
    char msg[96];
    const int n = snprintf(msg, sizeof(msg), "{\"t\":\"capture\",\"a\":\"%s\",\"pid\":%u}",
                           save ? "save" : "discard", (unsigned)photo_id);
    if (n <= 0 || n >= (int)sizeof(msg)) return false;
    const esp_err_t err = link_send_text(msg, (size_t)n);
    if (err != ESP_OK) {
        PLOGD(TAG, "拍照结果发送失败(%s): %s", save ? "save" : "discard", esp_err_to_name(err));
    }
    return err == ESP_OK;
}

static void on_connect(void *user) {
    (void)user;
    // 只有通过 hello 的会话才算 Web 会话。先登记新会话，再补发锁内记录的目标状态；
    // 通知状态和发送都在专用锁内，避免 link 回调与每秒 tick 同时补发。
    (void)xSemaphoreTake(s_settings_notify_lock, portMAX_DELAY);
    s_web_session = true;
    s_settings_web_open = false;
    s_prefs_pending = true; // 认证后的首个事件：无论是否改过滤镜都立即告知硬件保存的偏好
    prefs_send_locked();
    (void)xSemaphoreGive(s_settings_notify_lock);
    // 等待页不换成"已连接":用户手上没有第二块屏,等待页上有 AP 与网址,不能丢。
    // 这里只把投屏区清空(上一轮的残影不该留在新会话里)+ 刷新状态栏。
    s_status.connected = true;
    s_streaming = false;   // 新会话还没有帧,等第一帧到来才变绿
    s_showing_info = false;  // 手机连上了,把屏让给投屏区
    s_confirm_open = false;
    s_toast_until_ms = 0u;
    memset(&s_filter, 0, sizeof(s_filter));
    s_filter.live = true;
    s_filter.strength = 100;

    // 连接成功但手机还没选图片/开相机时不会有条带;以前这里直接清黑,屏上只剩
    // 两条状态栏,看起来像显示坏了。保留一张"已连接,等待画面"页,第一帧到来后由
    // 手机的 6 条条带自然覆盖投屏区。设置页打开时让设置页留在最上面。
    if (!s_settings_open) {
        screen_lock();
        app_screen_show_standby(&s_info, true);
        status_refresh_locked();
        screen_unlock();
    }
    // 新 Web 会话可能是在设置页已打开后才连上的，必须补收锁内记录的目标状态。
    settings_notify_retry();
}

static void on_disconnect(void *user) {
    (void)user;
    (void)xSemaphoreTake(s_settings_notify_lock, portMAX_DELAY);
    s_web_session = false;
    s_settings_web_open = false; // 旧会话已消失；设置页本身仍保持打开
    s_prefs_pending = false;
    (void)xSemaphoreGive(s_settings_notify_lock);
    s_status.connected = false;
    s_streaming = false;
    s_showing_info = false;
    s_confirm_open = false;
    s_toast_until_ms = 0u;
    memset(&s_filter, 0, sizeof(s_filter));
    s_filter.live = true;
    s_filter.strength = 100;

    if (!s_settings_open) {
        screen_lock();
        app_screen_show_waiting(&s_info);   // 回到等待页,把 AP / 网址重新摆在用户眼前
        status_refresh_locked();
        screen_unlock();
    }
}

// ---------------------------------------------------------------------------
// 1 s 周期定时器
// ---------------------------------------------------------------------------

static void tick_cb(void *arg) {
    (void)arg;
    if (s_sleeping) return;

    const uint32_t now = now_ms();

    // 0) 一次性提示卡到点自动收掉：按当前真实状态恢复主界面，而不是假设手机一定
    //    回到了取景（保存导出较慢、手机可能已经断开/待机）。设置页打开时不动屏。
    if (s_toast_until_ms != 0u && !s_settings_open && (int32_t)(now - s_toast_until_ms) >= 0) {
        s_toast_until_ms = 0u;
        screen_lock();
        redraw_after_overlay_locked();
        screen_unlock();
    }

    // 1) 2 s 无帧 → 手机停止推流。协议里心跳由手机发,设备不主动探活。
    if (s_streaming && (uint32_t)(now - s_last_frame_ms) > STREAM_IDLE_MS) {
        s_streaming = false;
        PLOGI(TAG, "%u ms 无帧,停止推流", (unsigned)STREAM_IDLE_MS);
    }

    // 2) 电量 / 链路状态:先取数据(要碰 link 锁),再进屏锁,保证锁序一致。
    const power_batt_t batt = power_batt_get();
    if (batt.soc >= 0) s_status.battery_pct = batt.soc;
    const int soc = s_status.battery_pct;

    s_status.connected = link_connected();
    s_status.ble_ready = s_ble_ready;
    s_status.needs_charge = power_guard_needs_charge(soc);
    s_status.rssi_dbm = link_rssi_dbm();
    // 页面版本:旧页面(浏览器缓存)报的 caps.page 小于固件期望值时,状态栏闪 UPD。
    const int page_ver = link_client_page_version();
    s_status.page_stale = (page_ver > 0) && (page_ver < LINK_PAGE_VER);
    s_status.dropped = link_get_stats().dropped;
    // fps 必须每秒取一次(link 内部按整秒窗口折算);不推流时屏上显示 0fps。
    const uint32_t fps_now = link_fps();
    s_status.fps = s_streaming ? fps_now : 0u;

    // 3) 低电降帧:策略在 power_guard_fps_cap 里,这里只负责下发。调用是幂等的。
    //    闲置降级:没有客户端 60 s 后压到 1 fps + 25% 背光,客户端一回来立即恢复。
    //    忘了关页面就锁屏走人是最常见的用法,设备不该整晚满屏亮着。
    if (s_status.connected) {
        s_idle_ticks = 0;
    } else if (s_idle_ticks < 600u) {
        s_idle_ticks++;
    }
    const bool idle_quiet = (s_idle_ticks >= 60u);
    uint32_t cap = power_guard_fps_cap(soc, FPS_MAX);
    if (idle_quiet && cap > 1u) cap = 1u;
    link_set_fps_cap(cap);
    if (cap != s_fps_cap_applied) {
        s_fps_cap_applied = cap;
        PLOGI(TAG, "帧率上限 → %u fps(电量 %d%%%s)", (unsigned)cap, soc,
              (soc < 0) ? ",未知" : "");
    }

    // 4) 保底息屏:临界电量或长时间无连接时灭背光,省电且避免烧屏。
    const bool blank = power_guard_should_blank(soc, s_status.connected);
    const uint8_t want = blank ? 0u : (idle_quiet ? 25u : s_backlight_pct);
    if (want != s_backlight_applied) {
        s_backlight_applied = want;
        (void)render_panel_backlight(want);
    }

    // 5) 重绘状态栏(y=0..19)。信息页也照样刷新:顶 20 行归设备,不吃页面内容。
    //    硬件设置页整屏归设置，顶部有自己的标题，不能被状态栏覆盖。
    if (!s_settings_open) {
        screen_lock();
        status_refresh_locked();
        screen_unlock();
    }

    // 成功发送才更新 s_settings_web_open；偶发发送失败在这里补送，仍保持状态去重。
    // 设置页的切入/返回/sleep 不在本定时器上下文中做 flash 或 UI 等待。
    settings_notify_retry();
    prefs_notify_retry();

    // 6) 每秒一条 state 心跳。协议 §7 规定设备侧 1 Hz 上报,手机据此显示电量/帧率/
    //    丢帧/信号,并在丢帧持续上升时自己降速;手机端连续 3 s 收不到就判定流已死。
    //    以前这里"明确不做心跳",结果手机没有任何设备侧信息可用,只能盲推。
    //    只在有会话时发:没连手机就什么都不发,不做无意义广播。
    if (s_status.connected) {
        link_state_t st;
        memset(&st, 0, sizeof(st));
        st.device_id = s_info.device_id;
        st.fw_ver = FW_VER;
        st.online = true;
        st.battery_pct = soc;
        st.fps = s_status.fps;
        st.dropped = s_status.dropped;
        st.seq_last = s_status.seq_last;
        st.uptime_ms = (uint64_t)(esp_timer_get_time() / 1000);
        st.rssi_dbm = s_status.rssi_dbm;
        st.last_error = NULL;
        st.id = ++s_state_id;
        char state_buf[256];
        const size_t state_len = link_ctrl_state(state_buf, sizeof(state_buf), &st);
        if (state_len > 0) {
            const esp_err_t serr = link_send_text(state_buf, state_len);
            if (serr != ESP_OK) PLOGD(TAG, "state 发送失败: %s", esp_err_to_name(serr));
        }
    }

    // 7) 每 30 s 一条 DEBUG 记录。无 PSRAM 的 C3 上 TLS 会话要 20 KB、lwIP 接收
    //    窗口还要一份,watchdog 之外最容易出问题的就是堆:这里同时记最大空闲块
    //    与历史最低水位,掉到 20 KB 以下就该怀疑有未释放的会话。
    s_tick_count++;
    if ((s_tick_count % 30u) == 0u) {
        // stock/frame/page 也记下来:胶卷名与过片计数只从页面消息里来,串口是唯一
        // 能在无相机硬件时验证"页面发的边码真的到了屏上"的通道。
        PLOGI(TAG,
              "运行 %u s:cap=%u streaming=%d soc=%d fps=%u drop=%u heap=%u largest=%u min=%u "
              "stock=%s frame=%u/%u page=%d",
              (unsigned)s_tick_count, (unsigned)cap, (int)s_streaming, soc, (unsigned)s_status.fps,
              (unsigned)s_status.dropped, (unsigned)esp_get_free_heap_size(),
              (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT),
              (unsigned)esp_get_minimum_free_heap_size(),
              (s_filter.stock[0] != '\0') ? s_filter.stock : "-", (unsigned)s_frame_no,
              (unsigned)ROLL_FRAMES, (int)page_ver);
    }
}

// ---------------------------------------------------------------------------
// 启动
// ---------------------------------------------------------------------------

// 身份(AP 密码 / 令牌)存独立 identity 分区,而不是 NVS。
// 0x0 合并固件会覆盖 NVS(0x9000..0xEFFF),导致每次刷机后密码/令牌变化,
// 手机保存的 Wi-Fi 和网页 token 随即失效。identity 分区放在应用区之后
// (0x7F0000),合并镜像远小于该地址,正常 0x0 刷写不会碰它。
#define IDENTITY_MAGIC 0x50534944u  // "PSID"
#define IDENTITY_VERSION 1u
#define IDENTITY_PARTITION_LABEL "identity"
#define IDENTITY_PARTITION_SUBTYPE 0x40

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t reserved;
    char token[20];
    char pass[16];
} identity_blob_t;

static const esp_partition_t *identity_partition(void) {
    return esp_partition_find_first(ESP_PARTITION_TYPE_DATA, IDENTITY_PARTITION_SUBTYPE,
                                    IDENTITY_PARTITION_LABEL);
}

static bool identity_blob_valid(const identity_blob_t *b) {
    return b->magic == IDENTITY_MAGIC && b->version == IDENTITY_VERSION &&
           b->token[sizeof(b->token) - 1] == '\0' && strlen(b->token) == 16 &&
           b->pass[sizeof(b->pass) - 1] == '\0' && strlen(b->pass) == PASS_LEN;
}

static bool identity_load(void) {
    const esp_partition_t *p = identity_partition();
    if (p == NULL) {
        PLOGW(TAG, "identity 分区不存在,身份只在本次启动有效");
        return false;
    }

    identity_blob_t b;
    esp_err_t err = esp_partition_read(p, 0, &b, sizeof(b));
    if (err != ESP_OK || !identity_blob_valid(&b)) return false;

    memcpy(s_token, b.token, sizeof(s_token));
    memcpy(s_pass, b.pass, sizeof(s_pass));
    return true;
}

static void identity_save(void) {
    const esp_partition_t *p = identity_partition();
    if (p == NULL) {
        PLOGW(TAG, "identity 分区不存在,身份无法持久化");
        return;
    }

    identity_blob_t b;
    memset(&b, 0, sizeof(b));
    b.magic = IDENTITY_MAGIC;
    b.version = IDENTITY_VERSION;
    memcpy(b.token, s_token, sizeof(b.token));
    memcpy(b.pass, s_pass, sizeof(b.pass));

    esp_err_t err = esp_partition_erase_range(p, 0, p->size);
    if (err == ESP_OK) err = esp_partition_write(p, 0, &b, sizeof(b));
    if (err != ESP_OK) {
        PLOGW(TAG, "身份写入 identity 分区失败(%s),下次启动会重新生成", esp_err_to_name(err));
    }
}

static void identity_generate(void) {
    // 令牌:esp_random() 取 8 字节 → 16 个小写十六进制。hello 里带它,屏上也要能读到。
    uint8_t rnd[8];
    const uint32_t r0 = esp_random();
    const uint32_t r1 = esp_random();
    memcpy(rnd, &r0, sizeof(r0));
    memcpy(rnd + sizeof(r0), &r1, sizeof(r1));
    static const char HEX_LOWER[] = "0123456789abcdef";
    for (size_t i = 0; i < sizeof(rnd); i++) {
        s_token[i * 2] = HEX_LOWER[(rnd[i] >> 4) & 0x0Fu];
        s_token[i * 2 + 1] = HEX_LOWER[rnd[i] & 0x0Fu];
    }
    s_token[16] = '\0';

    // AP 密码:8 位小写字母+数字。字母表长度 32 是 2 的幂,按位取模没有偏斜;
    // 每 5 bit 出一个字符,32 bit 随机数够 6 个字符,剩下 2 个再换一个随机数。
    uint32_t pool = esp_random();
    int bits_left = 32;
    for (size_t i = 0; i < PASS_LEN; i++) {
        if (bits_left < 5) {
            pool = esp_random();
            bits_left = 32;
        }
        s_pass[i] = PASS_ALPHABET[pool & (PASS_ALPHABET_LEN - 1u)];
        pool >>= 5;
        bits_left -= 5;
    }
    s_pass[PASS_LEN] = '\0';
}

// 生成设备 ID / 令牌 / AP 名 / AP 密码。全部落在静态缓冲里(屏上要显示,不能是临时量)。
static void make_identity(void) {
    uint8_t mac[6] = {0};
    esp_err_t err = esp_efuse_mac_get_default(mac);
    if (err != ESP_OK) {
        // eFuse 读不出来极少见,但真出现时不能让设备变成同一台:用随机值兜底。
        PLOGW(TAG, "读 MAC 失败(%s),改用随机值生成身份", esp_err_to_name(err));
        const uint32_t r = esp_random();
        mac[3] = (uint8_t)(r >> 16);
        mac[4] = (uint8_t)(r >> 8);
        mac[5] = (uint8_t)r;
    }

    // 设备 ID:PSP- + MAC 后 3 字节(6 个大写十六进制)= 10 字符,正好放进 device_id[16]。
    // 先掩到 8 bit 再格式化:既表达意图,也让编译器的格式化长度检查无需猜取值范围。
    snprintf(s_devid, sizeof(s_devid), "PSP-%02X%02X%02X", (unsigned)(mac[3] & 0xFFu),
             (unsigned)(mac[4] & 0xFFu), (unsigned)(mac[5] & 0xFFu));

    // AP 名:Passport-XXXX,取自 MAC 后 2 字节,便于多台设备并排时区分。
    const unsigned mac_tail = (((unsigned)mac[4] & 0xFFu) << 8) | ((unsigned)mac[5] & 0xFFu);
    snprintf(s_ssid, sizeof(s_ssid), "Passport-%04X", mac_tail & 0xFFFFu);

    if (identity_load()) {
        PLOGI(TAG, "身份已从 identity 分区恢复");
        return;
    }

    identity_generate();
    identity_save();
    PLOGI(TAG, "身份已生成并保存到 identity 分区");
}

esp_err_t app_backscreen_start(void) {
    // 0) 屏锁要最先有:后面的错误页、回调都可能立刻用到它。
    if (s_screen_lock == NULL) {
        s_screen_lock = xSemaphoreCreateMutex();
        if (s_screen_lock == NULL) {
            PLOGE(TAG, "屏锁创建失败(内存不足)");
            return ESP_ERR_NO_MEM;
        }
    }
    if (s_settings_notify_lock == NULL) {
        s_settings_notify_lock = xSemaphoreCreateMutex();
        if (s_settings_notify_lock == NULL) {
            PLOGE(TAG, "设置事件锁创建失败(内存不足)");
            return ESP_ERR_NO_MEM;
        }
    }
    s_web_session = false;
    s_settings_web_open = false;
    s_settings_web_want = false;
    if (!app_shutter_sound_init()) {
        PLOGW(TAG, "shutter sound unavailable; continuing");
    }
    settings_load_prefs(); // NVS 已可用；先于首帧绘制恢复辅助线；显示始终竖屏。

    s_backlight_pct = 100;
    s_backlight_applied = 0xFFu;  // 0xFF = "未知",让第一次 tick 一定写一次
    memset(&s_status, 0, sizeof(s_status));
    s_status.battery_pct = POWER_SOC_UNKNOWN;  // 任何早期设置页都不能误报 0%

    // 1) 面板:必须在 bsp_display_init() 之后(main.c 已按顺序调用)。
    esp_err_t err = render_panel_init();
    if (err != ESP_OK) {
        PLOGE(TAG, "面板初始化失败: %s", esp_err_to_name(err));
        // 屏可能根本没亮,这一页是给"只是初始化失败"的情况留的线索。
        screen_lock();
        show_error_page_locked("屏幕初始化失败", "render_panel_init 返回错误",
                               "查串口日志:SPI 与面板接线");
        screen_unlock();
        return err;
    }
    app_screen_init();                       // 清屏 + 状态栏骨架(幂等)
    (void)render_panel_backlight(100);       // 先点屏:tick 起来之前也得看得见
    s_backlight_applied = 100;

    // 2) 电量计:起不来只是没有百分比,不影响背屏主功能。
    err = power_batt_start();
    if (err != ESP_OK) {
        PLOGW(TAG, "电量轮询未启动(%s),状态栏将显示 --%%", esp_err_to_name(err));
    }
    // 2.1) 本地 LUT 仓尽早初始化：设置页的目录和上传接口都依赖它，不能等第一秒 tick。
    (void)app_lut_store_init();

    // 3) 身份:设备 ID / 令牌 / AP 名 / AP 密码。
    make_identity();

    // 4) 屏上要显示的字符串先挂好。放在 link_start 之前:on_connect/on_disconnect
    //    可能在启动过程中就被调到,那时 s_info 必须已经是有效指针。
    memset(&s_info, 0, sizeof(s_info));
    s_info.ap_ssid = s_ssid;
    s_info.ap_pass = s_pass;
    s_info.ip = link_ap_ip();
    s_info.token = s_token;
    s_info.fw_ver = FW_VER;
    s_info.device_id = s_devid;
    // 先用默认值填好:link_start 内部可能立刻触发 on_connect,那时 s_info 必须有效。
    // 真正端口/协议在 link_start 返回后再按实际启动结果修正。
    s_info.port = LINK_HTTPS_PORT_DEFAULT;
    s_info.https = true;

    // HTTPS 握手要占 TLS 缓冲,本板没有 PSRAM;BLE 控制面只是便利通道,默认关掉,
    // 把 RAM 留给 Wi-Fi 取景。需要 BLE 调试时再打开。
    s_ble_ready = false;
    s_info.ble_ready = s_ble_ready;

    memset(&s_status, 0, sizeof(s_status));
    s_status.battery_pct = POWER_SOC_UNKNOWN;
    s_status.ble_ready = s_ble_ready;

    // 5) link 配置。link_start 内部按值拷贝整个 cfg,所以放栈上没问题。
    link_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    // 长度都已在生成时确定,用整块拷贝避免 -Wformat-truncation 噪音。
    memcpy(cfg.device_id, s_devid, sizeof(cfg.device_id));  // 两者都是 16 B
    memcpy(cfg.token, s_token, sizeof(cfg.token));          // 两者都是 20 B
    memcpy(cfg.ap_ssid, s_ssid, sizeof(cfg.ap_ssid));       // 两者都是 32 B
    memcpy(cfg.ap_pass, s_pass, sizeof(cfg.ap_pass));       // 两者都是 16 B
    memcpy(cfg.fw_ver, FW_VER, sizeof(FW_VER));             // 连结尾 0 一起拷
    cfg.port = LINK_HTTPS_PORT_DEFAULT;
    cfg.enable_ble = false;
    cfg.enable_usb = true;

    link_callbacks_t cbs;
    memset(&cbs, 0, sizeof(cbs));
    cbs.on_frame = on_frame;
    cbs.on_ctrl = on_ctrl;
    cbs.on_connect = on_connect;
    cbs.on_disconnect = on_disconnect;
    cbs.user = NULL;  // 回调都读本文件的静态状态,不需要上下文指针

    // 6) 起链路。失败不 abort:屏幕上留下原因,长按 OK 还能进硬件设置/再长按休眠。
    err = link_start(&cfg, &cbs);
    if (err != ESP_OK) {
        PLOGE(TAG, "链路启动失败: %s", esp_err_to_name(err));
        char detail[64];
        snprintf(detail, sizeof(detail), "link_start 返回 %s", esp_err_to_name(err));
        screen_lock();
        show_error_page_locked("链路启动失败", detail, "查串口日志,长按 OK 设置");
        screen_unlock();
        return err;
    }
    s_started = true;

    // 6.1) link 可能因为内存不足回退到 HTTP;把实际端口/协议写回信息页,二维码和
    //      文字必须和真正在跑的服务一致,否则手机扫了也连不上。
    s_info.port = link_port();
    s_info.https = link_is_https();

    // 7) 开机信息页 + 1 s 周期刷新。
    s_showing_info = true;
    app_screen_show_boot(&s_info);

    const esp_timer_create_args_t tick_args = {
        .callback = tick_cb,
        .arg = NULL,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "bs_tick",
        .skip_unhandled_events = true,
    };
    err = esp_timer_create(&tick_args, &s_tick);
    if (err != ESP_OK) {
        PLOGE(TAG, "定时器创建失败: %s", esp_err_to_name(err));
        return err;  // 链路其实是好的,只是状态栏不再自动刷新
    }
    err = esp_timer_start_periodic(s_tick, TICK_INTERVAL_US);
    if (err != ESP_OK) {
        PLOGE(TAG, "定时器启动失败: %s", esp_err_to_name(err));
        return err;
    }
    // 设置页名字溢出时才启动的 8 fps 定时器；不占常驻 tick，也不驱动整屏刷新。
    const esp_timer_create_args_t anim_args = {
        .callback = settings_anim_cb,
        .arg = NULL,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "bs_lut_anim",
        .skip_unhandled_events = true,
    };
    err = esp_timer_create(&anim_args, &s_settings_anim);
    if (err != ESP_OK) {
        s_settings_anim = NULL;
        PLOGW(TAG, "settings animation timer create failed: %s", esp_err_to_name(err));
    }

    PLOGI(TAG, "就绪: id=%s ap=%s port=%u token=%s", s_devid, s_ssid, (unsigned)cfg.port,
          s_token);
    return ESP_OK;
}

// ---------------------------------------------------------------------------
// 按键
// ---------------------------------------------------------------------------

void app_backscreen_on_button(bsp_btn_t btn, bsp_btn_ev_t ev) {
    // 本函数会被 main 的主循环调用(事件源自 esp_timer 任务里的按键回调)。
    // 除了休眠那条路,这里都只做内存操作和一次条带推送,不做任何耗时动作。
    if (s_sleeping) return;

    // 长按 OK：正常界面进入硬件设置；已经在设置页时长按作为休眠入口保留。
    if (btn == BSP_BTN_OK && ev == BSP_BTN_LONG) {
        if (s_settings_open) {
            app_backscreen_sleep_now();
            return;
        }
        screen_lock();
        settings_open_locked();
        screen_unlock();
        settings_notify_web(true);
        return;
    }

    // 硬件设置页：UP/DOWN 逐项选择（页面随选择自动滚动），OK 返回；
    // 双击 OK 打开删除确认，必须再按 OK 确认，不会单击误删。
    if (s_settings_open) {
        if (ev == BSP_BTN_DOUBLE && btn == BSP_BTN_OK) {
            screen_lock();
            settings_confirm_open_locked();
            screen_unlock();
            return;
        }
        if (ev != BSP_BTN_CLICK) return;
        if (s_settings_delete_confirm) {
            switch (btn) {
                case BSP_BTN_UP:
                    screen_lock();
                    if (s_settings_delete_choice != 0u) {
                        s_settings_delete_choice = 0u;
                        settings_draw_locked();
                    }
                    screen_unlock();
                    break;
                case BSP_BTN_DOWN:
                    screen_lock();
                    if (s_settings_delete_choice != 1u) {
                        s_settings_delete_choice = 1u;
                        settings_draw_locked();
                    }
                    screen_unlock();
                    break;
                case BSP_BTN_OK:
                    if (s_settings_delete_choice == 1u) {
                        settings_delete_selected();
                    } else {
                        screen_lock();
                        s_settings_delete_confirm = false;
                        s_settings_delete_choice = 0u;
                        s_settings_notice[0] = '\0';
                        settings_draw_locked();
                        screen_unlock();
                    }
                    break;
                default:
                    break;
            }
            return;
        }
        switch (btn) {
            case BSP_BTN_OK: {
                bool close = false;
                bool marquee_done = false;
                bool changed_prefs = false;
                bool saved_ok = true;
                screen_lock();
                const app_settings_page_t page = s_settings_page;
                const int row = s_settings_lut_selected;
                const int stored = app_lut_store_count();
                if (page == APP_SETTINGS_PAGE_ROOT) {
                    if (row == APP_SETTINGS_ROOT_FILTERS) {
                        s_settings_page = APP_SETTINGS_PAGE_FILTERS;
                        s_settings_lut_selected = 0;
                        s_settings_lut_first = 0;
                    } else if (row == APP_SETTINGS_ROOT_GUIDES) {
                        s_settings_page = APP_SETTINGS_PAGE_GUIDES;
                        s_settings_lut_selected = 0;
                    } else if (row == APP_SETTINGS_ROOT_SYSTEM) {
                        s_settings_page = APP_SETTINGS_PAGE_SYSTEM;
                        s_settings_lut_selected = 0;
                    } else if (row == APP_SETTINGS_ROOT_SOUND) {
                        // Sound is toggled below, outside the screen lock (NVS).
                        // Keep settings open on this row.
                    } else {
                        close = true;
                    }
                    s_settings_notice[0] = '\0';
                } else if (page == APP_SETTINGS_PAGE_GUIDES) {
                    if (row >= 0 && row < 3) {
                        const uint8_t bit = (uint8_t)(1u << (unsigned)row);
                        s_guides ^= bit;
                        s_guides &= (uint8_t)APP_GUIDE_MASK;
                        changed_prefs = true;
                        saved_ok = settings_save_prefs(s_guides);
                        snprintf(s_settings_notice, sizeof(s_settings_notice), "%s",
                                 saved_ok ? "" : "保存失败，仅本次有效");
                    } else {
                        s_settings_page = APP_SETTINGS_PAGE_ROOT;
                        s_settings_lut_selected = APP_SETTINGS_ROOT_GUIDES;
                        s_settings_notice[0] = '\0';
                    }
                } else if (page == APP_SETTINGS_PAGE_SYSTEM) {
                    s_settings_page = APP_SETTINGS_PAGE_ROOT;
                    s_settings_lut_selected = APP_SETTINGS_ROOT_SYSTEM;
                    s_settings_notice[0] = '\0';
                } else if (page == APP_SETTINGS_PAGE_FILTERS) {
                    if (row == app_settings_row_count(stored) - 1) {
                        s_settings_page = APP_SETTINGS_PAGE_ROOT;
                        s_settings_lut_selected = APP_SETTINGS_ROOT_FILTERS;
                        s_settings_notice[0] = '\0';
                        marquee_done = true;
                    } else if (row >= 0 && row < APP_SETTINGS_BUILTIN_ROWS) {
                        snprintf(s_settings_notice, sizeof(s_settings_notice), "内置滤镜只读");
                    } else if (app_settings_row_is_stored(row, stored)) {
                        snprintf(s_settings_notice, sizeof(s_settings_notice), "双击 OK 删除");
                    }
                }
                if (close) settings_close_locked();
                else if (!(page == APP_SETTINGS_PAGE_ROOT && row == APP_SETTINGS_ROOT_SOUND))
                    settings_draw_locked();
                screen_unlock();
                if (changed_prefs) prefs_notify_web();
                if (marquee_done) settings_marquee_stop();
                if (close) {
                    settings_marquee_stop();
                    settings_notify_web(false);
                }
                if (page == APP_SETTINGS_PAGE_ROOT && row == APP_SETTINGS_ROOT_SOUND) {
                    // NVS 提交不在屏锁内；播放只投递通知，不阻断按键主循环。
                    const bool enabled = app_shutter_sound_set_enabled(!app_shutter_sound_enabled());
                    screen_lock();
                    if (s_settings_open && s_settings_page == APP_SETTINGS_PAGE_ROOT &&
                        s_settings_lut_selected == APP_SETTINGS_ROOT_SOUND) {
                        snprintf(s_settings_notice, sizeof(s_settings_notice), "%s",
                                 enabled ? "" : "音效保存失败");
                        settings_draw_locked();
                    }
                    screen_unlock();
                    if (enabled && app_shutter_sound_enabled()) app_shutter_sound_play();
                }
                break;
            }
            case BSP_BTN_UP:
                screen_lock();
                settings_move_locked(-1);
                screen_unlock();
                break;
            case BSP_BTN_DOWN:
                screen_lock();
                settings_move_locked(1);
                screen_unlock();
                break;
            default:
                break;
        }
        return;
    }
    if (ev != BSP_BTN_CLICK) return;  // PRESS / DOUBLE / RELEASE 一律不管

    // 启动失败时屏上是错误页:长按 OK 仍可进设置（再长按休眠），别的键没意义。
    if (!s_started) return;
    // 保存提示卡显示期间短按键一律忽略：否则 OK 会在提示卡背后重新打开确认浮层，
    // 2.6 s 后 tick 清理提示卡时又把浮层冲掉，留下 s_confirm_open=true 的幽灵状态。
    if (s_toast_until_ms != 0u) return;

    // 一旦手机进入会话,三个键就变成取景器的物理控制:
    //   UP 上一个滤镜 / DOWN 下一个滤镜 / OK 拍照或打开保存/删除确认。
    // 手机端负责真正的滤镜切换,设备只发意图;断线后自动回到本机页面控制。
    if (s_status.connected) {
        // 浮层打开时三个键只服务"保存/删除":UP/DOWN 切选项,OK 确认,其余键忽略。
        if (s_confirm_open) {
            switch (btn) {
                case BSP_BTN_UP:
                case BSP_BTN_DOWN:
                    screen_lock();
                    s_confirm_choice ^= 1u;
                    app_screen_draw_confirm(s_confirm_choice, &s_filter);
                    screen_unlock();
                    break;
                case BSP_BTN_OK: {
                    screen_lock();
                    const bool save = (s_confirm_choice & 1u) == 0u;
                    const uint16_t photo_id = s_confirm_photo_id;
                    screen_unlock();
                    // 先发结论再收浮层:手机收到 save 会导出 PNG 并把 ph 置 false,
                    // 那一帧状态回来时浮层已经关了,屏上不会闪一下旧照片。
                    if (!send_capture_result(save, photo_id)) {
                        // 发送失败时保留浮层让用户重试，不能假装“正在保存”。
                        PLOGW(TAG, "拍照结论发送失败，保留确认浮层");
                        break;
                    }
                    screen_lock();
                    s_confirm_open = false;
                    if (save) {
                        // 保存发生在手机侧(设备没有照片存储)。提示卡期间丢弃手机条带，
                        // 到期后按真实状态重绘；手机导出完成才回取景并发送新状态。
                        app_screen_draw_chrome(&s_filter);
                        app_screen_show_toast("正在保存", "请在手机查看");
                        s_toast_until_ms = now_ms() + 2600u;
                        PLOGI(TAG, "拍照结果:保存 → 手机导出");
                    } else {
                        // 删除:不等手机回状态。设备自己把静帧清掉、回到待机页；手机收到
                        // discard 后重启相机（或清空导入图）再发 mode/ph 的新状态。
                        s_filter.has_photo = false;
                        s_filter.live = true;
                        s_filter.idle = false;
                        app_screen_show_standby(&s_info, s_status.connected);
                        status_refresh_locked();
                        app_screen_draw_chrome(&s_filter);
                        PLOGI(TAG, "拍照结果:删除(设备侧已清静帧)");
                    }
                    screen_unlock();
                    break;
                }
                default:
                    break;
            }
            return;
        }

        switch (btn) {
            case BSP_BTN_UP: send_lut_action("prev"); break;
            case BSP_BTN_DOWN: send_lut_action("next"); break;
            case BSP_BTN_OK: {
                screen_lock();
                const bool live = s_filter.active && s_filter.live;
                const bool photo = s_filter.active && s_filter.has_photo;
                screen_unlock();
                if (live) {
                    // 快门反馈:先压黑取景区一帧(下一批条带自然铺回),边码 + 过片计数。
                    // 24 张一卷拍满后从 01 重新走，不再用长按 OK 的"装片"占住设置入口。
                    if (!send_capture_action()) {  // 第一次 OK:快门
                        PLOGW(TAG, "快门控制发送失败，不推进过片计数");
                        break;
                    }
                    app_shutter_sound_play(); // 仅真正触发拍照时响；非阻塞投递，不在按键回调里写 PCM
                    screen_lock();
                    app_screen_flash();
                    screen_unlock();
                    if (s_frame_no >= ROLL_FRAMES) s_frame_no = 0;
                    s_frame_no++;
                    s_filter.frame_no = s_frame_no;
                    screen_lock();
                    app_screen_draw_caption(&s_filter);
                    screen_unlock();
                } else if (photo) {
                    // 第二次 OK:打开"保存/删除"浮层;UP/DOWN 选,再按 OK 确认。
                    screen_lock();
                    s_confirm_open = true;
                    s_confirm_choice = 0;
                    s_confirm_photo_id = s_filter.photo_id;
                    app_screen_draw_confirm(s_confirm_choice, &s_filter);
                    screen_unlock();
                }
                // 待机/没有静帧时 OK 什么都不做：此时没有可保存/删除的画面。
                break;
            }
            default: break;
        }
        return;
    }

    switch (btn) {
        case BSP_BTN_OK: {
            // 投屏区 <-> 开机信息页。信息页要能读令牌,所以整页重画。
            s_showing_info = !s_showing_info;
            screen_lock();
            if (s_showing_info) {
                app_screen_show_boot(&s_info);
            } else {
                // 回投屏区:先清黑再画状态栏,等手机的条带重新铺满(信息页的字不会残留)。
                (void)render_panel_clear(RENDER_BLACK);
                status_refresh_locked();
            }
            screen_unlock();
            break;
        }
        case BSP_BTN_UP: {
            // 强制重画信息页:手机随时可能把页面吃掉,这一键是"我要再看一眼"。
            s_showing_info = true;
            screen_lock();
            app_screen_show_boot(&s_info);
            screen_unlock();
            break;
        }
        case BSP_BTN_DOWN: {
            static const uint8_t steps[BACKLIGHT_STEPS] = {25, 50, 100};
            s_backlight_step = (uint8_t)((s_backlight_step + 1u) % BACKLIGHT_STEPS);
            s_backlight_pct = steps[s_backlight_step];
            s_backlight_applied = s_backlight_pct;
            screen_lock();
            (void)render_panel_backlight(s_backlight_pct);
            screen_unlock();
            break;
        }
        default:
            break;
    }
}

// ---------------------------------------------------------------------------
// 休眠
// ---------------------------------------------------------------------------

void app_backscreen_sleep_now(void) {
    if (s_sleeping) return;
    s_sleeping = true;
    PLOGI(TAG, "开始休眠收尾");
    settings_notify_web(false);
    settings_marquee_stop();
    app_shutter_sound_prepare_deep_sleep();

    // 1) 先停链路:link_stop 内部会给对端发 bye("shutdown"),手机那头能立刻知道。
    link_stop();
    s_started = false;

    // 2) 屏:清黑并灭背光,避免休眠期间留残影。拿一次屏锁,别和正在进行的绘制抢面板。
    screen_lock();
    app_screen_clear(RENDER_BLACK);
    (void)render_panel_backlight(0);
    screen_unlock();
    s_backlight_applied = 0;

    // 3) 电量轮询停掉,再让电量计自己进低功耗。
    power_batt_stop();

    // 4) 停 tick。句柄不删:马上就重启/深睡了,删了反而多一次内存操作。
    if (s_tick != NULL) {
        (void)esp_timer_stop(s_tick);
        s_tick = NULL;
    }

    (void)bsp_battery_sleep();

    // 5) 按键准备:回填脚电平。调用之后按键就用不了了,必须紧接着睡下去。
    //    level = 1 表示"已松开",只有在松开的状态下才能用低电平唤醒 —— 否则入睡
    //    瞬间条件就成立,设备会立刻醒,白耗一轮电。
    int level = 0;
    const esp_err_t btn_err = bsp_button_prepare_deep_sleep(&level);
    bool armed_by_key = false;
    if (btn_err == ESP_OK && level != 0) {
        // ESP32-C3 没有 EXT1 唤醒源,深睡唤醒只能用 GPIO0~5 这一组深度睡眠 GPIO。
        // UP/DOWN/OK 三键共用 GPIO0 的 ADC 分压,松开时被上拉到高,按下拉低 ——
        // 所以"低电平唤醒"正好等于"按任意键"。
        const uint64_t mask = 1ULL << BSP_BTN_GPIO;
        if (esp_deep_sleep_enable_gpio_wakeup(mask, ESP_GPIO_WAKEUP_GPIO_LOW) == ESP_OK) {
            armed_by_key = true;
        }
    }
    if (!armed_by_key) {
        // 拿不到电平 / 按键还按着 / 这个脚不能做 GPIO 唤醒:退回 30 s 定时唤醒,
        // 醒来跑一遍 app_main 看见状态栏就再睡,保证不会"睡死"到必须抠电池。
        (void)esp_sleep_enable_timer_wakeup(WAKE_TIMER_US);
    }

    // 6) 显示面板本身也进低功耗(必须在最后一次绘制之后)。
    (void)bsp_display_prepare_deep_sleep();

    PLOGI(TAG, "进入 deep sleep,唤醒源: %s", armed_by_key ? "按键(GPIO0 低电平)" : "30 s 定时器");
    esp_deep_sleep_start();
}
