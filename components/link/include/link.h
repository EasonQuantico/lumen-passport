// components/link/include/link.h
// 链路层对外接口:Wi-Fi AP + WebSocket(数据面)、BLE 控制面、USB Serial/JTAG 回环。
//
// 分工:
//   - 解帧/序号/限速判定在 link_proto.c(纯逻辑,host 可测);
//   - 本文件背后是 IDF 胶水(link.c + link_ws.c + link_ble.c + link_usb.c);
//   - 上层(app)只管:收到一帧就画,收到控制面就应答。
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"
#include "link_proto.h"

#define LINK_PORT_DEFAULT 8080
#define LINK_HTTPS_PORT_DEFAULT 443
#define LINK_AP_CHANNEL 6
#define LINK_AP_IP "192.168.4.1"
// 单二维码架构:Wi-Fi 入网后,用户只需打开这个固定域名。设备 DNS 把该域名
// 解析到 LINK_AP_IP,HTTP 80 再跳到 HTTPS;不再依赖第二个网页二维码。
#define LINK_WEB_HOST "lut.passport"

typedef struct {
    char device_id[16];   // 8 个十六进制字符
    char fw_ver[24];
    char token[20];       // 16 个十六进制字符(hello 里出现,屏上会显示)
    char ap_ssid[32];     // "Passport-XXXX"
    char ap_pass[16];     // 8 个字符,WPA2 下限
    uint16_t port;
    bool enable_ble;      // CONFIG_BT_ENABLED 为 0 时会被强制关掉
    bool enable_usb;      // USB Serial/JTAG 回环
} link_config_t;

typedef void (*link_frame_cb_t)(const link_frame_t *frame, void *user);
typedef void (*link_ctrl_cb_t)(const char *json, size_t len, void *user);
typedef void (*link_event_cb_t)(void *user);

typedef struct {
    link_frame_cb_t on_frame;      // 已通过结构校验、序号校验与限速的帧
    link_ctrl_cb_t on_ctrl;        // 已通过 hello 校验后的控制面消息(原样给出)
    link_event_cb_t on_connect;    // 有客户端连上(尚未 hello)
    link_event_cb_t on_disconnect; // 客户端断开
    void *user;
} link_callbacks_t;

typedef struct {
    uint32_t frames;      // 成功交给上层的帧数
    uint32_t dropped;     // 因限速被丢掉的帧数
    uint32_t seq_errors;  // ERR_SEQ 次数
    uint32_t bad_frames;  // 其它结构错误次数
} link_stats_t;

// 初始化 Wi-Fi AP、HTTP/WS 服务与可选的两个控制面。串口日志会打印 AP 名/密码/令牌。
esp_err_t link_start(const link_config_t *cfg, const link_callbacks_t *cbs);
void link_stop(void);

bool link_connected(void);
const link_config_t *link_get_config(void);
const char *link_ap_ip(void);
uint16_t link_port(void);
bool link_is_https(void);  // 实际服务是否为 TLS;启动失败回退 HTTP 时为 false
int link_rssi_dbm(void);   // 无客户端时返回 0

// 手机页面版本(hello 的 caps.page)。固件期望 LINK_PAGE_VER,更旧就在状态栏
// 闪 "UPD" 提示用户刷新(浏览器缓存里的旧页面可能还在用旧条带几何)。
// 返回 0 表示旧页面没报 / 当前没有会话。
int link_client_page_version(void);
#define LINK_PAGE_VER 4  // 与 components/link/www/index.html 的 PAGE_VER 保持一致

// 向上游发一条控制面 JSON(text 帧 / BLE notify / USB 行)。
esp_err_t link_send_text(const char *json, size_t len);

link_stats_t link_get_stats(void);
void link_reset_stats(void);

// 帧率上限由 app 根据电量决定;0 表示暂停接收。默认 10。
void link_set_fps_cap(uint32_t fps);
uint32_t link_fps(void);
