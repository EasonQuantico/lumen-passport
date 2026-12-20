// components/render/include/render.h
// 面板绘制:圆角遮罩、矩形填充、5x7 文本。全部是纯函数,只认一块 RGB565 缓冲,
// 不 include ESP-IDF,因此可以在 PC 上跑测试(firmware/tests)。
//
// 屏幕分工(与 M0 §2 的 S2 语义一致):
//   y = 0   .. 19   状态栏,归设备所有(LUMEN 字标/REC/帧率/电量),手机不写这一块
//   x = 0   .. 179, y = 20 .. 259   3:4 取景面,手机按条带写(6 条 × 40 行)
//   x = 180 .. 239, y = 20 .. 259   信息列,归设备所有(当前滤镜名/序号/强度/模式)
//   x = 0   .. 239, y = 260 .. 279  胶卷边码带(设备)
//   x = 0   .. 239, y = 280 .. 319  提示带(设备,两行中文键位/状态)
// 屏幕四角是 30 px 圆角,圆角外的像素永远保持纯黑。
#pragma once

#include <stdbool.h>
#include <stdint.h>

#define RENDER_PANEL_W 240
#define RENDER_PANEL_H 320
#define RENDER_RADIUS 30

#define RENDER_STATUS_H 20

// 3:4 取景面(与手机端 3:4 取景一致):左侧竖幅预览 + 右侧信息列 + 底部两条设备区。
//   状态栏   x = 0   .. 239, y = 0   .. 19    (20 行,字标/链路/REC/帧率/电量)
//   预览面   x = 0   .. 179, y = 20  .. 259   (180x240, 正好 3:4)
//   信息列   x = 180 .. 239, y = 20  .. 259   (60x240, 滤镜名/序号/强度/模式/键位)
//   边码带   x = 0   .. 239, y = 260 .. 279   (20 行,片基边码:片名/模式/胶卷/画幅/帧号)
//   提示带   x = 0   .. 239, y = 280 .. 319   (40 行,两行键位与状态提示,中文放得下)
// 面板仍是 240x320;手机只写预览面,其余三块永远归设备,任何一方都不许整条推屏。
#define RENDER_VIEW_X 0
#define RENDER_VIEW_Y RENDER_STATUS_H
#define RENDER_VIEW_W 180
#define RENDER_VIEW_H 240
#define RENDER_VIEW_BOTTOM (RENDER_VIEW_Y + RENDER_VIEW_H)
#define RENDER_INFO_X RENDER_VIEW_W
#define RENDER_INFO_W (RENDER_PANEL_W - RENDER_INFO_X)
#define RENDER_INFO_Y RENDER_STATUS_H
#define RENDER_INFO_H (RENDER_VIEW_BOTTOM - RENDER_INFO_Y)
#define RENDER_CAPTION_Y RENDER_VIEW_BOTTOM
#define RENDER_CAPTION_H 20
#define RENDER_HINT_Y (RENDER_CAPTION_Y + RENDER_CAPTION_H)
#define RENDER_HINT_H (RENDER_PANEL_H - RENDER_HINT_Y)

// 一条"大条带"的行数。3:4 取景面 240 行拆成 6 条 40 行的条带:每条 180*40*2 =
// 14,400 B,压在 WS 单帧上限(16,384)以内,而每帧的 TLS 记录/协议头开销只有更小
// 条带的一半 —— 帧率卡在"每带一次 TLS 写"上,条带变大是把它摊薄的主要手段。
// 注意:push_view 收到 40 行时会按 20 行(RENDER_PANEL_SCRATCH_ROWS)再分块推屏,
// 因为 scratch 缓冲只有 240x20 像素。
#define RENDER_VIEW_BAND_ROWS 40
#define RENDER_VIEW_BANDS (RENDER_VIEW_H / RENDER_VIEW_BAND_ROWS)

// 中文点阵的度量:16x16,且 draw_cjk() 会把它相对行框上移 (16-7*scale)/2 行做基线
// 对齐。文字绘制必须知道这个上移量,否则贴条带顶端的中文会被切掉上部。
#define RENDER_CJK_WIDTH 16
#define RENDER_CJK_HEIGHT 16

#define RENDER_BLACK 0x0000u
#define RENDER_WHITE 0xFFFFu

// RGB565 小端像素值(高位在前的高 5/6/5 位)。
#define RENDER_RGB565(r, g, b) \
    ((uint16_t)((((uint16_t)(r) & 0xF8u) << 8) | (((uint16_t)(g) & 0xFCu) << 3) | (((uint16_t)(b) & 0xF8u) >> 3)))

// 常用色:状态栏与开机屏只从这里取,避免各处硬编码。
#define RENDER_INK RENDER_RGB565(24, 26, 32)
#define RENDER_PAPER RENDER_RGB565(238, 240, 244)
#define RENDER_ACCENT RENDER_RGB565(64, 190, 120)
#define RENDER_WARN RENDER_RGB565(232, 176, 64)
#define RENDER_ERROR RENDER_RGB565(220, 88, 84)

// 把 buf(宽 buf_w、高 buf_h,左上角对应面板 (x0, y0))落在 30 px 圆角之外的像素涂黑。
// 只处理与顶部/底部 30 行相交、且水平方向压到圆角带的区域,其余直接返回 false。
// 老接口等价于 x0 = 0。
// 一行字只归一条条带：返回包含"行顶 y"的那条条带的起始行(y < 0 时向下取整)。
// 调用方(app_screen.c)用 band == render_band_start_of(y, rows) 判断"这行该不该我画"，
// 否则条带外的行会被各自的夹取逻辑拉回带内，同一行就在每条带里各画一遍。
static inline int render_band_start_of(int y, int rows) {
    if (rows <= 0) return -1;
    if (y >= 0) return (y / rows) * rows;
    return -(((-y + rows - 1) / rows) * rows);
}

bool render_mask_corners(uint16_t *px, int buf_w, int buf_h, int y0);
bool render_mask_corners_at(uint16_t *px, int buf_w, int buf_h, int x0, int y0);

// 文本:字模 5x7,scale 为整数放大倍数(1..3)。字符集 = 可打印 ASCII。
// 超出缓冲的像素被裁掉,不越界写。
int render_text_width(const char *s, int scale);
void render_fill_rect(uint16_t *px, int buf_w, int buf_h, int x, int y, int w, int h,
                      uint16_t color);
void render_text(uint16_t *px, int buf_w, int buf_h, int x, int y, int scale, const char *s,
                 uint16_t fg, uint16_t bg);
// 水平居中,返回实际起始 x。
int render_text_centered(uint16_t *px, int buf_w, int buf_h, int y, int scale, const char *s,
                         uint16_t fg, uint16_t bg);

// UTF-8 文本:ASCII 沿用上面的 5x7 字模(scale 生效),非 ASCII 走 16x16 点阵
// (components/render/src/font_cjk_data.c,由 tools/backscreen/gen_cjk_font.py 从
// 界面字符串生成)。中文固定 16x16,不随 scale 放大。
// 缺字形时画一个空心方框,并在 host 测试 test_font_coverage.py 里被拦下来。
int render_text_utf8_width(const char *s, int scale);
// 返回绘制到的右边界 x(便于接续排版)。
int render_text_utf8(uint16_t *px, int buf_w, int buf_h, int x, int y, int scale, const char *s,
                     uint16_t fg, uint16_t bg);
// 水平居中,返回实际起始 x。
int render_text_utf8_centered(uint16_t *px, int buf_w, int buf_h, int y, int scale, const char *s,
                              uint16_t fg, uint16_t bg);

// 这串 UTF-8 能不能完整画出来:ASCII 可打印字符全部支持,非 ASCII 必须在点阵表里。
// 设备用它决定"显示手机送来的滤镜名"还是"退回序号",免得屏上出现一排空心方框。
bool render_text_utf8_supported(const char *s);

// 7 段数码字形(0-9 + 若干符号),用于状态栏的两位帧率显示。返回 false 表示该字符无字形。
bool render_digit_7seg(uint16_t *px, int buf_w, int buf_h, int x, int y, int w, int h, int scale,
                       char c, uint16_t fg);
