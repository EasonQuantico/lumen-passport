// components/render/src/render_panel.c
// 唯一接触 esp_lcd 的渲染文件:把一条条带像素推到 ST7789P3,顺带做四角圆角遮罩。
//
// 缓冲策略:只有一块 240x20 的静态 scratch(9,600 B)。整屏 240x320x2 = 150 KB 放不进
// ESP32-C3 的内部 RAM(无 PSRAM),所以任何"整屏"操作都拆成 16 个 20 行条带。
//
// 字节序:RENDER_PANEL_BYTE_SWAP 为 1(默认)时,推屏前把每个像素的高低字节换一下。
// esp_lcd 的 SPI 面板驱动按 SPI 字节序把缓冲原样发出去,而 ST7789 期望像素是
// 高字节在前(大端);主机侧 uint16_t 是小端,所以要先 swap。swap 需要写目标缓冲,
// 因此开 swap 时一律走 scratch 拷贝路径,不能零拷贝直推调用方的数据。
//
// 线程安全:scratch 只有一块,push_* 必须串行。用一把互斥锁保护"拷入 scratch →
// 遮罩 → 推屏"整段,锁不参与 ISR。
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#include "esp_err.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_types.h"

#include "bsp_display.h"
#include "plog.h"
#include "render.h"
#include "render_panel.h"

#define RP_TAG "render_panel"

#define RP_W RENDER_PANEL_W                       /* 240 */
#define RP_H RENDER_PANEL_H                       /* 320 */
#define RP_ROWS RENDER_PANEL_SCRATCH_ROWS         /* 20 */
#define RP_BAND_PX ((size_t)RP_W * (size_t)RP_ROWS)

// 静态 scratch:240*20*2 = 9,600 B。不用 malloc,热路径上没有任何分配。
static uint16_t s_scratch[RP_BAND_PX];

static SemaphoreHandle_t s_lock = NULL;
// SPI 颜色传输是 DMA + 完成中断,esp_lcd_panel_draw_bitmap() 返回时数据还没发完。
// scratch 只有一块,必须等完成回调后才能换字节/复用,否则会出现条纹、重影和颜色错位。
static SemaphoreHandle_t s_flush_done = NULL;
static bool s_ready = false;
static uint32_t s_push_count = 0;
static uint32_t s_mask_copy_count = 0;
static uint32_t s_fail_count = 0;  // 只用来"第一次失败时打一条日志",避免每帧刷屏
static uint32_t s_lock_timeout_count = 0;  // 同上,锁等待超时只在首次记一条

// ---------------------------------------------------------------------------
// 小工具
// ---------------------------------------------------------------------------
#if RENDER_PANEL_BYTE_SWAP
static inline uint16_t rp_swap16(uint16_t v)
{
    return (uint16_t)((uint16_t)(v << 8) | (uint16_t)(v >> 8));
}
#endif

// RGB565 小端字节流 -> 像素值。显式按字节组装,不依赖主机端对齐,
// 也避免把 const uint8_t* 强转成 uint16_t* 带来的未对齐访问。
static inline uint16_t rp_read_le16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

#if RENDER_PANEL_BYTE_SWAP
static void rp_swap_range(uint16_t *px, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        px[i] = rp_swap16(px[i]);
    }
}
#endif

// 颜色传输完成中断。只释放一个二值信号量,不做绘制/日志。
static bool IRAM_ATTR rp_color_trans_done(esp_lcd_panel_io_handle_t io,
                                          esp_lcd_panel_io_event_data_t *edata, void *user_ctx)
{
    (void)io;
    (void)edata;
    BaseType_t high_task_woken = pdFALSE;
    xSemaphoreGiveFromISR((SemaphoreHandle_t)user_ctx, &high_task_woken);
    return high_task_woken == pdTRUE;
}

// 有界等待 1 s:面板推送本身最长 200 ms,DMA 卡住时也不能让上层(帧回调 /
// 信息页定时器)永久挂死。等不到就放弃这一帧,由调用方保证"丢帧不丢状态"。
static bool rp_lock(void)
{
    if (s_lock == NULL) {
        return false;
    }
    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(1000)) != pdTRUE) {
        if (s_lock_timeout_count++ == 0u) {
            PLOGW(RP_TAG, "推送锁等待超时,跳过本次刷新");
        }
        return false;
    }
    return true;
}

static void rp_unlock(void)
{
    if (s_lock != NULL) {
        (void)xSemaphoreGive(s_lock);
    }
}

// 条带是否压在顶部 0..29 或底部 290..319 的圆角带上(屏幕坐标)。
static bool rp_band_touches_corner(int y0, int rows)
{
    return (y0 < RENDER_RADIUS) || ((y0 + rows) > (RP_H - RENDER_RADIUS));
}

// 真正的推屏动作(调用方必须已持锁,且参数已校验)。buf 为 w 步长紧密排布。
static esp_err_t rp_draw_region(const uint16_t *buf, int x0, int y0, int w, int rows)
{
    esp_lcd_panel_handle_t panel = bsp_display_panel();
    if (panel == NULL) {
        if (s_fail_count++ == 0u) {
            PLOGW(RP_TAG, "面板句柄为空,推送被跳过");
        }
        return ESP_ERR_INVALID_STATE;
    }

    // 清掉可能残留的完成信号,保证下面等到的是本次传输。
    (void)xSemaphoreTake(s_flush_done, 0);

    esp_err_t err = esp_lcd_panel_draw_bitmap(panel, x0, y0, x0 + w, y0 + rows, buf);
    if (err != ESP_OK) {
        if (s_fail_count++ == 0u) {
            PLOGW(RP_TAG, "draw_bitmap 失败: %s", esp_err_to_name(err));
        }
        return err;
    }

    // draw_bitmap() 只把事务挂到 SPI 队列;必须等 DMA/ISR 真正读完 buf 再返回,
    // 否则调用方会立刻改 scratch(swap 回主机字节序),屏上就是花屏/重影。
    if (xSemaphoreTake(s_flush_done, pdMS_TO_TICKS(200)) != pdTRUE) {
        if (s_fail_count++ == 0u) {
            PLOGW(RP_TAG, "等待颜色传输完成超时(y0=%d, rows=%d)", y0, rows);
        }
        return ESP_ERR_TIMEOUT;
    }

    s_push_count++;
    return ESP_OK;
}

// 把 scratch 前 w*rows 像素推到 (x0, y0)(调用方已持锁、参数已校验、遮罩已做)。
// scratch 对外始终是主机字节序:swap 只在这一小段内临时存在,推完立刻换回。
// 这样 app_screen 反复"往 scratch 画一部分 → 推"时,不会读到被换过字节的像素。
static esp_err_t rp_draw_scratch_locked(int x0, int y0, int w, int rows)
{
#if RENDER_PANEL_BYTE_SWAP
    const size_t n = (size_t)w * (size_t)rows;
    rp_swap_range(s_scratch, n);
    esp_err_t err = rp_draw_region(s_scratch, x0, y0, w, rows);
    rp_swap_range(s_scratch, n);  // 换回主机字节序
    return err;
#else
    return rp_draw_region(s_scratch, x0, y0, w, rows);
#endif
}

// 把 scratch 前 rows 行推屏(调用方已持锁),需要时先遮圆角。
static esp_err_t rp_push_scratch_locked(int y0, int rows)
{
    if (rp_band_touches_corner(y0, rows)) {
        (void)render_mask_corners_at(s_scratch, RP_W, rows, 0, y0);
        s_mask_copy_count++;
    }
    return rp_draw_scratch_locked(0, y0, RP_W, rows);
}

// 协议条带直推(调用方已持锁)。
static esp_err_t rp_push_band_locked(const uint8_t *payload, int y0, int rows)
{
    const bool corner = rp_band_touches_corner(y0, rows);
    const size_t n = (size_t)RP_W * (size_t)rows;

#if !RENDER_PANEL_BYTE_SWAP
    // 不开 swap 时,中间条带零拷贝直推。顺带要求 2 字节对齐:RISC-V 上通过
    // uint16_t* 读未对齐地址会异常,调用方缓冲不保证对齐时退回复制路径。
    if (!corner && (((uintptr_t)payload & 1u) == 0u)) {
        return rp_draw_region((const uint16_t *)(const void *)payload, 0, y0, RP_W, rows);
    }
#endif

    // 小端字节流 -> scratch(主机字节序);字节交换只在推屏那一刻做。
    for (size_t i = 0; i < n; i++) {
        s_scratch[i] = rp_read_le16(payload + i * 2u);
    }

    // 遮罩写在拷贝后的像素上(圆外一律纯黑),对 swap 与否都不受影响:
    // RENDER_BLACK 是 0x0000,换字节后仍是 0x0000。
    if (corner) {
        (void)render_mask_corners(s_scratch, RP_W, rows, y0);
        // 只有"为了遮罩"才额外多出一次拷贝时计数;swap=1 时拷贝本来就要做,不重复计。
        s_mask_copy_count++;
    }

    return rp_draw_scratch_locked(0, y0, RP_W, rows);
}

// ---------------------------------------------------------------------------
// 对外接口
// ---------------------------------------------------------------------------
esp_err_t render_panel_init(void)
{
    if (s_ready) {
        return ESP_OK;  // 幂等:第二次调用什么也不做
    }

    // bsp_display_init() 自身可重复调用、失败可重试,这里仍放在最前面,
    // 保证"没有 BSP 就没有面板句柄"这个前置条件成立。
    esp_err_t err = bsp_display_init();
    if (err != ESP_OK) {
        PLOGE(RP_TAG, "bsp_display_init 失败: %s", esp_err_to_name(err));
        return err;
    }

    if (s_lock == NULL) {
        s_lock = xSemaphoreCreateMutex();
        if (s_lock == NULL) {
            PLOGE(RP_TAG, "互斥锁创建失败");
            return ESP_ERR_NO_MEM;
        }
    }
    if (s_flush_done == NULL) {
        s_flush_done = xSemaphoreCreateBinary();
        if (s_flush_done == NULL) {
            PLOGE(RP_TAG, "颜色传输完成信号量创建失败");
            return ESP_ERR_NO_MEM;
        }
        const esp_lcd_panel_io_callbacks_t cbs = {
            .on_color_trans_done = rp_color_trans_done,
        };
        const esp_err_t cb_err =
            esp_lcd_panel_io_register_event_callbacks(bsp_display_io(), &cbs, s_flush_done);
        if (cb_err != ESP_OK) {
            PLOGE(RP_TAG, "注册颜色传输完成回调失败: %s", esp_err_to_name(cb_err));
            return cb_err;
        }
    }

    if (bsp_display_panel() == NULL) {
        PLOGE(RP_TAG, "面板句柄为空,显示未就绪");
        return ESP_ERR_INVALID_STATE;
    }

    (void)render_panel_backlight(100);

    err = render_panel_clear(RENDER_BLACK);  // 上电内容未知,先给一块纯黑
    if (err != ESP_OK) {
        PLOGW(RP_TAG, "清屏失败: %s", esp_err_to_name(err));
    }

    s_ready = true;
    PLOGI(RP_TAG, "面板就绪: %dx%d,scratch %d 行 / %u 字节,swap=%d", RP_W, RP_H, RP_ROWS,
          (unsigned)sizeof(s_scratch), (int)RENDER_PANEL_BYTE_SWAP);
    return ESP_OK;
}

uint16_t *render_panel_scratch(void)
{
    return s_scratch;
}

int render_panel_scratch_rows(void)
{
    return RP_ROWS;
}

esp_err_t render_panel_push_scratch(int y0, int rows)
{
    if (rows < 1 || rows > RP_ROWS || y0 < 0 || y0 >= RP_H || (y0 + rows) > RP_H) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!rp_lock()) {
        return ESP_ERR_INVALID_STATE;  // 未 init
    }
    esp_err_t err = rp_push_scratch_locked(y0, rows);
    rp_unlock();
    return err;
}

esp_err_t render_panel_push_band(const uint8_t *payload, int y0, int rows)
{
    if (payload == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (rows < 1 || rows > RP_ROWS || y0 < 0 || y0 >= RP_H || (y0 + rows) > RP_H) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!rp_lock()) {
        return ESP_ERR_INVALID_STATE;
    }
    esp_err_t err = rp_push_band_locked(payload, y0, rows);
    rp_unlock();
    return err;
}

esp_err_t render_panel_push_scratch_rect(int x0, int y0, int w, int rows)
{
    if (w < 1 || w > RP_W || x0 < 0 || (x0 + w) > RP_W) {
        return ESP_ERR_INVALID_ARG;
    }
    if (rows < 1 || rows > RP_ROWS || y0 < 0 || y0 >= RP_H || (y0 + rows) > RP_H) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!rp_lock()) {
        return ESP_ERR_INVALID_STATE;
    }
    // 压到左右圆角带时按 x0 精确遮罩:信息列(180..239)只碰右边两个角。
    if ((y0 < RENDER_RADIUS) || ((y0 + rows) > (RP_H - RENDER_RADIUS))) {
        if (render_mask_corners_at(s_scratch, w, rows, x0, y0)) {
            s_mask_copy_count++;
        }
    }
    const esp_err_t err = rp_draw_scratch_locked(x0, y0, w, rows);
    rp_unlock();
    return err;
}

esp_err_t render_panel_push_view(const uint8_t *payload, int y0, int rows)
{
    if (payload == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    // 允许任意 ≤ 取景面高度的条带:手机端把 240 行拆成 6 条 40 行的"大条带",
    // 每条一次 TLS 记录(14.4 KB)，比更细的条带少一半记录数。scratch 只有
    // 240x20(4800 px),所以下面按 RP_ROWS 分块推行,不能整块拷进去。
    if (rows < 1 || rows > RENDER_VIEW_H) {
        return ESP_ERR_INVALID_ARG;
    }
    if (y0 < RENDER_VIEW_Y || (y0 + rows) > RENDER_VIEW_BOTTOM) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!rp_lock()) {
        return ESP_ERR_INVALID_STATE;
    }

    esp_err_t err = ESP_OK;
    for (int done = 0; done < rows; done += RP_ROWS) {
        const int chunk_rows = ((rows - done) > RP_ROWS) ? RP_ROWS : (rows - done);
        const int chunk_y0 = y0 + done;
        const uint8_t *src = payload + (size_t)done * (size_t)RENDER_VIEW_W * 2u;
        // 180 列小端字节流 -> scratch(主机字节序),再按 180 步长推这一块。
        const size_t n = (size_t)RENDER_VIEW_W * (size_t)chunk_rows;
        for (size_t i = 0; i < n; i++) {
            s_scratch[i] = rp_read_le16(src + i * 2u);
        }
        // 预览面贴左边缘:只可能压到左上/左下圆角,右圆角离得很远。
        if ((chunk_y0 < RENDER_RADIUS) || ((chunk_y0 + chunk_rows) > (RP_H - RENDER_RADIUS))) {
            (void)render_mask_corners_at(s_scratch, RENDER_VIEW_W, chunk_rows, 0, chunk_y0);
            s_mask_copy_count++;
        }
        err = rp_draw_scratch_locked(0, chunk_y0, RENDER_VIEW_W, chunk_rows);
        if (err != ESP_OK) {
            break;
        }
    }
    rp_unlock();
    return err;
}

esp_err_t render_panel_clear(uint16_t color)
{
    if (!rp_lock()) {
        return ESP_ERR_INVALID_STATE;
    }

    // 320 / 20 = 16 条带,正好整除;仍按通用写法处理最后一条不满的情况。
    for (int y0 = 0; y0 < RP_H; y0 += RP_ROWS) {
        const int rows = ((RP_H - y0) > RP_ROWS) ? RP_ROWS : (RP_H - y0);
        const size_t n = (size_t)RP_W * (size_t)rows;
        for (size_t i = 0; i < n; i++) {
            s_scratch[i] = color;
        }
        esp_err_t err = rp_push_scratch_locked(y0, rows);
        if (err != ESP_OK) {
            rp_unlock();
            return err;
        }
    }

    rp_unlock();
    // 清屏只负责像素，不碰背光。以前这里顺手把背光拉到 100%，低电/闲置降亮后
    // 任何一次页面重绘都会把背光重新点亮，而 s_backlight_applied 仍以为是 0/25%。
    return ESP_OK;
}

esp_err_t render_panel_backlight(uint8_t percent)
{
    if (percent > 100u) {
        percent = 100u;
    }
    bsp_display_backlight(percent);  // BSP 侧直接改 LEDC 占空比,没有返回值可查
    return ESP_OK;
}

uint32_t render_panel_push_count(void)
{
    return s_push_count;
}

uint32_t render_panel_mask_copy_count(void)
{
    return s_mask_copy_count;
}
