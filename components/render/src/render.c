// components/render/src/render.c
// 纯绘制工具:一块 240 宽的 RGB565 缓冲 + 整数运算。
// 本文件刻意不 include 任何 ESP-IDF 头文件,这样 host 单测可以直接把它编进去
// (只依赖 string.h/stdint.h/stdbool.h 和 render.h)。
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "render.h"

// ---------------------------------------------------------------------------
// 5x7 点阵字模
// ---------------------------------------------------------------------------
// 5x7 点阵字模:95 个可打印 ASCII(0x20..0x7E),每字符 5 列,
// 每列 1 字节,bit0 = 最上一行,bit6 = 最下一行(bit7 未用)。
// 优点是不需要行循环:画一列时直接按位取。表由 glyph 描述机械展开,字符顺序即 ASCII 顺序。
static const uint8_t FONT[95][5] = {
    /* 0x20 ' ' */ { 0x00, 0x00, 0x00, 0x00, 0x00 },
    /* 0x21 '!' */ { 0x00, 0x00, 0x5F, 0x00, 0x00 },
    /* 0x22 '"' */ { 0x00, 0x03, 0x00, 0x03, 0x00 },
    /* 0x23 '#' */ { 0x14, 0x7F, 0x14, 0x7F, 0x14 },
    /* 0x24 '$' */ { 0x24, 0x2A, 0x7F, 0x2A, 0x12 },
    /* 0x25 '%' */ { 0x63, 0x13, 0x08, 0x64, 0x63 },
    /* 0x26 '&' */ { 0x36, 0x49, 0x55, 0x22, 0x50 },
    /* 0x27 '\'' */ { 0x00, 0x00, 0x03, 0x00, 0x00 },
    /* 0x28 '(' */ { 0x00, 0x1C, 0x22, 0x41, 0x00 },
    /* 0x29 ')' */ { 0x00, 0x41, 0x22, 0x1C, 0x00 },
    /* 0x2A '*' */ { 0x08, 0x2A, 0x1C, 0x2A, 0x08 },
    /* 0x2B '+' */ { 0x08, 0x08, 0x3E, 0x08, 0x08 },
    /* 0x2C ',' */ { 0x00, 0x40, 0x30, 0x10, 0x00 },
    /* 0x2D '-' */ { 0x08, 0x08, 0x08, 0x08, 0x08 },
    /* 0x2E '.' */ { 0x00, 0x00, 0x60, 0x60, 0x00 },
    /* 0x2F '/' */ { 0x60, 0x10, 0x0C, 0x02, 0x01 },
    /* 0x30 '0' */ { 0x3E, 0x51, 0x49, 0x45, 0x3E },
    /* 0x31 '1' */ { 0x00, 0x42, 0x7F, 0x40, 0x00 },
    /* 0x32 '2' */ { 0x42, 0x61, 0x51, 0x49, 0x46 },
    /* 0x33 '3' */ { 0x21, 0x41, 0x45, 0x4B, 0x31 },
    /* 0x34 '4' */ { 0x18, 0x14, 0x12, 0x7F, 0x10 },
    /* 0x35 '5' */ { 0x27, 0x45, 0x45, 0x45, 0x39 },
    /* 0x36 '6' */ { 0x3C, 0x4A, 0x49, 0x49, 0x30 },
    /* 0x37 '7' */ { 0x01, 0x71, 0x09, 0x05, 0x03 },
    /* 0x38 '8' */ { 0x36, 0x49, 0x49, 0x49, 0x36 },
    /* 0x39 '9' */ { 0x06, 0x49, 0x49, 0x29, 0x1E },
    /* 0x3A ':' */ { 0x00, 0x00, 0x36, 0x36, 0x00 },
    /* 0x3B ';' */ { 0x00, 0x40, 0x36, 0x16, 0x00 },
    /* 0x3C '<' */ { 0x08, 0x14, 0x22, 0x41, 0x00 },
    /* 0x3D '=' */ { 0x14, 0x14, 0x14, 0x14, 0x14 },
    /* 0x3E '>' */ { 0x00, 0x41, 0x22, 0x14, 0x08 },
    /* 0x3F '?' */ { 0x02, 0x01, 0x51, 0x09, 0x06 },
    /* 0x40 '@' */ { 0x32, 0x49, 0x79, 0x41, 0x7E },
    /* 0x41 'A' */ { 0x7E, 0x09, 0x09, 0x09, 0x7E },
    /* 0x42 'B' */ { 0x7F, 0x49, 0x49, 0x49, 0x36 },
    /* 0x43 'C' */ { 0x3E, 0x41, 0x41, 0x41, 0x22 },
    /* 0x44 'D' */ { 0x7F, 0x41, 0x41, 0x22, 0x1C },
    /* 0x45 'E' */ { 0x7F, 0x49, 0x49, 0x49, 0x41 },
    /* 0x46 'F' */ { 0x7F, 0x09, 0x09, 0x09, 0x01 },
    /* 0x47 'G' */ { 0x3E, 0x41, 0x49, 0x49, 0x7A },
    /* 0x48 'H' */ { 0x7F, 0x08, 0x08, 0x08, 0x7F },
    /* 0x49 'I' */ { 0x00, 0x41, 0x7F, 0x41, 0x00 },
    /* 0x4A 'J' */ { 0x20, 0x40, 0x41, 0x3F, 0x01 },
    /* 0x4B 'K' */ { 0x7F, 0x08, 0x14, 0x22, 0x41 },
    /* 0x4C 'L' */ { 0x7F, 0x40, 0x40, 0x40, 0x40 },
    /* 0x4D 'M' */ { 0x7F, 0x02, 0x0C, 0x02, 0x7F },
    /* 0x4E 'N' */ { 0x7F, 0x02, 0x0C, 0x10, 0x7F },
    /* 0x4F 'O' */ { 0x3E, 0x41, 0x41, 0x41, 0x3E },
    /* 0x50 'P' */ { 0x7F, 0x09, 0x09, 0x09, 0x06 },
    /* 0x51 'Q' */ { 0x3E, 0x41, 0x51, 0x21, 0x5E },
    /* 0x52 'R' */ { 0x7F, 0x09, 0x19, 0x29, 0x46 },
    /* 0x53 'S' */ { 0x46, 0x49, 0x49, 0x49, 0x31 },
    /* 0x54 'T' */ { 0x01, 0x01, 0x7F, 0x01, 0x01 },
    /* 0x55 'U' */ { 0x3F, 0x40, 0x40, 0x40, 0x3F },
    /* 0x56 'V' */ { 0x1F, 0x20, 0x40, 0x20, 0x1F },
    /* 0x57 'W' */ { 0x7F, 0x20, 0x18, 0x20, 0x7F },
    /* 0x58 'X' */ { 0x63, 0x14, 0x08, 0x14, 0x63 },
    /* 0x59 'Y' */ { 0x03, 0x04, 0x78, 0x04, 0x03 },
    /* 0x5A 'Z' */ { 0x61, 0x51, 0x49, 0x45, 0x43 },
    /* 0x5B '[' */ { 0x00, 0x7F, 0x41, 0x41, 0x00 },
    /* 0x5C '\\' */ { 0x03, 0x04, 0x18, 0x20, 0x40 },
    /* 0x5D ']' */ { 0x00, 0x41, 0x41, 0x7F, 0x00 },
    /* 0x5E '^' */ { 0x04, 0x02, 0x01, 0x02, 0x04 },
    /* 0x5F '_' */ { 0x40, 0x40, 0x40, 0x40, 0x40 },
    /* 0x60 '`' */ { 0x00, 0x01, 0x02, 0x00, 0x00 },
    /* 0x61 'a' */ { 0x20, 0x54, 0x54, 0x54, 0x78 },
    /* 0x62 'b' */ { 0x7F, 0x44, 0x44, 0x44, 0x38 },
    /* 0x63 'c' */ { 0x38, 0x44, 0x44, 0x44, 0x20 },
    /* 0x64 'd' */ { 0x38, 0x44, 0x44, 0x44, 0x7F },
    /* 0x65 'e' */ { 0x38, 0x54, 0x54, 0x54, 0x18 },
    /* 0x66 'f' */ { 0x08, 0x7E, 0x09, 0x01, 0x02 },
    /* 0x67 'g' */ { 0x0C, 0x52, 0x52, 0x52, 0x3E },
    /* 0x68 'h' */ { 0x7F, 0x08, 0x04, 0x04, 0x78 },
    /* 0x69 'i' */ { 0x00, 0x44, 0x7D, 0x40, 0x00 },
    /* 0x6A 'j' */ { 0x20, 0x40, 0x44, 0x3D, 0x00 },
    /* 0x6B 'k' */ { 0x7F, 0x10, 0x28, 0x44, 0x00 },
    /* 0x6C 'l' */ { 0x00, 0x41, 0x7F, 0x40, 0x00 },
    /* 0x6D 'm' */ { 0x7C, 0x04, 0x78, 0x04, 0x78 },
    /* 0x6E 'n' */ { 0x7C, 0x08, 0x04, 0x04, 0x78 },
    /* 0x6F 'o' */ { 0x38, 0x44, 0x44, 0x44, 0x38 },
    /* 0x70 'p' */ { 0x7C, 0x24, 0x24, 0x24, 0x18 },
    /* 0x71 'q' */ { 0x18, 0x24, 0x24, 0x24, 0x7C },
    /* 0x72 'r' */ { 0x7C, 0x08, 0x04, 0x04, 0x08 },
    /* 0x73 's' */ { 0x48, 0x54, 0x54, 0x54, 0x24 },
    /* 0x74 't' */ { 0x04, 0x3F, 0x44, 0x40, 0x20 },
    /* 0x75 'u' */ { 0x3C, 0x40, 0x40, 0x20, 0x7C },
    /* 0x76 'v' */ { 0x1C, 0x20, 0x40, 0x20, 0x1C },
    /* 0x77 'w' */ { 0x3C, 0x40, 0x30, 0x40, 0x3C },
    /* 0x78 'x' */ { 0x44, 0x28, 0x10, 0x28, 0x44 },
    /* 0x79 'y' */ { 0x0C, 0x50, 0x50, 0x50, 0x3C },
    /* 0x7A 'z' */ { 0x44, 0x64, 0x54, 0x4C, 0x44 },
    /* 0x7B '{' */ { 0x00, 0x08, 0x36, 0x41, 0x41 },
    /* 0x7C '|' */ { 0x00, 0x00, 0x7F, 0x00, 0x00 },
    /* 0x7D '}' */ { 0x41, 0x41, 0x36, 0x08, 0x00 },
    /* 0x7E '~' */ { 0x18, 0x04, 0x08, 0x10, 0x0C },
};

// 字符 -> 字模下标(0..94)。不在 0x20..0x7E 的字节退回 '?',宁可显示问号也不丢字。
static int font_index(char c)
{
    unsigned char u = (unsigned char)c;
    if (u < 0x20u || u > 0x7Eu) {
        return (int)('?' - 0x20);
    }
    return (int)(u - 0x20u);
}

// ---------------------------------------------------------------------------
// 圆角遮罩
// ---------------------------------------------------------------------------
bool render_mask_corners(uint16_t *px, int buf_w, int buf_h, int y0)
{
    return render_mask_corners_at(px, buf_w, buf_h, 0, y0);
}

bool render_mask_corners_at(uint16_t *px, int buf_w, int buf_h, int x0, int y0)
{
    if (px == NULL || buf_w <= 0 || buf_h <= 0) {
        return false;
    }

    const int W = RENDER_PANEL_W;
    const int H = RENDER_PANEL_H;
    const int R = RENDER_RADIUS;

    // 条带完全落在屏幕外,或与圆角带不相交时无事可做。
    // 判定用"相交"而不是"y0 == 0":一个 20 行的条带可能只覆盖 y = 10..29,
    // 它照样压在左上/右上的圆弧上,必须按同一套几何遮罩,否则圆角会漏出直角色块。
    const bool touch_top = (y0 < R);
    const bool touch_bot = (y0 + buf_h > H - R);
    // 水平方向也要压到左右圆角带才有事可做:3:4 预览面只碰左边,信息列只碰右边。
    const bool touch_left = (x0 < R);
    const bool touch_right = ((x0 + buf_w) > (W - R));
    if ((!touch_top && !touch_bot) || (!touch_left && !touch_right)) {
        return false;
    }

    // 圆心:左上 (R,R)、右上 (W-1-R,R)、左下 (R,H-1-R)、右下 (W-1-R,H-1-R)。
    const int cx_left = R;
    const int cx_right = W - 1 - R;
    const int cy_top = R;
    const int cy_bot = H - 1 - R;
    const int r2 = R * R;

    bool changed = false;

    for (int row = 0; row < buf_h; row++) {
        const int sy = y0 + row;
        if (sy < 0 || sy >= H) {
            continue;
        }
        const bool top_band = touch_top && (sy < R);
        const bool bot_band = touch_bot && (sy >= H - R);
        if (!top_band && !bot_band) {
            continue;
        }

        // 该行到上下两个圆心的垂直距离(取正值即可,平方后符号不重要)。
        const int dy_top = cy_top - sy;  // top_band 时 > 0
        const int dy_bot = sy - cy_bot;  // bot_band 时 > 0

        uint16_t *line = px + (size_t)row * (size_t)buf_w;
        for (int col = 0; col < buf_w; col++) {
            const int x = x0 + col;  // 面板坐标
            if (x < 0 || x >= W) {
                continue;  // 屏幕外的列留给调用方,不去动
            }

            int dx;
            if (x < R) {
                dx = cx_left - x;          // 左半区的水平距离
            } else if (x > cx_right) {
                dx = x - cx_right;         // 右半区的水平距离
            } else {
                continue;                  // 水平方向不在圆角带内
            }

            bool outside = false;
            if (top_band) {
                outside = (dx * dx + dy_top * dy_top) > r2;
            }
            if (!outside && bot_band) {
                outside = (dx * dx + dy_bot * dy_bot) > r2;
            }

            if (outside) {
                line[col] = RENDER_BLACK;
                changed = true;
            }
        }
    }

    return changed;
}

// ---------------------------------------------------------------------------
// 基础图元
// ---------------------------------------------------------------------------
int render_text_width(const char *s, int scale)
{
    if (s == NULL || scale < 1) {
        return 0;
    }
    return (int)strlen(s) * 6 * scale;  // 5 列字模 + 1 列间隔
}

void render_fill_rect(uint16_t *px, int buf_w, int buf_h, int x, int y, int w, int h,
                      uint16_t color)
{
    if (px == NULL || buf_w <= 0 || buf_h <= 0 || w <= 0 || h <= 0) {
        return;
    }

    // 先用 64 位算边界,避免 x + w 在极端参数下溢出后变成"看起来在屏内"。
    int64_t x0 = x;
    int64_t y0 = y;
    int64_t x1 = (int64_t)x + (int64_t)w;
    int64_t y1 = (int64_t)y + (int64_t)h;

    if (x0 < 0) {
        x0 = 0;
    }
    if (y0 < 0) {
        y0 = 0;
    }
    if (x1 > buf_w) {
        x1 = buf_w;
    }
    if (y1 > buf_h) {
        y1 = buf_h;
    }
    if (x0 >= x1 || y0 >= y1) {
        return;
    }

    // 裁剪算完就回到 int:RV32 上 64 位循环计数器要多花一倍指令,内层不划算。
    const int cx0 = (int)x0;
    const int cx1 = (int)x1;
    const int cy0 = (int)y0;
    const int cy1 = (int)y1;

    for (int yy = cy0; yy < cy1; yy++) {
        uint16_t *line = px + (size_t)yy * (size_t)buf_w;
        for (int xx = cx0; xx < cx1; xx++) {
            line[xx] = color;
        }
    }
}

// ---------------------------------------------------------------------------
// 文本
// ---------------------------------------------------------------------------
void render_text(uint16_t *px, int buf_w, int buf_h, int x, int y, int scale, const char *s,
                 uint16_t fg, uint16_t bg)
{
    if (px == NULL || s == NULL || buf_w <= 0 || buf_h <= 0 || scale < 1) {
        return;
    }
    // 超过 8 倍的放大在实际屏上没有意义,顺手夹一下防止 6*scale 溢出 int。
    if (scale > 8) {
        scale = 8;
    }

    const int cell_w = 6 * scale;  // 字身 5 列 + 右侧 1 列间隔
    const int cell_h = 7 * scale;
    int pen = x;  // 当前字符格左上角 x

    for (const char *p = s; *p != '\0'; p++) {
        if (pen >= buf_w) {
            break;  // 后面全部在屏外,不必再算
        }

        const uint8_t *glyph = FONT[font_index(*p)];
        const int cell_x0 = pen;
        const int cell_y0 = y;
        pen += cell_w;  // 先推进,免得中途 continue 忘掉

        // 与缓冲求交(字符背景也要填 bg,所以裁剪范围按整格算,含间隔列)。
        int cx0 = (cell_x0 < 0) ? 0 : cell_x0;
        int cy0 = (cell_y0 < 0) ? 0 : cell_y0;
        int cx1 = ((cell_x0 + cell_w) > buf_w) ? buf_w : (cell_x0 + cell_w);
        int cy1 = ((cell_y0 + cell_h) > buf_h) ? buf_h : (cell_y0 + cell_h);
        if (cx0 >= cx1 || cy0 >= cy1) {
            continue;
        }

        for (int yy = cy0; yy < cy1; yy++) {
            const int gy = (yy - cell_y0) / scale;  // 0..6
            uint16_t *line = px + (size_t)yy * (size_t)buf_w;
            for (int xx = cx0; xx < cx1; xx++) {
                const int gx = (xx - cell_x0) / scale;  // 0..5(5 = 间隔列,始终是 bg)
                const bool on = (gx < 5) && ((((uint32_t)glyph[gx] >> (uint32_t)gy) & 1u) != 0u);
                line[xx] = on ? fg : bg;
            }
        }
    }
}

int render_text_centered(uint16_t *px, int buf_w, int buf_h, int y, int scale, const char *s,
                         uint16_t fg, uint16_t bg)
{
    if (px == NULL || s == NULL || buf_w <= 0) {
        return 0;
    }
    const int width = render_text_width(s, scale);
    int x = (buf_w - width) / 2;
    if (x < 0) {
        x = 0;  // 文本比缓冲宽:从左边开始,右边自然被裁掉
    }
    render_text(px, buf_w, buf_h, x, y, scale, s, fg, bg);
    return x;
}

// ---------------------------------------------------------------------------
// UTF-8 文本:ASCII 走 5x7,中文走生成的 16x16 点阵
// ---------------------------------------------------------------------------
#include "render_cjk.h"

// 解码一个 UTF-8 码点,返回消耗的字节数(1..4)。非法序列按"1 字节 + U+FFFD"处理,
// 保证指针一定前进,不会在坏数据上死循环。
static int utf8_next(const char *s, uint32_t *cp)
{
    const unsigned char *p = (const unsigned char *)s;
    if (p[0] < 0x80u) {
        *cp = p[0];
        return 1;
    }
    int need;
    uint32_t value;
    if ((p[0] & 0xE0u) == 0xC0u) {
        need = 1;
        value = p[0] & 0x1Fu;
    } else if ((p[0] & 0xF0u) == 0xE0u) {
        need = 2;
        value = p[0] & 0x0Fu;
    } else if ((p[0] & 0xF8u) == 0xF0u) {
        need = 3;
        value = p[0] & 0x07u;
    } else {
        *cp = 0xFFFDu;
        return 1;
    }
    for (int i = 1; i <= need; i++) {
        if ((p[i] & 0xC0u) != 0x80u) {  // 截断的序列
            *cp = 0xFFFDu;
            return 1;
        }
        value = (value << 6) | (p[i] & 0x3Fu);
    }
    *cp = value;
    return need + 1;
}

// 码点表按码点升序排列,二分查找;找不到返回 NULL。
static const uint8_t *cjk_glyph(uint32_t cp)
{
    size_t lo = 0;
    size_t hi = render_cjk_count;
    while (lo < hi) {
        const size_t mid = lo + (hi - lo) / 2;
        const uint32_t cur = render_cjk_codepoints[mid];
        if (cur == cp) {
            return render_cjk_bitmaps[mid];
        }
        if (cur < cp) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    return NULL;
}

bool render_text_utf8_supported(const char *s)
{
    if (s == NULL) {
        return false;
    }
    for (const char *p = s; *p != '\0';) {
        uint32_t cp = 0;
        const int used = utf8_next(p, &cp);
        if (used <= 0) {
            return false;
        }
        p += used;
        if (cp < 0x80u) {
            // 5x7 字模覆盖可打印 ASCII;控制字符不画,算不支持。
            if (cp < 0x20u || cp == 0x7Fu) {
                return false;
            }
            continue;
        }
        if (cjk_glyph(cp) == NULL) {
            return false;
        }
    }
    return true;
}

int render_text_utf8_width(const char *s, int scale)
{
    if (s == NULL || scale < 1) {
        return 0;
    }
    if (scale > 8) {
        scale = 8;
    }
    int width = 0;
    for (const char *p = s; *p != '\0';) {
        uint32_t cp = 0;
        const int used = utf8_next(p, &cp);
        p += used;
        width += (cp < 0x80u) ? 6 * scale : RENDER_CJK_WIDTH;
    }
    return width;
}

// 画一个 16x16 字形;scale 只影响垂直对齐(让中英混排的基线看起来一致)。
static void draw_cjk(uint16_t *px, int buf_w, int buf_h, int x, int y, int scale,
                     const uint8_t *glyph, uint16_t fg, uint16_t bg)
{
    // 5x7 文本在 scale=1 时占 7 行,中文占 16 行:把中文字形下移,使两种字的
    // 视觉中心对齐,而不是让中文往顶上飘。
    const int top = y - (RENDER_CJK_HEIGHT - 7 * scale) / 2;
    for (int gy = 0; gy < RENDER_CJK_HEIGHT; gy++) {
        const int yy = top + gy;
        if (yy < 0 || yy >= buf_h) {
            continue;
        }
        uint16_t *line = px + (size_t)yy * (size_t)buf_w;
        for (int gx = 0; gx < RENDER_CJK_WIDTH; gx++) {
            const int xx = x + gx;
            if (xx < 0 || xx >= buf_w) {
                continue;
            }
            const bool on = glyph != NULL && ((glyph[gy * 2 + gx / 8] >> (7 - (gx % 8))) & 1u) != 0u;
            line[xx] = on ? fg : bg;
        }
    }
}

// 缺字形兜底:空心方框。真机上看得见、host 测试里也能被拦住,比"什么都不画"诚实。
static void draw_missing(uint16_t *px, int buf_w, int buf_h, int x, int y, uint16_t fg,
                         uint16_t bg)
{
    render_fill_rect(px, buf_w, buf_h, x, y, RENDER_CJK_WIDTH, RENDER_CJK_HEIGHT, bg);
    render_fill_rect(px, buf_w, buf_h, x, y, RENDER_CJK_WIDTH, 1, fg);
    render_fill_rect(px, buf_w, buf_h, x, y + RENDER_CJK_HEIGHT - 1, RENDER_CJK_WIDTH, 1, fg);
    render_fill_rect(px, buf_w, buf_h, x, y, 1, RENDER_CJK_HEIGHT, fg);
    render_fill_rect(px, buf_w, buf_h, x + RENDER_CJK_WIDTH - 1, y, 1, RENDER_CJK_HEIGHT, fg);
}

int render_text_utf8(uint16_t *px, int buf_w, int buf_h, int x, int y, int scale, const char *s,
                     uint16_t fg, uint16_t bg)
{
    if (px == NULL || s == NULL || buf_w <= 0 || buf_h <= 0 || scale < 1) {
        return x;
    }
    if (scale > 8) {
        scale = 8;
    }
    int pen = x;
    for (const char *p = s; *p != '\0';) {
        uint32_t cp = 0;
        const int used = utf8_next(p, &cp);
        p += used;
        if (cp < 0x80u) {
            const char one[2] = {(char)cp, '\0'};
            render_text(px, buf_w, buf_h, pen, y, scale, one, fg, bg);
            pen += 6 * scale;
            continue;
        }
        const uint8_t *glyph = cjk_glyph(cp);
        if (glyph == NULL) {
            draw_missing(px, buf_w, buf_h, pen, y - (RENDER_CJK_HEIGHT - 7 * scale) / 2, fg, bg);
        } else {
            draw_cjk(px, buf_w, buf_h, pen, y, scale, glyph, fg, bg);
        }
        pen += RENDER_CJK_WIDTH;
    }
    return pen;
}

int render_text_utf8_centered(uint16_t *px, int buf_w, int buf_h, int y, int scale, const char *s,
                              uint16_t fg, uint16_t bg)
{
    if (px == NULL || s == NULL || buf_w <= 0) {
        return 0;
    }
    const int width = render_text_utf8_width(s, scale);
    int x = (buf_w - width) / 2;
    if (x < 0) {
        x = 0;
    }
    (void)render_text_utf8(px, buf_w, buf_h, x, y, scale, s, fg, bg);
    return x;
}

// ---------------------------------------------------------------------------
// 七段数码字形
// ---------------------------------------------------------------------------
#define SEG_A 0x01u
#define SEG_B 0x02u
#define SEG_C 0x04u
#define SEG_D 0x08u
#define SEG_E 0x10u
#define SEG_F 0x20u
#define SEG_G 0x40u
#define SEG_NONE 0xFFu  // 没有该字形

static uint8_t seg_mask(char c)
{
    switch (c) {
        case '0': return (uint8_t)(SEG_A | SEG_B | SEG_C | SEG_D | SEG_E | SEG_F);
        case '1': return (uint8_t)(SEG_B | SEG_C);
        case '2': return (uint8_t)(SEG_A | SEG_B | SEG_G | SEG_E | SEG_D);
        case '3': return (uint8_t)(SEG_A | SEG_B | SEG_G | SEG_C | SEG_D);
        case '4': return (uint8_t)(SEG_F | SEG_G | SEG_B | SEG_C);
        case '5': return (uint8_t)(SEG_A | SEG_F | SEG_G | SEG_C | SEG_D);
        case '6': return (uint8_t)(SEG_A | SEG_F | SEG_G | SEG_E | SEG_C | SEG_D);
        case '7': return (uint8_t)(SEG_A | SEG_B | SEG_C);
        case '8': return (uint8_t)(SEG_A | SEG_B | SEG_C | SEG_D | SEG_E | SEG_F | SEG_G);
        case '9': return (uint8_t)(SEG_A | SEG_B | SEG_C | SEG_D | SEG_F | SEG_G);
        // 几个"有字形"的辅助符号:状态栏偶尔要显示 "--" "/" 之类
        case '-': return (uint8_t)(SEG_G);
        case '_': return (uint8_t)(SEG_D);
        case ' ': return (uint8_t)(0u);
        default: return (uint8_t)(SEG_NONE);
    }
}

bool render_digit_7seg(uint16_t *px, int buf_w, int buf_h, int x, int y, int w, int h, int scale,
                       char c, uint16_t fg)
{
    if (px == NULL || buf_w <= 0 || buf_h <= 0) {
        return false;
    }
    const uint8_t m = seg_mask(c);
    if (m == SEG_NONE) {
        return false;  // 无字形:调用方回退到 5x7 字体或画个占位符
    }
    if (m == 0u) {
        return true;  // 空格:占位但不画
    }
    // 太小的格子画不出可辨认的段,直接认了(不画也不报错)。
    if (w < 4 || h < 8) {
        return false;
    }

    // 线宽:按高度取 1/7,高度 14 px 时是 2 px;scale 只用来加粗,不改变格子尺寸
    // (格子尺寸已由 w/h 给出,status bar 那边自己算好)。
    int t = h / 7;
    if (t < 2) {
        t = 2;
    }
    const int t_max = (w < h ? w : h) / 3;
    if (scale > 1) {
        const int want = t * scale;
        t = (want <= t_max) ? want : t_max;
    }
    if (t > t_max) {
        t = t_max;
    }
    if (t < 2) {
        t = 2;
    }
    if (t >= w / 2 || t >= h / 2) {
        return false;  // 段太粗会糊成一格
    }

    const int gap = (t >= 3) ? 1 : 0;  // 段之间留 1 px 缝,只有够粗时才留
    const int hh = h / 2;
    const int y_mid = y + hh - t / 2;  // 中间横段(G)上沿

    if ((m & SEG_A) != 0u) {
        render_fill_rect(px, buf_w, buf_h, x + t, y, w - 2 * t, t, fg);
    }
    if ((m & SEG_G) != 0u) {
        render_fill_rect(px, buf_w, buf_h, x + t, y_mid, w - 2 * t, t, fg);
    }
    if ((m & SEG_D) != 0u) {
        render_fill_rect(px, buf_w, buf_h, x + t, y + h - t, w - 2 * t, t, fg);
    }

    // 上半部竖段:F(左上) / B(右上)
    const int v_top_y = y + t + gap;
    const int v_top_h = (y_mid - gap) - v_top_y;
    if (v_top_h > 0) {
        if ((m & SEG_F) != 0u) {
            render_fill_rect(px, buf_w, buf_h, x, v_top_y, t, v_top_h, fg);
        }
        if ((m & SEG_B) != 0u) {
            render_fill_rect(px, buf_w, buf_h, x + w - t, v_top_y, t, v_top_h, fg);
        }
    }

    // 下半部竖段:E(左下) / C(右下)
    const int v_bot_y = y_mid + t + gap;
    const int v_bot_h = (y + h - t - gap) - v_bot_y;
    if (v_bot_h > 0) {
        if ((m & SEG_E) != 0u) {
            render_fill_rect(px, buf_w, buf_h, x, v_bot_y, t, v_bot_h, fg);
        }
        if ((m & SEG_C) != 0u) {
            render_fill_rect(px, buf_w, buf_h, x + w - t, v_bot_y, t, v_bot_h, fg);
        }
    }

    return true;
}
