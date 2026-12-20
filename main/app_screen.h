// main/app_screen.h
// 设备自己拥有的画面:开机信息页、等待连接页、取景待机页、错误页、顶部状态栏。
// 全部用 render_panel_scratch() 一块 240x20 缓冲逐条带绘制,不分配整屏缓冲。
//
// 屏幕从这一版起是"复古相机取景器"的版式:左上 180x240(3:4)取景面归手机,
// 右侧 60x240 信息列、底部 240x20 胶卷边码带和 240x40 提示带归设备,状态栏 240x20 也归设备。
// 任何一块区域只由一方写,绘制时用 render_panel_push_scratch_rect() 精确到区,
// 不允许再"整条 240 宽推一遍"——那会把相邻区域冲掉,屏上就是两块内容互相压。
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"
#include "app_lut_store.h"

typedef struct {
    const char *ap_ssid;
    const char *ap_pass;
    const char *ip;
    const char *token;
    const char *fw_ver;
    const char *device_id;
    uint16_t port;
    bool https;
    bool ble_ready;
} app_boot_info_t;

// 设备侧滤镜状态。active=false 表示手机还没同步过。
typedef struct {
    bool active;         // 手机已同步过滤镜状态
    bool live;           // true=实时取景;false=已拍照/图片,正在选滤镜
    bool idle;           // 手机开着页面但没在取景(关了相机):设备回到待机页
    bool original;       // 正在看原片(对比)
    bool has_photo;      // 手机上有一张可对比的静帧(拍照/导入);false 时 OK 没有"对比"语义
    uint16_t photo_id;   // 手机端静帧代号:换图后确认浮层自动失效，迟到 save 不会存错图
    uint16_t index;      // 0-based
    uint16_t count;      // 滤镜总数
    uint8_t strength;    // 滤镜强度 0..100(手机端滑块),信息列画成一条短进度条
    char name[20];       // 手机同步的滤镜名(UTF-8,已按字形裁剪);空串 = 只显示序号
    char stock[12];      // 胶卷名(手机按 LUT 的 film 字段同步,可打印 ASCII);空串 = 不显示
    uint16_t frame_no;   // 过片计数:本次上电后拍下的张数(边码右侧 NNA 的 NN)
} app_filter_state_t;

typedef struct {
    bool connected;      // 有客户端
    bool streaming;      // 最近 1 s 内有帧
    bool ble_ready;
    bool needs_charge;   // 低电
    uint32_t fps;
    uint32_t dropped;
    uint32_t seq_last;
    int battery_pct;     // -1 = 未知
    int rssi_dbm;        // 0 = 未知
    bool page_stale;     // 手机页面版本比固件期望的旧:状态栏给一个 UPD 提示
} app_status_t;

void app_screen_init(void);

// 开机信息页:屏上必须能读到 AP 名/密码/令牌,否则用户没法连。
void app_screen_show_boot(const app_boot_info_t *info);

// 等待连接页:同开机页(手机没连上时,AP 与网址要一直摆在用户眼前)。
void app_screen_show_waiting(const app_boot_info_t *info);

// 取景待机页:手机已连上但没送画面(没开相机/刚关掉相机)。屏上给出取景框与
// "在手机上开启相机"的提示,右侧信息列继续显示已选好的滤镜。
void app_screen_show_standby(const app_boot_info_t *info, bool phone_connected);

// 错误页:标题 + 两行细节 + 一句怎么办。
void app_screen_show_error(const char *title, const char *detail, const char *hint);

// 快门反馈:把 3:4 取景面瞬间压黑一帧(下一张条带自然把它铺回来)。
void app_screen_flash(void);

// 顶部 0..19 行状态栏:LUMEN 字标、链路色块、REC/STBY、帧率、电量。
void app_screen_draw_status(const app_status_t *st);

// 右侧信息列 x=180..239 / y=20..259:胶卷暗盒标签式的滤镜名(竖排)、序号、
// 强度条、模式与按键提示。手机只写左侧 180x240 的 3:4 取景面,这一列永远归设备。
void app_screen_draw_info(const app_filter_state_t *st);

// 底部胶卷边码 x=0..161 / y=308..319:片基标识、LIVE/STILL/STBY、画幅、帧号。
void app_screen_draw_caption(const app_filter_state_t *st);

// 信息列 + 边码一起重绘。手机改滤镜/进出取景/换模式时调用,保证两块区域同一帧生效。
void app_screen_draw_chrome(const app_filter_state_t *st);

// 拍照确认浮层:盖住取景面下三分之一。choice bit0 = 0 保存 / 1 删除。
void app_screen_draw_confirm(uint8_t choice, const app_filter_state_t *st);

// 一次性提示卡（保存结论等）：两行文字，压回取景面中部。
void app_screen_show_toast(const char *title, const char *detail);

// 硬件设置页一次可显示的 LUT 目录行数。选择可越过这 6 行，目录自动滚动。
#define APP_SETTINGS_LUT_ROWS 6

// 构图辅助线位掩码（与 Web 协议一致）。0 表示全部关闭。
#define APP_GUIDE_THIRDS 0x01u
#define APP_GUIDE_CENTER 0x02u
#define APP_GUIDE_MI 0x04u
#define APP_GUIDE_MASK 0x07u
#define APP_GUIDE_COUNT 3

// 显示固定为物理竖屏 240x320：取景条带和设备 UI 共用同一逻辑坐标，不提供应用层旋转。

// 构图辅助线配色：奶油色细线 + 琥珀色中心框；逐像素与底图混合，不改手机帧缓冲。
#define APP_GUIDE_CREAM_RGB565 0xEF19u
#define APP_GUIDE_AMBER_RGB565 0xD4A9u

static inline bool app_guides_mask_valid(int guides) {
    return guides >= 0 && guides <= (int)APP_GUIDE_MASK;
}

// JSON 数字必须是范围内的整数值；NaN/Inf/小数/字符串（调用方先检查 cJSON 类型）都拒绝。
static inline bool app_prefs_decode_int(double value, int min_value, int max_value, int *out) {
    if (!(value >= (double)min_value && value <= (double)max_value)) return false;
    const int decoded = (int)value;
    if ((double)decoded != value) return false;
    *out = decoded;
    return true;
}

// 取景面构图线的几何命中与混合。坐标是 180x240 手机帧坐标（不含 y=20 布局偏移）。
// 对应 Web SVG viewBox 0 0 100 100：九宫格 33.333/66.667%、中心框 25..75%、
// 米字线为两条中线加两条对角线。仅在像素中心落在描边范围内时点亮，一像素宽。
static inline uint8_t app_guides_pixel_alpha(uint8_t guides, int x, int y) {
    guides &= (uint8_t)APP_GUIDE_MASK;
    if (guides == 0u || x < 0 || x >= 180 || y < 0 || y >= 240) return 0u;

    if ((guides & APP_GUIDE_CENTER) != 0u &&
        x >= 45 && x <= 134 && y >= 60 && y <= 179 &&
        (x == 45 || x == 134 || y == 60 || y == 179)) {
        return 112u;  // 中心框琥珀色，略实一档
    }
    if ((guides & APP_GUIDE_THIRDS) != 0u &&
        (x == 60 || x == 120 || y == 80 || y == 160)) {
        return 96u;
    }
    if ((guides & APP_GUIDE_MI) != 0u) {
        if (x == 90 || y == 120) return 80u;
        // 像素中心 (x+0.5,y+0.5) 到两条对角线的距离，1 像素容差。
        int d1 = 4 * (2 * x + 1) - 3 * (2 * y + 1);
        int d2 = 4 * (2 * x + 1) + 3 * (2 * y + 1) - 1440;
        if (d1 < 0) d1 = -d1;
        if (d2 < 0) d2 = -d2;
        if (d1 <= 5 || d2 <= 5) return 80u;
    }
    return 0u;
}

static inline uint16_t app_guides_pixel_color(uint8_t guides, int x, int y) {
    if ((guides & APP_GUIDE_CENTER) != 0u &&
        x >= 45 && x <= 134 && y >= 60 && y <= 179 &&
        (x == 45 || x == 134 || y == 60 || y == 179)) {
        return APP_GUIDE_AMBER_RGB565;
    }
    return APP_GUIDE_CREAM_RGB565;
}

static inline uint16_t app_guides_blend_rgb565(uint16_t under, uint16_t overlay, uint8_t alpha) {
    if (alpha == 0u) return under;
    const unsigned a = alpha;
    const unsigned r = ((((under >> 11) & 0x1Fu) * (256u - a) +
                         ((overlay >> 11) & 0x1Fu) * a + 128u) >> 8);
    const unsigned g = ((((under >> 5) & 0x3Fu) * (256u - a) +
                         ((overlay >> 5) & 0x3Fu) * a + 128u) >> 8);
    const unsigned b = (((under & 0x1Fu) * (256u - a) +
                         (overlay & 0x1Fu) * a + 128u) >> 8);
    return (uint16_t)(((r > 31u ? 31u : r) << 11) |
                      ((g > 63u ? 63u : g) << 5) |
                      (b > 31u ? 31u : b));
}

// 硬件设置菜单：根页四个入口（滤镜目录/构图辅助线/快门声音/系统信息），
// 子页以显式“返回”行收尾，三个按键即可进出并保留长按 OK 休眠。
typedef enum {
    APP_SETTINGS_PAGE_ROOT = 0,
    APP_SETTINGS_PAGE_FILTERS,
    APP_SETTINGS_PAGE_GUIDES,
    APP_SETTINGS_PAGE_SYSTEM,
    APP_SETTINGS_PAGE_COUNT
} app_settings_page_t;

#define APP_SETTINGS_ROOT_ROWS 5
#define APP_SETTINGS_ROOT_FILTERS 0
#define APP_SETTINGS_ROOT_GUIDES 1
#define APP_SETTINGS_ROOT_SOUND 2
#define APP_SETTINGS_ROOT_SYSTEM 3
#define APP_SETTINGS_ROOT_BACK 4

#define APP_SETTINGS_GUIDE_ROWS 4
#define APP_SETTINGS_SYSTEM_ROWS 1

// 滤镜页固定行：五张只读内置底片；其后才是本地 LUT，末尾追加“返回”行。
#define APP_SETTINGS_BUILTIN_ROWS 5
#define APP_SETTINGS_STORED_BASE APP_SETTINGS_BUILTIN_ROWS
typedef struct { const char *name; uint8_t grid; } app_settings_builtin_t;
static inline const app_settings_builtin_t *app_settings_builtin_at(int row) {
    static const app_settings_builtin_t rows[APP_SETTINGS_BUILTIN_ROWS] = {
        {"原片", 0u}, {"烟燧", 33u}, {"暖砂", 17u}, {"青岚", 17u}, {"银盐", 17u},
    };
    return (row >= 0 && row < APP_SETTINGS_BUILTIN_ROWS) ? &rows[row] : NULL;
}
static inline int app_settings_lut_count(int stored_count) {
    return APP_SETTINGS_STORED_BASE + (stored_count > 0 ? stored_count : 0);
}
static inline int app_settings_row_count(int stored_count) {
    return app_settings_lut_count(stored_count) + 1;  // 末尾“返回”
}
static inline bool app_settings_row_is_stored(int row, int stored_count) {
    return row >= APP_SETTINGS_STORED_BASE && row < app_settings_lut_count(stored_count);
}
static inline bool app_settings_row_is_back(int row, int stored_count) {
    return row == app_settings_lut_count(stored_count);
}
static inline int app_settings_stored_index(int row) {
    return row >= APP_SETTINGS_STORED_BASE ? row - APP_SETTINGS_STORED_BASE : -1;
}

static inline int app_settings_page_rows(int page, int stored_count) {
    switch ((app_settings_page_t)page) {
    case APP_SETTINGS_PAGE_ROOT: return APP_SETTINGS_ROOT_ROWS;
    case APP_SETTINGS_PAGE_FILTERS: return app_settings_row_count(stored_count);
    case APP_SETTINGS_PAGE_GUIDES: return APP_SETTINGS_GUIDE_ROWS;
    case APP_SETTINGS_PAGE_SYSTEM: return APP_SETTINGS_SYSTEM_ROWS;
    default: return 0;
    }
}

// 在辅助线子页对第 row 行（0=九宫格,1=中心框,2=米字线）按 OK：翻转对应位。
static inline uint8_t app_settings_toggle_guide(uint8_t guides, int row) {
    if (row < 0 || row >= APP_GUIDE_COUNT) return (uint8_t)(guides & APP_GUIDE_MASK);
    return (uint8_t)((guides ^ (uint8_t)(1u << row)) & APP_GUIDE_MASK);
}

// Pure hardware-settings list state: next selection wraps across every stored
// record; first is normalized so the selected row is always in the six-row window.
static inline int app_settings_move_index(int selected, int delta, int count) {
    if (count <= 0) return -1;
    if (selected < 0 || selected >= count) return (delta < 0) ? count - 1 : 0;
    int next = selected + ((delta < 0) ? -1 : ((delta > 0) ? 1 : 0));
    if (next < 0) next = count - 1;
    if (next >= count) next = 0;
    return next;
}

static inline int app_settings_scroll_first(int selected, int first, int count) {
    if (count <= 0) return 0;
    if (selected < 0) selected = 0;
    if (selected >= count) selected = count - 1;
    if (first < 0) first = 0;
    if (selected < first) first = selected;
    if (selected >= first + APP_SETTINGS_LUT_ROWS) first = selected - APP_SETTINGS_LUT_ROWS + 1;
    const int max_first = (count > APP_SETTINGS_LUT_ROWS) ? count - APP_SETTINGS_LUT_ROWS : 0;
    if (first > max_first) first = max_first;
    return first;
}

// Row-clipped marquee timing for the selected LUT name.  Pure helpers keep the
// animation testable on the host and use integer millisecond arithmetic.
#define APP_SETTINGS_MARQUEE_FPS 8
#define APP_SETTINGS_MARQUEE_HOLD_MS 900u
#define APP_SETTINGS_MARQUEE_SPEED_PX_S 32u
#define APP_SETTINGS_MARQUEE_GAP_PX 24u

static inline uint32_t app_settings_marquee_offset(int text_px, int avail_px, uint32_t elapsed_ms) {
    if (text_px <= 0 || avail_px < 0 || text_px <= avail_px) return 0u;
    const uint32_t cycle_px = (uint32_t)text_px + APP_SETTINGS_MARQUEE_GAP_PX;
    const uint32_t travel_ms = (cycle_px * 1000u + APP_SETTINGS_MARQUEE_SPEED_PX_S - 1u) /
                               APP_SETTINGS_MARQUEE_SPEED_PX_S;
    const uint32_t period_ms = APP_SETTINGS_MARQUEE_HOLD_MS + travel_ms;
    uint32_t phase = elapsed_ms % period_ms;
    if (phase < APP_SETTINGS_MARQUEE_HOLD_MS) return 0u;
    phase -= APP_SETTINGS_MARQUEE_HOLD_MS;
    const uint32_t off = (phase * APP_SETTINGS_MARQUEE_SPEED_PX_S) / 1000u;
    return (off >= cycle_px) ? 0u : off;
}

typedef struct {
    const app_boot_info_t *boot;
    const app_status_t *status;
    const char *soc;         // 例如 "ESP32-C3"
    const char *flash_size;  // 例如 "8MB"
    uint32_t heap_kb;
    uint8_t page;            // app_settings_page_t
    uint8_t guides;          // APP_GUIDE_* 位掩码
    int lut_count;
    int lut_stored_count;    // 仅已落盘的 LUT 数
    int lut_capacity;
    int lut_first;           // 第一行的记录序号（0-based）
    const lut_meta_t *luts;  // 指向 lut_shown 条元信息
    int lut_shown;
    int lut_selected;        // 当前页选中行（滤镜页为含“返回”的绝对行号）；空页为 -1
    int lut_marquee_px;      // 选中名称的横向滚动偏移（仅溢出时非 0）
    bool lut_delete_confirm; // 显示删除确认（仍保留硬件信息）
    uint8_t lut_delete_choice; // 0 = 取消, 1 = 删除
    bool shutter_sound_on;
    const char *lut_notice;  // 可选的反馈文案（删除失败等）；NULL 表示无
} app_settings_view_t;

// 硬件设置：按当前页绘制根菜单/滤镜目录/构图辅助线/系统信息。
void app_screen_show_settings(const app_settings_view_t *view);

// 只重绘选中的 LUT 行，用于纵向滚动弹幕的定时刷新，不重画整屏/提示区。
void app_screen_redraw_settings_lut(const app_settings_view_t *view);

// 布局测量：动态名称的实际像素宽、给定记录序号/网格下名称可用区域宽。
int app_screen_settings_lut_name_width(const char *name);
int app_screen_settings_lut_name_avail(int record_no, unsigned grid);

// 清屏为某个颜色。
void app_screen_clear(uint16_t color);
