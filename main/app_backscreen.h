// main/app_backscreen.h
// 「手机当背屏」应用主体:持有 link/render/power 三者的状态机。
#pragma once

#include <stdbool.h>

#include "bsp_button.h"
#include "esp_err.h"

// 生成设备 ID、令牌、AP 名/密码,启动链路与轮询任务,画开机页。
// 必须在 bsp_i2c_init / bsp_display_init / bsp_battery_init 之后调用。
esp_err_t app_backscreen_start(void);

// 按键事件转发(main.c 的按键回调只做入队,真正处理在这里)。
void app_backscreen_on_button(bsp_btn_t btn, bsp_btn_ev_t ev);

// 长按 OK:收尾(bye → 关屏 → 停轮询)后进入 deep sleep,由 RTC 定时唤醒。
void app_backscreen_sleep_now(void);
