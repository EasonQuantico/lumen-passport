// components/render/include/render_panel.h
// 面板直写:把协议条带或 UI 像素推到 ST7789P3,并在四角做 30 px 圆角遮罩。
//
// 为什么不用 LVGL:BSP 的 LVGL 层会为整屏帧缓冲 + 刷新任务占 24 KB 静态池,而本应用
// 的画面完全由手机推送,设备只需要"收到一段就画一段"。跳过 LVGL 省下内存,也顺带
// 省掉 bsp_lvgl_lock() 这层线程约束。
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

// 1 = 推送前交换 RGB565 高低字节(多数 ST7789 接线需要)。
// 如果烧录后颜色整体错乱(如红蓝互换/发紫),把它改成 0 再编译;
// 也可以用编译选项 -DRENDER_PANEL_BYTE_SWAP=0 覆盖(方便不改源码做对比实验)。
#ifndef RENDER_PANEL_BYTE_SWAP
#define RENDER_PANEL_BYTE_SWAP 1
#endif

#define RENDER_PANEL_SCRATCH_ROWS 20

// 取面板句柄并准备内部缓冲。必须在 bsp_display_init() 之后调用。
esp_err_t render_panel_init(void);

// 240×20 像素的可复用缓冲(供开机屏、状态栏绘制)。只读长度用 render_panel_scratch_rows()。
uint16_t *render_panel_scratch(void);
int render_panel_scratch_rows(void);

// 把 scratch 里前 rows 行推到面板 y0 起始处(含圆角遮罩)。rows <= 20。
esp_err_t render_panel_push_scratch(int y0, int rows);

// 把 scratch 前 w*rows 像素(w 步长紧密排布)推到面板 (x0, y0) 起的区域。
// 用于右侧信息列/左下提示条这类"整宽之外"的区域;压到圆角时按 x0 精确遮罩。
esp_err_t render_panel_push_scratch_rect(int x0, int y0, int w, int rows);

// 3:4 取景面条带直写:payload 是 180 列 RGB565 小端字节流,y0 从 RENDER_VIEW_Y 起。
// 只写左侧预览面,不碰右侧信息列;左上/左下圆角按 x0=0 遮罩。
esp_err_t render_panel_push_view(const uint8_t *payload, int y0, int rows);

// 协议条带直写:payload 是 RGB565 小端字节流,w 必须为 240。含圆角遮罩。
// 落在圆角区的条带会先拷进 scratch 再遮罩,其余情况零拷贝直推。
esp_err_t render_panel_push_band(const uint8_t *payload, int y0, int rows);

// 整屏填充一个颜色(用于开机前的清屏)。
esp_err_t render_panel_clear(uint16_t color);

// 背光 0..100。
esp_err_t render_panel_backlight(uint8_t percent);

// 统计:实际推了多少次面板、因遮罩而多花了一次拷贝的次数。
uint32_t render_panel_push_count(void);
uint32_t render_panel_mask_copy_count(void);
