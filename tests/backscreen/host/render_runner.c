// tests/backscreen/host/render_runner.c
// 渲染数学与电源策略的 PC 侧夹具:只链接 render.c 与 power_guard.c,
// 这两个文件不碰 ESP-IDF,所以能在没有硬件的机器上直接验证。
//
// 用法:
//   render_runner width <scale> <text>      输出 render_text_width 的返回值
//   render_runner mask <y0> <rows>          在 240xrows 缓冲上跑圆角遮罩,打印统计
//   render_runner fill <x> <y> <w> <h>      在 240x20 缓冲上填充矩形,打印四角与中心像素
//   render_runner text <x> <y> <scale> <c>  写一个字符,打印点亮的像素数
//   render_runner utf8 <scale> <cp-hex>...  用 render_text_utf8 画码点序列,打印宽度与像素数
//   render_runner cap <soc> <fps_max>       输出电源策略的四个判定
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "power.h"
#include "render.h"

#define BUF_W RENDER_PANEL_W

static uint16_t s_buf[BUF_W * 320];

static int cmd_width(int argc, char **argv) {
    if (argc < 4) return 2;
    printf("%d\n", render_text_width(argv[3], atoi(argv[2])));
    return 0;
}

static int cmd_mask(int argc, char **argv) {
    if (argc < 4) return 2;
    const int y0 = atoi(argv[2]);
    const int rows = atoi(argv[3]);
    if (rows < 1 || rows > 320) return 2;
    for (int i = 0; i < BUF_W * rows; i++) s_buf[i] = RENDER_WHITE;
    const bool changed = render_mask_corners(s_buf, BUF_W, rows, y0);

    int black = 0;
    for (int i = 0; i < BUF_W * rows; i++) {
        if (s_buf[i] == RENDER_BLACK) black++;
    }
    // 采样:左上角(0,0)、上边中点在首行、正中间、右下角
    const uint16_t p00 = s_buf[0];
    const uint16_t pmid_top = s_buf[BUF_W / 2];
    const uint16_t pmid = s_buf[(rows / 2) * BUF_W + BUF_W / 2];
    const uint16_t plast = s_buf[BUF_W * rows - 1];
    printf("changed=%d black=%d p00=%u pmid_top=%u pmid=%u plast=%u\n", changed ? 1 : 0, black,
           (unsigned)p00, (unsigned)pmid_top, (unsigned)pmid, (unsigned)plast);
    return 0;
}

static int cmd_fill(int argc, char **argv) {
    if (argc < 6) return 2;
    const int x = atoi(argv[2]), y = atoi(argv[3]), w = atoi(argv[4]), h = atoi(argv[5]);
    for (int i = 0; i < BUF_W * 20; i++) s_buf[i] = RENDER_PAPER;
    render_fill_rect(s_buf, BUF_W, 20, x, y, w, h, RENDER_INK);
    int ink = 0;
    for (int i = 0; i < BUF_W * 20; i++) {
        if (s_buf[i] == RENDER_INK) ink++;
    }
    printf("ink=%d\n", ink);
    return 0;
}

static int cmd_text(int argc, char **argv) {
    if (argc < 6) return 2;
    const int x = atoi(argv[2]), y = atoi(argv[3]), scale = atoi(argv[4]);
    const char c = argv[5][0];
    for (int i = 0; i < BUF_W * 20; i++) s_buf[i] = RENDER_PAPER;
    char s[2] = {c, 0};
    render_text(s_buf, BUF_W, 20, x, y, scale, s, RENDER_INK, RENDER_PAPER);
    int ink = 0;
    for (int i = 0; i < BUF_W * 20; i++) {
        if (s_buf[i] == RENDER_INK) ink++;
    }
    printf("ink=%d\n", ink);
    return 0;
}

// Windows 下 argv 是按 ANSI 代码页传进来的,中文直接写进命令行会被转码坏掉;
// 所以命令行只收码点(十六进制),在这里拼成 UTF-8,与固件里的字面量编码一致。
static int encode_utf8(uint32_t cp, char *out) {
    if (cp < 0x80u) {
        out[0] = (char)cp;
        return 1;
    }
    if (cp < 0x800u) {
        out[0] = (char)(0xC0u | (cp >> 6));
        out[1] = (char)(0x80u | (cp & 0x3Fu));
        return 2;
    }
    if (cp < 0x10000u) {
        out[0] = (char)(0xE0u | (cp >> 12));
        out[1] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
        out[2] = (char)(0x80u | (cp & 0x3Fu));
        return 3;
    }
    out[0] = (char)(0xF0u | (cp >> 18));
    out[1] = (char)(0x80u | ((cp >> 12) & 0x3Fu));
    out[2] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
    out[3] = (char)(0x80u | (cp & 0x3Fu));
    return 4;
}

// 在 240x40 缓冲上以 y=20 画一行文本:16 px 的中文字形整块落在缓冲内,
// 于是 ink 就是字形本身的像素数,不受裁切影响(缺字兜底框正好 60 个像素)。
static int cmd_utf8(int argc, char **argv) {
    if (argc < 4) return 2;
    const int scale = atoi(argv[2]);
    char s[256];
    size_t n = 0;
    for (int i = 3; i < argc && n + 5 < sizeof(s); i++) {
        n += (size_t)encode_utf8((uint32_t)strtoul(argv[i], NULL, 16), s + n);
    }
    s[n] = '\0';
    const int rows = 40;
    for (int i = 0; i < BUF_W * rows; i++) s_buf[i] = RENDER_PAPER;
    const int right =
        render_text_utf8(s_buf, BUF_W, rows, 0, 20, scale, s, RENDER_INK, RENDER_PAPER);
    int ink = 0;
    for (int i = 0; i < BUF_W * rows; i++) {
        if (s_buf[i] == RENDER_INK) ink++;
    }
    printf("width=%d right=%d ink=%d\n", render_text_utf8_width(s, scale), right, ink);
    return 0;
}

static int cmd_cap(int argc, char **argv) {
    if (argc < 4) return 2;
    const int soc = atoi(argv[2]);
    const unsigned fps_max = (unsigned)atoi(argv[3]);
    printf("cap=%u needs_charge=%d should_blank=%d should_blank_linked=%d report_same=%d report_diff=%d\n",
           (unsigned)power_guard_fps_cap(soc, fps_max), power_guard_needs_charge(soc) ? 1 : 0,
           power_guard_should_blank(soc, false) ? 1 : 0, power_guard_should_blank(soc, true) ? 1 : 0,
           power_guard_should_report(soc, soc) ? 1 : 0,
           power_guard_should_report(soc, soc - 1) ? 1 : 0);
    return 0;
}

int main(int argc, char **argv) {
    if (argc < 2) return 2;
    const char *cmd = argv[1];
    if (strcmp(cmd, "width") == 0) return cmd_width(argc, argv);
    if (strcmp(cmd, "mask") == 0) return cmd_mask(argc, argv);
    if (strcmp(cmd, "fill") == 0) return cmd_fill(argc, argv);
    if (strcmp(cmd, "text") == 0) return cmd_text(argc, argv);
    if (strcmp(cmd, "utf8") == 0) return cmd_utf8(argc, argv);
    if (strcmp(cmd, "cap") == 0) return cmd_cap(argc, argv);
    fprintf(stderr, "bad command\n");
    return 2;
}
