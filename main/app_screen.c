// main/app_screen.c
// 设备自己拥有的画面:开机信息页 / 等待连接页 / 取景待机页 / 错误页,以及取景时的
// 状态栏、右侧信息列、底部胶卷边码、拍照确认浮层。
//
// 画法约束(见 render_panel.h):可用的绘制缓冲只有 render_panel_scratch() 那块
// 240x20 的条带。整屏缓冲要 240*320*2 = 150 KB,本板没有 PSRAM —— 所以这里所有页面
// 都是"取一条带 → 画这块区域 → 只推这块区域",任何时刻只占 9.6 KB。
//
// 版面(复古相机取景器,3:4 取景面):每一块区域只归一方所有,写的时候用
// render_panel_push_scratch_rect() 精确到区,绝不整条 240 宽推一遍 —— 那会把相邻
// 区域一起冲掉,屏上就看得到两块内容互相压。
//
//   y = 0   .. 19    x = 0 .. 239    状态栏(设备):字标/链路/REC/帧率/电量
//   x = 0   .. 179   y = 20 .. 259   3:4 取景面(手机):6 条 × 40 行
//   x = 180 .. 239   y = 20 .. 259   信息列(设备):滤镜名(竖排)/序号/强度/模式/键位
//   x = 0   .. 239   y = 260 .. 279  胶卷边码(设备):片基、模式、胶卷、画幅、帧号
//   x = 0   .. 239   y = 280 .. 319  提示带(设备):两行键位/状态提示,中文放得下
//
// 文字排版规则:一行字必须完整落在一条 20 行条带里,否则会跨带撕裂。中文点阵是
// 16x16,ASCII 是 5x7(scale 放大)。draw_cjk() 会把中文字形相对行框上移
// (16-7*scale)/2 行做基线对齐,所以中文行贴着条带顶端时上部会被切掉 —— put_text()
// 会把落点自动让出这段上移量,让 16 px 行完整落在 20 行条带里。
#include "app_screen.h"

#include <stdio.h>
#include <string.h>

#include "link.h"
#include "plog.h"
#include "power.h"
#include "qrcodegen.h"
#include "render.h"
#include "render_panel.h"

static const char *TAG = "screen";

#define BAND_ROWS RENDER_PANEL_SCRATCH_ROWS          // 一条条带 = 面板 20 行
#define SCREEN_W RENDER_PANEL_W                      // 240
#define LINE_MAX 96                                  // 中英混排一行:48 个全角字符也放得下
#define TEXT_LINE_H 16                               // 中文点阵行高,5x7 文本只有 7 行
#define MAX_PX (SCREEN_W - 8)                        // 居中文本可用宽度,两侧各留 4 px
#define LEFT_PX (SCREEN_W - 18)                      // 左对齐文本(x=10 起)可用宽度

// 取景区与信息列的宽度:取景面 180(3:4)、信息列 60,合起来正好 240。
#define VIEW_W RENDER_VIEW_W
#define INFO_W RENDER_INFO_W
#define CAPTION_W RENDER_VIEW_W

// 二维码:版本 3-L = 29x29 模块,加 4 模块静区后 37x37;scale=3 时为 111x111。
// 单码水平居中,左右各留 ~64 px 给"扫码加入 Wi-Fi"这类提示。
#define QR_VERSION 3
#define QR_SCALE 3
#define QR_QUIET 4
#define QR_BOX ((QR_VERSION * 4 + 17 + QR_QUIET * 2) * QR_SCALE)
#define QR_SINGLE_X ((SCREEN_W - QR_BOX) / 2)
#define QR_TOP_Y 100

// 复古相机配色:炭黑机身 + 奶油色丝印 + 琥珀色指示灯,分隔线用"胶卷片基"的暗棕。
// 与手机网页的黑金版式同一族颜色,两块屏摆在一起不会打架。
#define COLOR_BODY RENDER_RGB565(16, 17, 21)        // 机身底色
#define COLOR_PANEL RENDER_RGB565(24, 25, 30)       // 信息列/浮层卡片底(比机身略亮)
#define COLOR_CREAM RENDER_RGB565(232, 224, 204)    // 丝印奶油白
#define COLOR_DIM RENDER_RGB565(122, 115, 100)      // 次要丝印
#define COLOR_FILM RENDER_RGB565(58, 52, 44)        // 片基分隔线
#define COLOR_AMBER RENDER_RGB565(214, 150, 74)     // 琥珀指示灯/选中态
#define COLOR_BLE RENDER_RGB565(90, 150, 235)       // BLE 小蓝点
#define COLOR_LINK_ON RENDER_RGB565(64, 190, 120)   // 已连接
#define COLOR_LINK_IDLE RENDER_RGB565(232, 176, 64) // 已连接但没帧
#define COLOR_LINK_OFF RENDER_RGB565(220, 88, 84)   // 没有客户端

static bool s_inited;

// 上一次由 text_at() 推给面板的条带起点。条带缓冲只有一块,画字前必须知道它现在还
// 属于哪一条带:换带时整条涂底色,同带则继续叠加,否则上一条带的像素会被重复推出去,
// 在屏上表现为横向色带/文字残影。页码切换后必须复位为 -1。
static int s_text_band = -1;

// 状态栏 REC 指示灯的闪烁相位:由 1 Hz tick 驱动,偶数秒亮、奇数秒暗。
static uint32_t s_blink;

// ---------------------------------------------------------------------------
// 条带基础操作
// ---------------------------------------------------------------------------

// 取条带缓冲。未初始化或驱动拒绝时返回 NULL:所有绘制函数都必须容忍它。
static uint16_t *band_take(void) {
    uint16_t *px = render_panel_scratch();
    if (px == NULL) return NULL;
    if (render_panel_scratch_rows() < BAND_ROWS) return NULL;  // 契约是 20 行,不足就不画
    return px;
}

// 把整条带涂成 color 并推给面板(只给整屏页面用)。
static void band_paint(int y0, uint16_t color) {
    uint16_t *px = band_take();
    if (px == NULL) return;
    render_fill_rect(px, SCREEN_W, BAND_ROWS, 0, 0, SCREEN_W, BAND_ROWS, color);
    (void)render_panel_push_scratch(y0, BAND_ROWS);
}

// 把整块面板按条带涂满某个底色。
//
// 为什么 render_panel_clear() 之后还要来一遍:render_panel_clear 清的是面板,不清
// 那块条带缓冲。页面里后面只画局部矩形却推整条带,缓冲里若还留着上一页的像素就会
// 出残影。所以每个整屏页面开头做一次"面板 + 缓冲"双清。
static void paint_all(uint16_t color) {
    for (int band = 0; band < RENDER_PANEL_H; band += BAND_ROWS) {
        band_paint(band, color);
    }
    s_text_band = -1;
}

// 竖跨条带的整宽填充(错误页顶部红条这类会跨两条带的色块)。
static void rect_abs(int y, int h, uint16_t color) {
    if (h <= 0 || y >= RENDER_PANEL_H) return;
    if (y < 0) {
        h += y;
        y = 0;
    }
    int y_end = y + h;
    if (y_end > RENDER_PANEL_H) y_end = RENDER_PANEL_H;

    for (int band = (y / BAND_ROWS) * BAND_ROWS; band < y_end; band += BAND_ROWS) {
        uint16_t *px = band_take();
        if (px == NULL) return;
        const int top = (y > band) ? (y - band) : 0;
        int stop = y_end - band;                       // 条带内的结束行(相对)
        if (stop > BAND_ROWS) stop = BAND_ROWS;
        const int rows_here = stop - top;
        if (rows_here > 0) {
            // 只画、也只推这条色带自己的行。scratch 里其余行可能还是上一条带
            // 的文字;把整块 scratch 推回去会把旧文字重复贴到这一条上。
            render_fill_rect(px, SCREEN_W, BAND_ROWS, 0, 0, SCREEN_W, rows_here, color);
            (void)render_panel_push_scratch_rect(0, band + top, SCREEN_W, rows_here);
        }
    }
}

// 在窄区(x0 起、宽 buf_w)里把面板绝对矩形裁剪到本条带内再填色。
// 调用者已经把这块区域整体涂好底色,这里只叠加装饰(分隔线/取景框/进度条)。
static void clip_fill(uint16_t *px, int buf_w, int rows, int band, int x, int y, int w, int h,
                      uint16_t color) {
    if (px == NULL || w <= 0 || h <= 0) return;
    int top = y - band;
    int stop = top + h;
    if (top < 0) top = 0;
    if (stop > rows) stop = rows;
    if (stop <= top) return;
    render_fill_rect(px, buf_w, rows, x, top, w, stop - top, color);
}

// ---------------------------------------------------------------------------
// 文本
// ---------------------------------------------------------------------------

// 这串 UTF-8 里有没有全角字符:决定行高是 16(中文点阵)还是 7*scale(ASCII)。
static bool has_cjk(const char *s) {
    if (s == NULL) return false;
    for (const unsigned char *p = (const unsigned char *)s; *p != '\0'; p++) {
        if (*p >= 0x80u) return true;
    }
    return false;
}

static int line_h(const char *s, int scale) {
    if (has_cjk(s)) return TEXT_LINE_H;
    if (scale < 1) scale = 1;
    return 7 * scale;
}

// 在窄区的一条带里画一行。y 是面板绝对行(行顶)。放不下就跳过,绝不跨带拼字。
// centered=true 时在 buf_w 里水平居中;否则从 x 起左对齐。
static int s_text_dropped;   // 被跳过的行数：前 20 条打日志，便于定位版式越界

static bool put_text(uint16_t *px, int buf_w, int rows, int band, int y, int scale, int x,
                     const char *s, uint16_t fg, uint16_t bg, bool centered) {
    if (px == NULL || s == NULL || s[0] == '\0') return false;
    const int h = line_h(s, scale);
    // 这行不属于本条带就直接返回。少了这一步，条带外的行会被下面的 lift / 夹取
    // 拉回带内，于是每条带都把同一行重画一次（实拍里整行文字重复十几遍）。
    if (render_band_start_of(y, BAND_ROWS) != band) return false;
    int dy = y - band;
    // 中文点阵是 16x16,而 draw_cjk() 为了和 5x7 ASCII 的基线对齐,会把字形相对行框
    // 上移 (RENDER_CJK_HEIGHT - 7*scale)/2 行。所以中文行贴在条带顶端时,上面那几行
    // 会被条带边界切掉 —— 屏上就是"中文字只显示下半截"。这里把落点往下让出上移量,
    // 仍在本带内就不算越界;让不下才按越界跳过。
    if (has_cjk(s)) {
        const int lift = (RENDER_CJK_HEIGHT - 7 * (scale < 1 ? 1 : scale)) / 2;
        if (dy < lift) dy = lift;
        // 20 行条带装 16 行中文时,lift 就已经顶到下沿(4+16 > 20 说明条带太窄),
        // 先抬高再夹回:两个方向都夹不住就宁可不画。
        if (dy + h > rows) dy = rows - h;
        if (dy < lift) return false;
    } else if (dy + h > rows) {
        dy = rows - h;
        if (dy < 0) return false;
    }
    // 只画完整落在本带里的行；跨带的字会被条带边界切掉，宁可不画。
    if (dy < 0 || (dy + h) > rows) {
        // 只报这一行本该落在本带的情况：其它带本来就不该画它，跳过是正常的。
        if (band == (y / BAND_ROWS) * BAND_ROWS && s_text_dropped < 20) {
            s_text_dropped++;
            PLOGW(TAG, "text line dropped: y=%d h=%d rows=%d x=%d \"%s\"", y, h, rows, x, s);
        }
        return false;
    }

    const int w = render_text_utf8_width(s, scale);
    int pen = x;
    if (centered) pen = (buf_w - w) / 2;
    if (pen < 0) pen = 0;
    if (pen >= buf_w) return false;
    render_fill_rect(px, buf_w, rows, pen, dy, w, h, bg);   // 先擦同宽的区域,避免叠字
    (void)render_text_utf8(px, buf_w, rows, pen, dy, scale, s, fg, bg);
    return true;
}

static bool put_text_center(uint16_t *px, int buf_w, int rows, int band, int y, int scale,
                            const char *s, uint16_t fg, uint16_t bg) {
    return put_text(px, buf_w, rows, band, y, scale, 0, s, fg, bg, true);
}

// 右对齐:右边界固定为 buf_w - pad。
static bool put_text_right(uint16_t *px, int buf_w, int rows, int band, int y, int scale, int pad,
                           const char *s, uint16_t fg, uint16_t bg) {
    const int w = render_text_utf8_width(s, scale);
    int x = buf_w - pad - w;
    if (x < 0) x = 0;
    return put_text(px, buf_w, rows, band, y, scale, x, s, fg, bg, false);
}

// 边码带(RENDER_CAPTION_Y 起只有 12 行)只放 ASCII:中文点阵 16 行放不下,硬画会被
// 条带边界切掉、整行静默消失。这里显式拒绝并记一次日志,免得文案换成中文就"看不见"。
static bool put_text_ascii(uint16_t *px, int buf_w, int rows, int band, int y, int scale, int x,
                           const char *s, uint16_t fg, uint16_t bg) {
    if (has_cjk(s)) {
        static int s_cjk_dropped;
        if (s_cjk_dropped < 4) {
            s_cjk_dropped++;
            PLOGW(TAG, "caption is ASCII-only: \"%s\" skipped", s);
        }
        return false;
    }
    return put_text(px, buf_w, rows, band, y, scale, x, s, fg, bg, false);
}

static bool put_text_ascii_right(uint16_t *px, int buf_w, int rows, int band, int y, int scale,
                                 int pad, const char *s, uint16_t fg, uint16_t bg) {
    const int w = render_text_utf8_width(s, scale);
    int x = buf_w - pad - w;
    if (x < 0) x = 0;
    return put_text_ascii(px, buf_w, rows, band, y, scale, x, s, fg, bg);
}

// 加宽字距的丝印(如 "LUMEN"):5x7 字模逐字画,字间留 gap 像素。
static void text_spaced(uint16_t *px, int buf_w, int rows, int band, int y, int x, int scale,
                        const char *s, uint16_t fg, uint16_t bg, int gap) {
    if (px == NULL || s == NULL) return;
    if (render_band_start_of(y, BAND_ROWS) != band) return;
    const int dy = y - band;
    if (dy < 0 || (dy + 7 * scale) > rows) return;
    int pen = x;
    for (const char *p = s; *p != '\0' && pen < buf_w; p++) {
        char one[2] = {*p, '\0'};
        (void)render_text(px, buf_w, rows, pen, dy, scale, one, fg, bg);
        pen += 6 * scale + gap;
    }
}

// 取第 i 个 UTF-8 字符(用于竖排),dst 至少 5 字节。
static void utf8_char_at(const char *s, int i, char *dst, size_t cap) {
    if (dst == NULL || cap < 2u) return;
    dst[0] = '\0';
    if (s == NULL || i < 0) return;
    int chars = 0;
    const char *p = s;
    while (*p != '\0') {
        const unsigned char c = (unsigned char)*p;
        size_t len = 1u;
        if ((c & 0xE0u) == 0xC0u) {
            len = 2u;
        } else if ((c & 0xF0u) == 0xE0u) {
            len = 3u;
        } else if ((c & 0xF8u) == 0xF0u) {
            len = 4u;
        }
        if (chars == i) {
            if (len >= cap) return;
            memcpy(dst, p, len);
            dst[len] = '\0';
            return;
        }
        p += len;
        chars++;
    }
}

// 竖排文字:每 20 行一个字(16 px 字 + 4 px 行距),正好落在条带起点上。
static void text_vertical(uint16_t *px, int buf_w, int rows, int band, int y, const char *s,
                          uint16_t fg, uint16_t bg, int max_chars) {
    char one[5];
    for (int i = 0; i < max_chars; i++) {
        utf8_char_at(s, i, one, sizeof(one));
        if (one[0] == '\0') return;
        (void)put_text_center(px, buf_w, rows, band, y + i * BAND_ROWS, 1, one, fg, bg);
    }
}

// 超宽截断:留前缀 + "...",写进 dst。dst 与 src 不能是同一块缓冲。
static void text_fit(char *dst, size_t cap, const char *src, int scale, int max_px) {
    if (dst == NULL || cap == 0) return;
    snprintf(dst, cap, "%s", (src != NULL) ? src : "");
    if (render_text_utf8_width(dst, scale) <= max_px) return;

    char probe[LINE_MAX + 4];
    size_t n = strlen(dst);
    while (n > 0) {
        n--;
        // 每次只去掉一个 UTF-8 字符，别把多字节汉字切成半个导致乱码/空心框。
        while (n > 0 && (((unsigned char)dst[n]) & 0xC0u) == 0x80u) n--;
        dst[n] = '\0';
        snprintf(probe, sizeof(probe), "%s...", dst);
        if (render_text_utf8_width(probe, scale) <= max_px) {
            snprintf(dst, cap, "%s", probe);
            return;
        }
    }
    snprintf(dst, cap, "...");  // 连三个点都放不下也认了,至少不会写越界
}

// 整宽页面上画一行(开机页/错误页用)。一行字必须完整落在一条条带内:跨带要两次
// push,会出现可见的撕裂。布局里所有 y 都是按这个前提选的;万一调用者给了跨界的
// 位置,就把整行抬进本条带(宁可偏一行)。
static void text_at(int y, int scale, int x, const char *s, uint16_t fg, uint16_t bg,
                    bool centered) {
    if (s == NULL || s[0] == '\0') return;
    if (y < 0 || y >= RENDER_PANEL_H) return;

    const bool big = (scale >= 2);              // 大号字只用 5x7 放大,不用中文点阵
    const int h = big ? (7 * scale) : TEXT_LINE_H;
    const int top = big ? y : (y - (TEXT_LINE_H - 7) / 2);

    const int y0 = (top / BAND_ROWS) * BAND_ROWS;
    int dy = top - y0;
    if (dy < 0) dy = 0;
    if (dy + h > BAND_ROWS) {
        dy = BAND_ROWS - h;
        if (dy < 0) dy = 0;
    }

    uint16_t *px = band_take();
    if (px == NULL) return;

    // 第一次画到这条带:整条先铺底色。只擦文字矩形是不够的 —— 条带里还留着上一次
    // 推出去的 240x20 内容,哪怕这次只改了中间几个字,整条推出去也会把旧像素带回来。
    if (s_text_band != y0) {
        render_fill_rect(px, SCREEN_W, BAND_ROWS, 0, 0, SCREEN_W, BAND_ROWS, bg);
        s_text_band = y0;
    }

    int w = render_text_utf8_width(s, scale);
    if (centered) x = (SCREEN_W - w) / 2;
    if (x < 0) x = 0;
    if (x >= SCREEN_W) return;
    if (x + w > SCREEN_W) w = SCREEN_W - x;  // 右边界之外交给 render_text 自己裁

    // 同一条带里已经画过别的字:只擦这一行的矩形,保留同带的其他内容。
    if (w > 0) render_fill_rect(px, SCREEN_W, BAND_ROWS, x, dy, w, h, bg);
    // 大号字传 dy;小号字要让中文顶点落在 dy 上,所以把 y 补回那 4 行偏移。
    (void)render_text_utf8(px, SCREEN_W, BAND_ROWS, x, big ? dy : (dy + (TEXT_LINE_H - 7) / 2),
                           scale, s, fg, bg);
    (void)render_panel_push_scratch(y0, BAND_ROWS);
}

// 左对齐 + 超宽截断。
static void text_left(int y, int scale, int x, const char *s, uint16_t fg, uint16_t bg,
                      int max_px) {
    char fit[LINE_MAX];
    text_fit(fit, sizeof(fit), s, scale, max_px);
    text_at(y, scale, x, fit, fg, bg, false);
}

// 居中 + 超宽截断。
static void text_center(int y, int scale, const char *s, uint16_t fg, uint16_t bg, int max_px) {
    char fit[LINE_MAX];
    text_fit(fit, sizeof(fit), s, scale, max_px);
    text_at(y, scale, 0, fit, fg, bg, true);
}

// 屏上文本是中文为主、英文/数字为辅:
//   中文 → components/render/src/font_cjk_data.c 里的 16x16 点阵,由
//          tools/backscreen/gen_cjk_font.py 扫描本目录的字符串生成;
//   英文/数字/标点 → 5x7 ASCII 字模。
// 改完这里的文案必须重跑一次生成器,否则新字会画成空心方框
// (tests/backscreen/test_font_coverage.py 会拦下来)。端口、SSID、令牌、网址这些
// 机器可读的内容保持 ASCII,免得用户没法照着敲。

// ---------------------------------------------------------------------------
// 二维码
// ---------------------------------------------------------------------------

// 把一条带里的二维码像素画到 scratch 上。调用者负责先清整条底色;这里只画
// 本码的白色区域和落在本条带里的模块,不 push。
static void qr_paint_band(uint16_t *px, int band, int x, int y, int box,
                          const uint8_t *qr, int n) {
    const int top = (y > band) ? (y - band) : 0;
    int stop = y + box - band;
    if (stop > BAND_ROWS) stop = BAND_ROWS;
    const int rows_here = stop - top;
    if (rows_here <= 0) return;

    render_fill_rect(px, SCREEN_W, BAND_ROWS, x, top, box, rows_here, RENDER_PAPER);

    for (int iy = 0; iy < n; iy++) {
        const int my = y + (iy + QR_QUIET) * QR_SCALE;
        if (my + QR_SCALE <= band || my >= band + BAND_ROWS) continue;
        for (int ix = 0; ix < n; ix++) {
            if (!qrcodegen_getModule(qr, ix, iy)) continue;
            render_fill_rect(px, SCREEN_W, BAND_ROWS,
                             x + (ix + QR_QUIET) * QR_SCALE, my - band,
                             QR_SCALE, QR_SCALE, RENDER_INK);
        }
    }
}

// 单码版本:只保留 Wi-Fi 入网码。逐条带清整条再画,避免标题残影被重复推出去。
static void qr_single_at(int x, int y, const char *text) {
    if (text == NULL || text[0] == '\0') return;

    uint8_t qr[qrcodegen_BUFFER_LEN_FOR_VERSION(QR_VERSION)];
    uint8_t tmp[qrcodegen_BUFFER_LEN_FOR_VERSION(QR_VERSION)];
    if (!qrcodegen_encodeText(text, tmp, qr, qrcodegen_Ecc_LOW, QR_VERSION, QR_VERSION,
                              qrcodegen_Mask_AUTO, true)) {
        PLOGW(TAG, "Wi-Fi 二维码编码失败(长度 %u)", (unsigned)strlen(text));
        return;
    }

    const int n = qrcodegen_getSize(qr);
    const int box = (n + QR_QUIET * 2) * QR_SCALE;
    if (x < 0 || y < 0 || x + box > SCREEN_W || y + box > RENDER_PANEL_H) return;

    const int first_band = (y / BAND_ROWS) * BAND_ROWS;
    for (int band = first_band; band < y + box; band += BAND_ROWS) {
        uint16_t *px = band_take();
        if (px == NULL) return;
        render_fill_rect(px, SCREEN_W, BAND_ROWS, 0, 0, SCREEN_W, BAND_ROWS, COLOR_BODY);
        qr_paint_band(px, band, x, y, box, qr, n);
        (void)render_panel_push_scratch(band, BAND_ROWS);
    }
    s_text_band = -1;
}

// ---------------------------------------------------------------------------
// 对外接口
// ---------------------------------------------------------------------------

void app_screen_clear(uint16_t color) {
    const esp_err_t err = render_panel_clear(color);
    if (err != ESP_OK) PLOGD(TAG, "清屏失败: %s", esp_err_to_name(err));
}

void app_screen_init(void) {
    if (s_inited) return;  // 幂等:重复调用不再清屏,免得画面闪一下
    if (band_take() == NULL) {
        PLOGW(TAG, "条带缓冲不可用,跳过界面初始化");
        return;
    }
    app_screen_clear(COLOR_BODY);

    // 状态栏骨架:先按"未连接 + 电量未知"画一遍,真值由 app_backscreen 的 tick 刷新。
    app_status_t skeleton;
    memset(&skeleton, 0, sizeof(skeleton));
    skeleton.battery_pct = POWER_SOC_UNKNOWN;
    app_screen_draw_status(&skeleton);

    s_inited = true;
}

// 状态栏(y=0..19,整宽):左边是机身丝印 LUMEN + 链路/蓝牙指示灯,中间 REC/STBY 与
// 帧率,右边电量(数字 + 五格电池)。整条只推一次,手机永远不会写这一块。
void app_screen_draw_status(const app_status_t *st_in) {
    app_status_t zero;
    const app_status_t *st = st_in;
    if (st == NULL) {
        memset(&zero, 0, sizeof(zero));
        zero.battery_pct = POWER_SOC_UNKNOWN;
        st = &zero;
    }

    uint16_t *px = band_take();
    if (px == NULL) return;

    render_fill_rect(px, SCREEN_W, BAND_ROWS, 0, 0, SCREEN_W, BAND_ROWS, COLOR_BODY);
    render_fill_rect(px, SCREEN_W, BAND_ROWS, 0, BAND_ROWS - 1, SCREEN_W, 1, COLOR_FILM);

    // 左侧 6x6 链路指示灯:绿=已连接且在推流,琥珀=已连接但没帧,红=没有客户端。
    uint16_t link = COLOR_LINK_OFF;
    if (st->connected) link = st->streaming ? COLOR_LINK_ON : COLOR_LINK_IDLE;
    render_fill_rect(px, SCREEN_W, BAND_ROWS, 7, 7, 6, 6, link);
    if (st->ble_ready) render_fill_rect(px, SCREEN_W, BAND_ROWS, 7, 15, 6, 2, COLOR_BLE);

    // 机身丝印:字距拉开,读起来像相机顶盖上的刻字。
    text_spaced(px, SCREEN_W, BAND_ROWS, 0, 6, 20, 1, "LUMEN", COLOR_CREAM, COLOR_BODY, 2);

    // REC / STBY:REC 用琥珀色每秒闪一次,和取景中的机械感对上;STBY 用暗丝印。
    // 手机页面版本比固件旧时改闪 "UPD":提示用户刷新页面(缓存里的老页面可能
    // 还在用旧条带几何),这一格只有 24 px,三个字母刚好。
    const bool rec = st->streaming;
    if (st->page_stale && (s_blink & 1u)) {
        text_spaced(px, SCREEN_W, BAND_ROWS, 0, 6, 68, 1, "UPD", COLOR_AMBER, COLOR_BODY, 1);
    } else if (rec && (s_blink & 1u)) {
        text_spaced(px, SCREEN_W, BAND_ROWS, 0, 6, 68, 1, "REC", COLOR_AMBER, COLOR_BODY, 1);
    } else if (!rec) {
        text_spaced(px, SCREEN_W, BAND_ROWS, 0, 6, 68, 1, "STBY", COLOR_DIM, COLOR_BODY, 1);
    }

    // 帧率:两位数字 + FPS,位置固定,数字变化时不会左右跳。
    char line[LINE_MAX];
    snprintf(line, sizeof(line), "%02uFPS", (unsigned)(st->fps > 99u ? 99u : st->fps));
    (void)render_text(px, SCREEN_W, BAND_ROWS, 112, 6, 1, line, COLOR_CREAM, COLOR_BODY);

    // 电量:数字右对齐到 196,后面画五格电池。读不到就 "--",别显示 0% 让人以为没电。
    const int pct = st->battery_pct;
    uint16_t batt_color = COLOR_CREAM;
    if (pct < 0) {
        snprintf(line, sizeof(line), "--");
    } else {
        snprintf(line, sizeof(line), "%3d", pct);
        if (pct <= POWER_SOC_CRITICAL) {
            batt_color = COLOR_LINK_OFF;
        } else if (st->needs_charge || pct <= POWER_SOC_LOW) {
            batt_color = COLOR_AMBER;
        }
    }
    const int pct_w = render_text_width(line, 1);
    (void)render_text(px, SCREEN_W, BAND_ROWS, 196 - pct_w, 6, 1, line, batt_color, COLOR_BODY);

    // 电池图标:x=200..225 机身,2 px 极片在 226。内腔按电量点亮五格。
    render_fill_rect(px, SCREEN_W, BAND_ROWS, 200, 5, 26, 11, COLOR_FILM);
    render_fill_rect(px, SCREEN_W, BAND_ROWS, 201, 6, 24, 9, COLOR_BODY);
    render_fill_rect(px, SCREEN_W, BAND_ROWS, 226, 8, 2, 5, COLOR_FILM);
    if (pct > 0) {
        int cells = (pct * 5 + 99) / 100;   // 1..100% → 1..5 格,不让 99% 显示成满格空腔
        if (cells > 5) cells = 5;
        for (int i = 0; i < cells; i++) {
            render_fill_rect(px, SCREEN_W, BAND_ROWS, 202 + i * 5, 7, 4, 7, batt_color);
        }
    }

    s_blink++;
    (void)render_panel_push_scratch(0, BAND_ROWS);
}

// 右侧信息列(x=180..239,60 宽,12 条带):暗盒标签式排版。滤镜名竖排(最多 4 字),
// 下面是序号、强度刻度条、模式(竖排 2 字)和按键提示。60 px 装得下 8 字母丝印,
// 16 px 中文两侧还能各留 14 px 呼吸位,比原来的 78 px 更不容易"字贴边被切"。
void app_screen_draw_info(const app_filter_state_t *st) {
    const bool active = (st != NULL) && st->active;
    // index 0 是"原片"滤镜，不等于正在做 A/B 对比；只有手机明确发 orig=1 才显示对比态。
    const bool original = active && st->original;
    const bool live = active && st->live;
    const bool idle = active && st->idle;
    const bool photo = active && st->has_photo;
    // 名字只在"手机送来且点阵表真的画得出来"时用;否则退回序号,屏上不会出现空心方框。
    const char *name = (active && st->name[0] != '\0' && render_text_utf8_supported(st->name))
                           ? st->name
                           : NULL;

    char idx[16] = "";
    if (active) {
        if (original) {
            snprintf(idx, sizeof(idx), "--/--");
        } else {
            snprintf(idx, sizeof(idx), "%02u/%02u", (unsigned)st->index + 1u,
                     (unsigned)st->count);
        }
    }

    char str[8] = "";
    if (active) snprintf(str, sizeof(str), "%u%%", (unsigned)st->strength);

    const char *mode1 = NULL;
    const char *mode2 = NULL;
    const char *action = NULL;
    const char *ok_hint = NULL;
    char mode[8] = "";
    if (!active) {
        mode1 = "待";
        mode2 = "机";
    } else {
        if (idle) {
            snprintf(mode, sizeof(mode), "待机");
        } else if (original) {
            snprintf(mode, sizeof(mode), "对比");
        } else if (live) {
            snprintf(mode, sizeof(mode), "实时");
        } else {
            snprintf(mode, sizeof(mode), "定格");
        }
        char c1[5] = "";
        char c2[5] = "";
        utf8_char_at(mode, 0, c1, sizeof(c1));
        utf8_char_at(mode, 1, c2, sizeof(c2));
        mode1 = c1;
        mode2 = c2;

        if (idle) {
            ok_hint = NULL;
        } else if (live) {
            ok_hint = "OK";
            action = "拍照";
        } else if (photo) {
            // 第二次 OK 打开"保存/删除"浮层，不是对比；右侧键位提示必须和实际动作一致。
            ok_hint = "OK";
            action = "存/删";
        }
    }

    for (int band = RENDER_INFO_Y; band < RENDER_INFO_Y + RENDER_INFO_H; band += BAND_ROWS) {
        uint16_t *px = band_take();
        if (px == NULL) return;
        int rows = (RENDER_INFO_Y + RENDER_INFO_H) - band;
        if (rows > BAND_ROWS) rows = BAND_ROWS;

        render_fill_rect(px, INFO_W, rows, 0, 0, INFO_W, rows, COLOR_PANEL);
        render_fill_rect(px, INFO_W, rows, 0, 0, 1, rows, COLOR_FILM);   // 与取景面的分界

        // 装饰:顶部琥珀细线 + 三道片基线,把"名片区 / 参数区 / 键位区"分开。
        clip_fill(px, INFO_W, rows, band, 0, 20, INFO_W, 2, COLOR_AMBER);
        clip_fill(px, INFO_W, rows, band, 4, 34, INFO_W - 8, 1, COLOR_FILM);
        clip_fill(px, INFO_W, rows, band, 4, 118, INFO_W - 8, 1, COLOR_FILM);
        clip_fill(px, INFO_W, rows, band, 4, 221, INFO_W - 8, 1, COLOR_FILM);

        (void)put_text(px, INFO_W, rows, band, 24, 1, 4, "LUT", COLOR_DIM, COLOR_PANEL, false);

        if (active && name != NULL) {
            text_vertical(px, INFO_W, rows, band, 44, name, COLOR_CREAM, COLOR_PANEL, 4);
        } else if (active && original) {
            text_vertical(px, INFO_W, rows, band, 44, "原片", COLOR_CREAM, COLOR_PANEL, 2);
        } else if (active) {
            text_vertical(px, INFO_W, rows, band, 44, "滤镜", COLOR_DIM, COLOR_PANEL, 2);
        } else {
            (void)put_text_center(px, INFO_W, rows, band, 40, 2, "--", COLOR_DIM, COLOR_PANEL);
        }

        if (active) {
            (void)put_text_center(px, INFO_W, rows, band, 124, 1, idx, COLOR_DIM, COLOR_PANEL);
            (void)put_text(px, INFO_W, rows, band, 144, 1, 4, "STR", COLOR_DIM, COLOR_PANEL, false);
            (void)put_text_right(px, INFO_W, rows, band, 144, 1, 4, str, COLOR_CREAM,
                                 COLOR_PANEL);

            // 强度刻度条:底槽 52x5,按百分比点亮琥珀色。
            clip_fill(px, INFO_W, rows, band, 4, 164, 52, 5, COLOR_FILM);
            int fill = (int)(52u * (unsigned)st->strength / 100u);
            if (fill > 52) fill = 52;
            if (fill > 0) clip_fill(px, INFO_W, rows, band, 4, 164, fill, 5, COLOR_AMBER);

            if (mode1 != NULL) {
                (void)put_text_center(px, INFO_W, rows, band, 184, 1, mode1, COLOR_CREAM,
                                      COLOR_PANEL);
            }
            if (mode2 != NULL) {
                (void)put_text_center(px, INFO_W, rows, band, 204, 1, mode2, COLOR_CREAM,
                                      COLOR_PANEL);
            }
        } else {
            (void)put_text_center(px, INFO_W, rows, band, 144, 1, "NO LINK", COLOR_DIM,
                                  COLOR_PANEL);
        }

        if (ok_hint != NULL) {
            (void)put_text_center(px, INFO_W, rows, band, 224, 1, ok_hint, COLOR_AMBER,
                                  COLOR_PANEL);
        }
        if (action != NULL) {
            (void)put_text_center(px, INFO_W, rows, band, 244, 1, action, COLOR_AMBER,
                                  COLOR_PANEL);
        }

        (void)render_panel_push_scratch_rect(RENDER_INFO_X, band, INFO_W, rows);
    }
}

// 提示带的一行:整条 20 行只给这一行字,中文 16 行落在 4..19 之间,不会被切。
static void hint_line(int band_start, const char *s, uint16_t color) {
    uint16_t *px = band_take();
    if (px == NULL || s == NULL || s[0] == '\0') return;
    render_fill_rect(px, RENDER_PANEL_W, BAND_ROWS, 0, 0, RENDER_PANEL_W, BAND_ROWS, COLOR_BODY);
    (void)put_text_center(px, RENDER_PANEL_W, BAND_ROWS, band_start, band_start + 4, 1, s, color,
                          COLOR_BODY);
    (void)render_panel_push_scratch_rect(0, band_start, RENDER_PANEL_W, BAND_ROWS);
}

// 底部两块设备区:
//   边码带 y=260..279(20 行):片基色块 + 片名/模式/胶卷/画幅/帧号,全是 ASCII 丝印;
//   提示带 y=280..319(40 行):两行中文键位提示,按当前模式换文案。
// 20 行边码带里 7 px 字放在 +6 行,上下各留 6~7 px,比原来挤在 12 行里松快得多。
void app_screen_draw_caption(const app_filter_state_t *st) {
    const bool active = (st != NULL) && st->active;
    const int rows = RENDER_CAPTION_H;   // 20
    const int ty = RENDER_CAPTION_Y + 6;

    uint16_t *px = band_take();
    if (px == NULL) return;

    render_fill_rect(px, RENDER_PANEL_W, rows, 0, 0, RENDER_PANEL_W, rows, COLOR_BODY);
    render_fill_rect(px, RENDER_PANEL_W, rows, 0, 0, RENDER_PANEL_W, 1, COLOR_FILM);
    // 两端各三格齿孔:2x4 的琥珀块,读起来像片基边缘的齿孔带。
    for (int i = 0; i < 3; i++) {
        render_fill_rect(px, RENDER_PANEL_W, rows, 3 + i * 7, 7, 4, 6, COLOR_FILM);
        render_fill_rect(px, RENDER_PANEL_W, rows, RENDER_PANEL_W - 7 - i * 7, 7, 4, 6,
                         COLOR_FILM);
    }

    const char *tag = "STBY";
    if (active) {
        if (st->idle) {
            tag = "IDLE";
        } else if (st->live) {
            tag = "LIVE";
        } else {
            tag = "STIL";
        }
    }
    (void)put_text_ascii(px, RENDER_PANEL_W, rows, RENDER_CAPTION_Y, ty, 1, 24, "LUMEN",
                         COLOR_DIM, COLOR_BODY);
    (void)put_text_ascii(px, RENDER_PANEL_W, rows, RENDER_CAPTION_Y, ty, 1, 72, tag,
                         active ? COLOR_AMBER : COLOR_DIM, COLOR_BODY);

    // 胶卷名(手机按 LUT 的 film 字段同步)像片基上的 DX 码(NNN = ISO);没同步到就
    // 退回画幅 "3:4",别留空。
    char stock[8];
    if (st != NULL && st->stock[0] != '\0') {
        snprintf(stock, sizeof(stock), "%.6s", st->stock);
    } else {
        snprintf(stock, sizeof(stock), "3:4");
    }
    (void)put_text_ascii(px, RENDER_PANEL_W, rows, RENDER_CAPTION_Y, ty, 1, 112, stock, COLOR_DIM,
                         COLOR_BODY);

    // 画幅:3:4 是这台机器的招牌比例,和胶卷名并排读起来像片基上的规格字。
    (void)put_text_ascii(px, RENDER_PANEL_W, rows, RENDER_CAPTION_Y, ty, 1, 168, "3:4",
                         COLOR_FILM, COLOR_BODY);

    // 帧号 = 过片计数:每按一次快门边码走一格,和真胶卷的曝光计数一致。
    char frame[8];
    const unsigned no = (st != NULL) ? (unsigned)st->frame_no : 0u;
    snprintf(frame, sizeof(frame), "%02uA", (no > 99u) ? 99u : no);
    (void)put_text_ascii_right(px, RENDER_PANEL_W, rows, RENDER_CAPTION_Y, ty, 1, 10, frame,
                               COLOR_CREAM, COLOR_BODY);

    (void)render_panel_push_scratch_rect(0, RENDER_CAPTION_Y, RENDER_PANEL_W, rows);

    // 提示带:两行,先说"能按什么",再说"现在按 OK 会怎样"。
    const char *h1;
    const char *h2;
    if (!active) {
        h1 = "等待手机连接";
        h2 = "长按 OK 硬件设置";
    } else if (st->idle) {
        h1 = "UP/DOWN 换滤镜";
        h2 = "长按 OK 硬件设置";
    } else if (st->live) {
        h1 = "UP/DOWN 换滤镜";
        h2 = "OK 拍照 · 长按设置";
    } else if (st->has_photo) {
        h1 = "UP/DOWN 换滤镜";
        h2 = "OK 存/删 · 长按设置";
    } else {
        h1 = "UP/DOWN 换滤镜";
        h2 = "长按 OK 硬件设置";
    }
    hint_line(RENDER_HINT_Y, h1, COLOR_CREAM);
    hint_line(RENDER_HINT_Y + BAND_ROWS, h2, COLOR_DIM);
}

void app_screen_draw_chrome(const app_filter_state_t *st) {
    app_screen_draw_info(st);
    app_screen_draw_caption(st);
}

// 拍照确认浮层:居中卡片压在取景面下半部上,不碰状态栏、信息列和边码；
// 底部两行提示带会同步改成“当前保存/删除 + OK 确认”的选择提示。
// 卡片 140..259 全是 20 行条带的整行区域,所以每一行中文都能完整落在条带里。
void app_screen_draw_confirm(uint8_t choice, const app_filter_state_t *st) {
    (void)st;
    const int card_top = 140;
    const int card_bottom = RENDER_VIEW_BOTTOM;      // 260
    const int card_x = 6;
    const int card_w = RENDER_VIEW_W - card_x * 2;   // 168
    const bool save_selected = (choice & 1u) == 0u;
    static const char *const kOptions[2] = {"保存", "删除"};

    for (int band = (card_top / BAND_ROWS) * BAND_ROWS; band < card_bottom; band += BAND_ROWS) {
        uint16_t *px = band_take();
        if (px == NULL) return;
        int rows = (band + BAND_ROWS > RENDER_VIEW_BOTTOM) ? (RENDER_VIEW_BOTTOM - band) : BAND_ROWS;

        // scratch 只按 card_w 步长装这张窄卡片，再推到 x=card_x：卡片外仍是屏上的静帧，
        // 不会被 180 宽的旧 scratch 像素冲掉一条。
        render_fill_rect(px, card_w, rows, 0, 0, card_w, rows, COLOR_PANEL);
        clip_fill(px, card_w, rows, band, 0, card_top, card_w, 2, COLOR_AMBER);
        clip_fill(px, card_w, rows, band, 0, card_bottom - 1, card_w, 1, COLOR_FILM);
        clip_fill(px, card_w, rows, band, 0, card_top, 1, card_bottom - card_top, COLOR_FILM);
        clip_fill(px, card_w, rows, band, card_w - 1, card_top, 1, card_bottom - card_top,
                  COLOR_FILM);

        // 标题和最后一行都随 UP/DOWN 的选择变化，避免"高亮在保存、文案还在说返回"。
        (void)put_text_center(px, card_w, rows, band, 144, 1,
                              save_selected ? "保存这张照片?" : "删除这张照片?", COLOR_CREAM,
                              COLOR_PANEL);

        // 两个选项各自在 64 px 按钮框里居中；不能在整张 168 宽的卡片里居中，否则
        // “保存”和“删除”会叠在同一个 x 上。
        for (int i = 0; i < 2; i++) {
            const int x = (i == 0) ? 8 : (card_w - 8 - 64);
            const bool sel = ((choice & 1u) == (uint8_t)i);
            clip_fill(px, card_w, rows, band, x, 180, 64, 24,
                      sel ? COLOR_AMBER : COLOR_FILM);
            const int text_x = x + (64 - render_text_utf8_width(kOptions[i], 1)) / 2;
            (void)put_text(px, card_w, rows, band, 184, 1, text_x, kOptions[i],
                           sel ? COLOR_BODY : COLOR_CREAM,
                           sel ? COLOR_AMBER : COLOR_FILM, false);
        }
        (void)put_text_center(px, card_w, rows, band, 224, 1, "UP/DOWN 选择  OK 确认",
                              COLOR_DIM, COLOR_PANEL);
        (void)put_text_center(px, card_w, rows, band, 244, 1,
                              save_selected ? "OK 保存到手机" : "OK 删除并返回取景", COLOR_AMBER,
                              COLOR_PANEL);

        (void)render_panel_push_scratch_rect(card_x, band, card_w, rows);
    }

    // 浮层打开时底部 chrome 的“UP/DOWN 换滤镜”已经不成立；两行提示跟着选择走。
    hint_line(RENDER_HINT_Y,
              save_selected ? "UP/DOWN 切换 · 当前:保存" : "UP/DOWN 切换 · 当前:删除",
              COLOR_CREAM);
    hint_line(RENDER_HINT_Y + BAND_ROWS,
              save_selected ? "按 OK 保存到手机" : "按 OK 删除并返回取景", COLOR_DIM);
}

// ---------------------------------------------------------------------------
// 整屏页面
// ---------------------------------------------------------------------------

// 开机页与等待页共用:机身顶盖 + Wi-Fi 入网码 + 连接参数。入网后浏览器打开固定域名,
// 不再显示第二个网页二维码;文字保留域名/令牌,方便手输和排错。
static void draw_onboarding(const app_boot_info_t *info) {
    char line[LINE_MAX];
    const unsigned port = (info != NULL) ? (unsigned)info->port : 0u;
    const char *ssid = (info != NULL && info->ap_ssid != NULL) ? info->ap_ssid : "-";
    const char *pass = (info != NULL && info->ap_pass != NULL) ? info->ap_pass : "-";
    const char *token = (info != NULL && info->token != NULL) ? info->token : "-";
    const bool https = (info != NULL) && info->https;

    char wifi_qr[160];
    snprintf(wifi_qr, sizeof(wifi_qr), "WIFI:T:WPA;S:%s;P:%s;;", ssid, pass);

    app_screen_clear(COLOR_BODY);
    paint_all(COLOR_BODY);

    // 顶盖:状态栏条 + 一道琥珀色压线,把"机身铭牌"和下面的连接参数分开。
    band_paint(0, COLOR_BODY);
    rect_abs(RENDER_STATUS_H, 2, COLOR_AMBER);

    text_center(24, 2, "LUMEN PASSPORT", COLOR_CREAM, COLOR_BODY, MAX_PX);
    text_center(44, 1, "流光护照", COLOR_CREAM, COLOR_BODY, MAX_PX);
    rect_abs(64, 1, COLOR_FILM);

    text_center(80, 1, "① 扫码加入 Wi-Fi", COLOR_AMBER, COLOR_BODY, MAX_PX);

    qr_single_at(QR_SINGLE_X, QR_TOP_Y, wifi_qr);

    text_center(220, 1, "② 浏览器打开", COLOR_LINK_ON, COLOR_BODY, MAX_PX);
    if (https && port == 443u) {
        snprintf(line, sizeof(line), "https://%s", LINK_WEB_HOST);
    } else {
        snprintf(line, sizeof(line), "%s://%s:%u", https ? "https" : "http", LINK_WEB_HOST, port);
    }
    text_center(240, 1, line, COLOR_LINK_ON, COLOR_BODY, MAX_PX);

    snprintf(line, sizeof(line), "SSID %s", ssid);
    text_left(260, 1, 10, line, COLOR_CREAM, COLOR_BODY, LEFT_PX);
    snprintf(line, sizeof(line), "PASS %s", pass);
    text_left(284, 1, 10, line, COLOR_CREAM, COLOR_BODY, LEFT_PX);
    snprintf(line, sizeof(line), "TOKEN %.20s", token);
    text_left(304, 1, 10, line, COLOR_AMBER, COLOR_BODY, LEFT_PX);
}

void app_screen_show_boot(const app_boot_info_t *info) {
    draw_onboarding(info);
}

void app_screen_show_waiting(const app_boot_info_t *info) {
    draw_onboarding(info);
}

// 取景待机页:手机已连上但没送画面(没开相机、或刚在手机上关掉相机)。左侧画一个
// 复古取景框 + 提示,右侧信息列和底部边码照常显示已选好的滤镜 —— 用户不看手机也能
// 知道"按下 OK 会用哪种光"。
void app_screen_show_standby(const app_boot_info_t *info, bool phone_connected) {
    (void)info;

    app_screen_clear(COLOR_BODY);
    paint_all(COLOR_BODY);

    const int bx0 = 10;                 // 取景框左上角
    const int bx1 = RENDER_VIEW_W - 10; // 右下角
    const int by0 = 30;
    const int by1 = RENDER_VIEW_BOTTOM - 10;

    for (int band = RENDER_VIEW_Y; band < RENDER_VIEW_BOTTOM; band += BAND_ROWS) {
        uint16_t *px = band_take();
        if (px == NULL) return;
        int rows = (band + BAND_ROWS > RENDER_VIEW_BOTTOM) ? (RENDER_VIEW_BOTTOM - band) : BAND_ROWS;

        render_fill_rect(px, RENDER_VIEW_W, rows, 0, 0, RENDER_VIEW_W, rows, COLOR_BODY);

        // 四角取景框:每角两条 2 px 的琥珀线,长度 26,和相机取景器的四角对框一致。
        const int len = 26;
        clip_fill(px, RENDER_VIEW_W, rows, band, bx0, by0, len, 2, COLOR_AMBER);
        clip_fill(px, RENDER_VIEW_W, rows, band, bx0, by0, 2, len, COLOR_AMBER);
        clip_fill(px, RENDER_VIEW_W, rows, band, bx1 - len, by0, len, 2, COLOR_AMBER);
        clip_fill(px, RENDER_VIEW_W, rows, band, bx1 - 2, by0, 2, len, COLOR_AMBER);
        clip_fill(px, RENDER_VIEW_W, rows, band, bx0, by1 - 2, len, 2, COLOR_AMBER);
        clip_fill(px, RENDER_VIEW_W, rows, band, bx0, by1 - len, 2, len, COLOR_AMBER);
        clip_fill(px, RENDER_VIEW_W, rows, band, bx1 - len, by1 - 2, len, 2, COLOR_AMBER);
        clip_fill(px, RENDER_VIEW_W, rows, band, bx1 - 2, by1 - len, 2, len, COLOR_AMBER);

        // 中心铭牌:片名 + 待机说明。180 宽放得下 10 个中文,长句拆成两行。
        (void)put_text_center(px, RENDER_VIEW_W, rows, band, 140, 2, "LUMEN", COLOR_DIM, COLOR_BODY);
        (void)put_text_center(px, RENDER_VIEW_W, rows, band, 164, 1, "取景待机", COLOR_AMBER,
                              COLOR_BODY);
        if (phone_connected) {
            (void)put_text_center(px, RENDER_VIEW_W, rows, band, 184, 1, "手机开启相机",
                                  COLOR_CREAM, COLOR_BODY);
            (void)put_text_center(px, RENDER_VIEW_W, rows, band, 204, 1, "或导入一张照片",
                                  COLOR_DIM, COLOR_BODY);
        } else {
            (void)put_text_center(px, RENDER_VIEW_W, rows, band, 184, 1, "等待手机连接",
                                  COLOR_CREAM, COLOR_BODY);
            (void)put_text_center(px, RENDER_VIEW_W, rows, band, 204, 1, "扫码加入 Wi-Fi", COLOR_DIM,
                                  COLOR_BODY);
        }

        (void)render_panel_push_scratch_rect(0, band, RENDER_VIEW_W, rows);
    }
}

void app_screen_show_error(const char *title, const char *detail, const char *hint) {
    app_screen_clear(COLOR_BODY);
    paint_all(COLOR_BODY);

    // 顶部红条:20 行状态栏位置刷成"故障灯",整条只推一次。
    uint16_t *px = band_take();
    if (px != NULL) {
        render_fill_rect(px, SCREEN_W, BAND_ROWS, 0, 0, SCREEN_W, BAND_ROWS, RENDER_ERROR);
        (void)render_text_utf8_centered(px, SCREEN_W, BAND_ROWS, 2, 1, "ERROR", RENDER_PAPER,
                                        RENDER_ERROR);
        (void)render_panel_push_scratch(0, BAND_ROWS);
    }
    rect_abs(RENDER_STATUS_H, 2, COLOR_AMBER);

    text_left(40, 1, 10, (title != NULL) ? title : "出错了", COLOR_CREAM, COLOR_BODY,
              SCREEN_W - 20);
    text_left(60, 1, 10, (detail != NULL) ? detail : "-", COLOR_CREAM, COLOR_BODY, SCREEN_W - 20);
    text_left(80, 1, 10, (hint != NULL) ? hint : "-", COLOR_AMBER, COLOR_BODY, SCREEN_W - 20);
    text_center(120, 1, "长按 OK 设置,重新上电再试", COLOR_DIM, COLOR_BODY, MAX_PX);
}

#define SETTINGS_LIST_Y 88
#define SETTINGS_NAME_SHOWN_MAX 192

// 设置目录的名字由 Web 任意重命名。常用汉字由生成字库直接显示；字库外的合法
// Unicode 不交给渲染器画空心方框，而是转成确定的 {XXXX} 码位（无效字节 {XX}）。
// 因而任何 40 字节输入都有可读、彼此可区分的展示，滚动宽度也按实际展示串计算。
static void settings_name_append(char *dst, size_t cap, size_t *used, const char *text, size_t n) {
    if (cap == 0 || *used + 1 >= cap) return;
    size_t room = cap - 1 - *used;
    if (n > room) n = room;
    memcpy(dst + *used, text, n);
    *used += n;
    dst[*used] = '\0';
}

static void settings_name_escape(const char *src, char *dst, size_t cap) {
    if (cap == 0) return;
    dst[0] = '\0';
    if (src == NULL) return;
    size_t used = 0;
    const unsigned char *p = (const unsigned char *)src;
    while (*p != 0u) {
        char token[16];
        if (*p >= 0x20u && *p <= 0x7Eu) {
            token[0] = (char)*p;
            settings_name_append(dst, cap, &used, token, 1);
            p++;
            continue;
        }
        int n = 0;
        uint32_t cp = 0;
        if (*p >= 0xC2u && *p <= 0xDFu) {
            n = 2; cp = (uint32_t)(*p & 0x1Fu);
        } else if (*p >= 0xE0u && *p <= 0xEFu) {
            n = 3; cp = (uint32_t)(*p & 0x0Fu);
        } else if (*p >= 0xF0u && *p <= 0xF4u) {
            n = 4; cp = (uint32_t)(*p & 0x07u);
        }
        bool valid = n > 0;
        for (int i = 1; valid && i < n; i++) {
            if ((p[i] & 0xC0u) != 0x80u) valid = false;
            else cp = (cp << 6) | (uint32_t)(p[i] & 0x3Fu);
        }
        if (valid) {
            const uint32_t minimum = n == 2 ? 0x80u : (n == 3 ? 0x800u : 0x10000u);
            if (cp < minimum || cp > 0x10FFFFu || (cp >= 0xD800u && cp <= 0xDFFFu)) valid = false;
        }
        if (!valid) {
            snprintf(token, sizeof(token), "{%02X}", (unsigned)*p);
            settings_name_append(dst, cap, &used, token, strlen(token));
            p++;
            continue;
        }
        char raw[5];
        memcpy(raw, p, (size_t)n);
        raw[n] = '\0';
        if (render_text_utf8_supported(raw)) {
            settings_name_append(dst, cap, &used, raw, (size_t)n);
        } else {
            snprintf(token, sizeof(token), "{%04lX}", (unsigned long)cp);
            settings_name_append(dst, cap, &used, token, strlen(token));
        }
        p += n;
    }
}

// 设置菜单的一行：选中行有整行深色底和左侧琥珀标记；右侧状态/网格独立右对齐。
static void settings_menu_row_paint(int row, int list_y, const char *label, const char *detail,
                                    bool selected, bool detail_accent, bool dim_label) {
    if (row < 0 || label == NULL) return;
    const int y = list_y + row * BAND_ROWS;
    uint16_t *px = band_take();
    if (px == NULL) return;
    s_text_band = -1;
    const uint16_t bg = selected ? COLOR_PANEL : COLOR_BODY;
    render_fill_rect(px, SCREEN_W, BAND_ROWS, 0, 0, SCREEN_W, BAND_ROWS, bg);
    if (selected) render_fill_rect(px, SCREEN_W, BAND_ROWS, 0, 3, 4, 14, COLOR_AMBER);
    const uint16_t fg = selected ? COLOR_AMBER : (dim_label ? COLOR_DIM : COLOR_CREAM);
    if (selected) {
        (void)render_text_utf8(px, SCREEN_W, BAND_ROWS, 10, 4, 1, ">", COLOR_AMBER, bg);
    }
    (void)render_text_utf8(px, SCREEN_W, BAND_ROWS, 28, 4, 1, label, fg, bg);
    if (detail != NULL && detail[0] != '\0') {
        const int w = render_text_utf8_width(detail, 1);
        const int x = SCREEN_W - 12 - w;
        const int label_end = 28 + render_text_utf8_width(label, 1) + 8;
        if (x >= label_end) {
            (void)render_text_utf8(px, SCREEN_W, BAND_ROWS, x, 4, 1, detail,
                                   detail_accent ? COLOR_AMBER : COLOR_DIM, bg);
        }
    }
    (void)render_panel_push_scratch(y, BAND_ROWS);
    s_text_band = -1;
}

// 滤镜目录的一行（只用于已存 LUT）。名称整段画到 scratch，再擦回左右固定栏，
// 滚动时不会压到序号或网格，也不会越过条带污染相邻行/页脚。
static void settings_lut_row_paint(int row, const lut_meta_t *meta, int record_no, bool selected,
                                   int marquee_px) {
    if (row < 0 || row >= APP_SETTINGS_LUT_ROWS || meta == NULL) return;
    const int y = SETTINGS_LIST_Y + row * BAND_ROWS;
    uint16_t *px = band_take();
    if (px == NULL) return;
    s_text_band = -1;
    const uint16_t bg = selected ? COLOR_PANEL : COLOR_BODY;
    render_fill_rect(px, SCREEN_W, BAND_ROWS, 0, 0, SCREEN_W, BAND_ROWS, bg);
    if (selected) render_fill_rect(px, SCREEN_W, BAND_ROWS, 0, 3, 4, 14, COLOR_AMBER);

    char prefix[16];
    char suffix[24];
    snprintf(prefix, sizeof(prefix), "%02u", (unsigned)(record_no + 1));
    snprintf(suffix, sizeof(suffix), "  %u³", (unsigned)meta->grid);
    char name[SETTINGS_NAME_SHOWN_MAX];
    settings_name_escape(meta->name, name, sizeof(name));
    const int prefix_w = render_text_utf8_width(prefix, 1);
    const int name_x = 10 + prefix_w + 8;
    const int name_w = render_text_utf8_width(name, 1);
    const int suffix_w = render_text_utf8_width(suffix, 1);
    const int suffix_x = SCREEN_W - 10 - suffix_w;
    const uint16_t fg = selected ? COLOR_AMBER : COLOR_CREAM;

    int off = marquee_px;
    if (off < 0 || name_w <= suffix_x - 4 - name_x) off = 0;
    if (off > 0 && off <= name_w + APP_SETTINGS_MARQUEE_GAP_PX) {
        (void)render_text_utf8(px, SCREEN_W, BAND_ROWS, name_x - off, 4, 1, name, fg, bg);
        render_fill_rect(px, SCREEN_W, BAND_ROWS, 0, 0, name_x, BAND_ROWS, bg);
    } else if (off == 0) {
        (void)render_text_utf8(px, SCREEN_W, BAND_ROWS, name_x, 4, 1, name, fg, bg);
        render_fill_rect(px, SCREEN_W, BAND_ROWS, 0, 0, name_x, BAND_ROWS, bg);
    }
    (void)render_text_utf8(px, SCREEN_W, BAND_ROWS, 10, 4, 1, prefix, fg, bg);
    // Right fixed columns are redrawn at full opacity after clipping the name.
    const int guard = suffix_x - 2;
    if (guard > 0 && guard < SCREEN_W) {
        render_fill_rect(px, SCREEN_W, BAND_ROWS, guard, 0, SCREEN_W - guard, BAND_ROWS, bg);
        (void)render_text_utf8(px, SCREEN_W, BAND_ROWS, suffix_x, 4, 1, suffix, fg, bg);
    }
    (void)render_panel_push_scratch(y, BAND_ROWS);
    s_text_band = -1;
}

int app_screen_settings_lut_name_width(const char *name) {
    char shown[SETTINGS_NAME_SHOWN_MAX];
    settings_name_escape(name, shown, sizeof(shown));
    return render_text_utf8_width(shown, 1);
}

int app_screen_settings_lut_name_avail(int record_no, unsigned grid) {
    char prefix[16];
    char suffix[24];
    if (record_no < 0) record_no = 0;
    snprintf(prefix, sizeof(prefix), "%02d", record_no + 1);
    snprintf(suffix, sizeof(suffix), "  %u³", grid);
    const int prefix_w = render_text_utf8_width(prefix, 1);
    const int name_x = 10 + prefix_w + 8;
    const int suffix_w = render_text_utf8_width(suffix, 1);
    const int suffix_x = SCREEN_W - 10 - suffix_w;
    const int avail = suffix_x - 4 - name_x;
    return (avail > 0) ? avail : 0;
}

void app_screen_redraw_settings_lut(const app_settings_view_t *view) {
    if (view == NULL || view->luts == NULL || view->lut_delete_confirm) return;
    if (view->page != APP_SETTINGS_PAGE_FILTERS) return;
    if (view->lut_selected < 0 || view->lut_selected < view->lut_first) return;
    if (!app_settings_row_is_stored(view->lut_selected, view->lut_stored_count)) return;
    const int row = view->lut_selected - view->lut_first;
    if (row < 0 || row >= APP_SETTINGS_LUT_ROWS || row >= view->lut_shown) return;
    settings_lut_row_paint(row, &view->luts[row], view->lut_selected, true, view->lut_marquee_px);
}

// 硬件设置是一棵真正的菜单：根页只列入口，子页各自拥有标题、摘要和统一底栏。
// 长按 OK 进入；UP/DOWN 循环选择；OK 进入/切换/返回；长按 OK 休眠。
// 全部按 20 行条带绘制，不分配整屏缓冲；LUT 内容由调用者实时读取。
void app_screen_show_settings(const app_settings_view_t *view) {
    if (view == NULL) return;

    app_screen_clear(COLOR_BODY);
    paint_all(COLOR_BODY);

    const unsigned page = view->page < APP_SETTINGS_PAGE_COUNT ? view->page : APP_SETTINGS_PAGE_ROOT;
    const unsigned guides = view->guides & APP_GUIDE_MASK;
    const int stored = view->lut_stored_count > 0 ? view->lut_stored_count : 0;
    const int lut_rows = app_settings_row_count(stored);  // 内置 + 本地 + 返回
    int selected = view->lut_selected;
    if (page == APP_SETTINGS_PAGE_FILTERS) selected = view->lut_selected;
    char line[LINE_MAX];

    // ---- 统一页眉 ----------------------------------------------------------
    text_center(4, 1,
                page == APP_SETTINGS_PAGE_FILTERS ? "滤镜目录"
                : page == APP_SETTINGS_PAGE_GUIDES ? "构图辅助线"
                : page == APP_SETTINGS_PAGE_SYSTEM ? "系统信息"
                                                   : "硬件设置",
                COLOR_AMBER, COLOR_BODY, MAX_PX);
    rect_abs(28, 1, COLOR_AMBER);

    // ---- 各页内容 ----------------------------------------------------------
    if (page == APP_SETTINGS_PAGE_ROOT) {
        text_center(44, 1, "选择一项并按 OK 进入", COLOR_DIM, COLOR_BODY, MAX_PX);
        const int open_guides = (int)(((guides & 1u) ? 1 : 0) + ((guides & 2u) ? 1 : 0) +
                                      ((guides & 4u) ? 1 : 0));
        static const char *const labels[APP_SETTINGS_ROOT_ROWS] = {
            "滤镜目录", "构图辅助线", "快门声音", "系统信息", "返回取景"};
        for (int i = 0; i < APP_SETTINGS_ROOT_ROWS; i++) {
            char suffix[24] = "";
            bool accent = false;
            if (i == APP_SETTINGS_ROOT_FILTERS) {
                snprintf(suffix, sizeof(suffix), "%d 项", 5 + stored);
            } else if (i == APP_SETTINGS_ROOT_GUIDES) {
                snprintf(suffix, sizeof(suffix), "开 %d/3", open_guides);
                accent = open_guides > 0;
            } else if (i == APP_SETTINGS_ROOT_SOUND) {
                snprintf(suffix, sizeof(suffix), "%s", view->shutter_sound_on ? "已开启" : "已关闭");
                accent = view->shutter_sound_on;
            }
            settings_menu_row_paint(i, SETTINGS_LIST_Y, labels[i], suffix, i == selected, accent,
                                    i == APP_SETTINGS_ROOT_BACK);
        }
    } else if (page == APP_SETTINGS_PAGE_FILTERS) {
        snprintf(line, sizeof(line), "内置 5 · 本地已存 %d/%d", stored, view->lut_capacity);
        text_center(44, 1, line, COLOR_CREAM, COLOR_BODY, MAX_PX);

        int first = view->lut_first;
        if (first < 0) first = 0;
        if (first >= lut_rows) first = 0;
        if (view->luts == NULL || view->lut_shown <= 0) {
            text_center(84, 1, "目录读取失败", COLOR_DIM, COLOR_BODY, MAX_PX);
        } else {
            for (int row = 0; row < APP_SETTINGS_LUT_ROWS; row++) {
                const int record_no = first + row;
                if (record_no >= lut_rows) break;
                if (row >= view->lut_shown) break;
                const bool is_selected = (record_no == selected);
                if (app_settings_row_is_back(record_no, stored)) {
                    settings_menu_row_paint(row, SETTINGS_LIST_Y, "返回上一级", "", is_selected,
                                            false, true);
                } else {
                    const bool own = app_settings_row_is_stored(record_no, stored);
                    if (own && view->luts[row].name[0] != '\0') {
                        settings_lut_row_paint(row, &view->luts[row], record_no, is_selected,
                                               is_selected ? view->lut_marquee_px : 0);
                    } else if (!own && record_no < APP_SETTINGS_BUILTIN_ROWS) {
                        const app_settings_builtin_t *b = app_settings_builtin_at(record_no);
                        char suffix[24];
                        snprintf(suffix, sizeof(suffix), "  %u³", b != NULL ? b->grid : 0u);
                        settings_menu_row_paint(row, SETTINGS_LIST_Y,
                                                b != NULL ? b->name : "-", suffix, is_selected,
                                                false, false);
                    } else if (own) {
                        // 名称读取失败时保留行号与空标记，不伪造可删除的名字。
                        settings_menu_row_paint(row, SETTINGS_LIST_Y, "读取失败", "", is_selected,
                                                false, true);
                    }
                }
            }
        }
    } else if (page == APP_SETTINGS_PAGE_GUIDES) {
        const int open_guides = (int)(((guides & 1u) ? 1 : 0) + ((guides & 2u) ? 1 : 0) +
                                      ((guides & 4u) ? 1 : 0));
        snprintf(line, sizeof(line), "已开启 %d/3 · 不写入照片", open_guides);
        text_center(44, 1, line, COLOR_CREAM, COLOR_BODY, MAX_PX);
        static const char *const labels[APP_GUIDE_COUNT] = {"九宫格", "中心框", "米字线"};
        for (int row = 0; row < APP_SETTINGS_GUIDE_ROWS; row++) {
            if (row < APP_GUIDE_COUNT) {
                const bool on = (guides & (1u << row)) != 0u;
                settings_menu_row_paint(row, SETTINGS_LIST_Y, labels[row], on ? "已开启" : "已关闭",
                                        row == selected, on, false);
            } else {
                settings_menu_row_paint(row, SETTINGS_LIST_Y, "返回上一级", "", row == selected,
                                        false, true);
            }
        }
    } else {  // APP_SETTINGS_PAGE_SYSTEM：信息独立成段，返回行与信息分隔，避免重叠。
        const app_boot_info_t *boot = view->boot;
        const app_status_t *status = view->status;
        const char *soc = (view->soc != NULL && view->soc[0] != '\0') ? view->soc : "ESP32-C3";
        const char *flash = (view->flash_size != NULL && view->flash_size[0] != '\0')
                                ? view->flash_size
                                : "8MB";
        const char *fw = (boot != NULL && boot->fw_ver != NULL) ? boot->fw_ver : "-";
        const char *id = (boot != NULL && boot->device_id != NULL) ? boot->device_id : "-";
        const char *ssid = (boot != NULL && boot->ap_ssid != NULL) ? boot->ap_ssid : "-";
        const char *ip = (boot != NULL && boot->ip != NULL) ? boot->ip : "-";

        snprintf(line, sizeof(line), "SOC %s  FLASH %s", soc, flash);
        text_left(44, 1, 10, line, COLOR_CREAM, COLOR_BODY, SCREEN_W - 20);
        snprintf(line, sizeof(line), "FW %s  ID %s", fw, id);
        text_left(64, 1, 10, line, COLOR_CREAM, COLOR_BODY, SCREEN_W - 20);

        char batt[16];
        if (status != NULL && status->battery_pct >= 0) {
            snprintf(batt, sizeof(batt), "%d%%", status->battery_pct);
        } else {
            snprintf(batt, sizeof(batt), "--");
        }
        if (status != NULL && status->rssi_dbm != 0) {
            snprintf(line, sizeof(line), "BAT %s  HEAP %luKB  RSSI %d", batt,
                     (unsigned long)view->heap_kb, status->rssi_dbm);
        } else {
            snprintf(line, sizeof(line), "BAT %s  HEAP %luKB", batt,
                     (unsigned long)view->heap_kb);
        }
        text_left(84, 1, 10, line, COLOR_CREAM, COLOR_BODY, SCREEN_W - 20);
        snprintf(line, sizeof(line), "AP %s  IP %s", ssid, ip);
        text_left(104, 1, 10, line, COLOR_CREAM, COLOR_BODY, SCREEN_W - 20);
        text_center(124, 1, "硬件与当前连接快照", COLOR_DIM, COLOR_BODY, MAX_PX);
        rect_abs(140, 1, COLOR_FILM);
        settings_menu_row_paint(0, 160, "返回上一级", "", selected == 0, false, true);
    }

    // ---- 唯一底栏：提醒/状态 + 两行导航提示，不再与列表行重叠 ------------------
    rect_abs(220, 1, COLOR_FILM);
    const char *notice = (view->lut_notice != NULL && view->lut_notice[0] != '\0')
                             ? view->lut_notice : NULL;
    const bool confirm_footer = page == APP_SETTINGS_PAGE_FILTERS && view->lut_delete_confirm;
    if (confirm_footer) {
        text_center(224, 1,
                    (notice != NULL && view->lut_notice[0] != '\0') ? notice
                                                                  : "确认删除这个 LUT?",
                    COLOR_AMBER, COLOR_BODY, MAX_PX);
        hint_line(RENDER_HINT_Y, "UP/DOWN 取消/删除 · OK 确认", COLOR_CREAM);
        hint_line(RENDER_HINT_Y + BAND_ROWS,
                  view->lut_delete_choice == 0 ? "当前:取消 · 长按 OK 休眠"
                                               : "当前:删除 · 长按 OK 休眠",
                  view->lut_delete_choice == 0 ? COLOR_CREAM : COLOR_AMBER);
    } else {
        if (notice != NULL) {
            text_center(224, 1, notice, COLOR_AMBER, COLOR_BODY, MAX_PX);
        } else if (page == APP_SETTINGS_PAGE_ROOT) {
            text_center(224, 1, "LUMEN PASSPORT", COLOR_DIM, COLOR_BODY, MAX_PX);
            hint_line(RENDER_HINT_Y, "UP/DOWN 选择 · OK 进入", COLOR_CREAM);
            hint_line(RENDER_HINT_Y + BAND_ROWS, "末项返回取景 · 长按 OK 休眠", COLOR_DIM);
        } else if (page == APP_SETTINGS_PAGE_FILTERS) {
            text_center(224, 1, "内置样片只读 · 本地 LUT 可管理", COLOR_DIM, COLOR_BODY, MAX_PX);
            hint_line(RENDER_HINT_Y, "UP/DOWN 翻看 · OK x2 删除本地", COLOR_CREAM);
            hint_line(RENDER_HINT_Y + BAND_ROWS, "选返回行 OK 回上级 · 长按休眠", COLOR_DIM);
        } else if (page == APP_SETTINGS_PAGE_GUIDES) {
            text_center(224, 1, "辅助线只叠加在取景画面上", COLOR_DIM, COLOR_BODY, MAX_PX);
            hint_line(RENDER_HINT_Y, "UP/DOWN 选择 · OK 开关/返回", COLOR_CREAM);
            hint_line(RENDER_HINT_Y + BAND_ROWS, "修改立即保存 · 长按 OK 休眠", COLOR_DIM);
        } else {
            text_center(224, 1, "LUMEN PASSPORT · ESP32-C3", COLOR_DIM, COLOR_BODY, MAX_PX);
            hint_line(RENDER_HINT_Y, "系统信息只读", COLOR_CREAM);
            hint_line(RENDER_HINT_Y + BAND_ROWS, "OK 返回上级 · 长按 OK 休眠", COLOR_DIM);
        }
    }
}

// 屏上提示卡：一行标题 + 一行说明，居中压在取景面上。用于"已保留/请在手机上保存"
// 这类一次性反馈 —— 设备没有整屏缓冲，画完这一卡就等下次重绘覆盖。
void app_screen_show_toast(const char *title, const char *detail) {
    if (title == NULL) return;
    // 卡片上下沿对齐 20 行条带边界，这样每一带只推 card_w 宽的矩形，不碰卡片外的静帧。
    const int card_top = 160;
    const int card_bottom = 240;
    const int card_x = 8;
    const int card_w = RENDER_VIEW_W - card_x * 2;

    for (int band = (card_top / BAND_ROWS) * BAND_ROWS; band < card_bottom; band += BAND_ROWS) {
        uint16_t *px = band_take();
        if (px == NULL) return;
        int rows = (band + BAND_ROWS > card_bottom) ? (card_bottom - band) : BAND_ROWS;

        render_fill_rect(px, card_w, rows, 0, 0, card_w, rows, COLOR_PANEL);
        clip_fill(px, card_w, rows, band, 0, card_top, card_w, 2, COLOR_AMBER);
        clip_fill(px, card_w, rows, band, 0, card_bottom - 1, card_w, 1, COLOR_FILM);
        (void)put_text_center(px, card_w, rows, band, 164, 1, title, COLOR_CREAM, COLOR_PANEL);
        if (detail != NULL) {
            (void)put_text_center(px, card_w, rows, band, 184, 1, detail, COLOR_AMBER,
                                  COLOR_PANEL);
        }
        (void)render_panel_push_scratch_rect(card_x, band, card_w, rows);
    }
    // 提示卡期间短按键被门控；底部提示也必须说明“现在请等”，不能还挂着换滤镜/存删。
    hint_line(RENDER_HINT_Y, "正在保存到手机", COLOR_CREAM);
    hint_line(RENDER_HINT_Y + BAND_ROWS, "请稍候 · 完成后回取景", COLOR_DIM);
}

// 快门反馈:把 3:4 取景面压黑一帧。手机下一批条带(≤1 帧内)会自然铺回来,
// 所以这里不需要"恢复"逻辑;压黑本身会让屏幕暗一下,快门感来自这一下。
void app_screen_flash(void) {
    rect_abs(RENDER_VIEW_Y, RENDER_VIEW_H, RENDER_BLACK);
}
