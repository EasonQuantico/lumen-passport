// components/link/src/link_internal.h
// link.c 与三个传输实现之间的内部契约。对外只用 include/link.h。
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"
#include "link.h"

typedef enum {
    LINK_TRANSPORT_WS = 0,
    LINK_TRANSPORT_USB = 1,
    LINK_TRANSPORT_BLE = 2,
    LINK_TRANSPORT_COUNT = 3,
} link_transport_t;

// ---- 由 link.c 提供,传输层调用 -------------------------------------------
// 一帧(已剥掉传输层封装)进来;内部按 validation_order 校验、查序号、限速。
void link_ingest_frame(link_transport_t t, const uint8_t *data, size_t len);
// 一条控制面 JSON 文本进来(hello/state/ack/bye 或未知类型)。
void link_ingest_ctrl(link_transport_t t, const char *json, size_t len);
// 传输层检测到客户端连上 / 断开。
void link_notify_connected(link_transport_t t);
void link_notify_disconnected(link_transport_t t);
bool link_session_open(void);
const link_config_t *link_get_config(void);

// ---- 由各传输实现 --------------------------------------------------------
esp_err_t link_ws_start(const link_config_t *cfg);
void link_ws_stop(void);
esp_err_t link_ws_send_text(const char *json, size_t len);
bool link_ws_client_connected(void);
uint16_t link_ws_port(void);
bool link_ws_is_https(void);
int link_ws_rssi(void);

esp_err_t link_usb_start(const link_config_t *cfg);
void link_usb_stop(void);
esp_err_t link_usb_send_text(const char *json, size_t len);
bool link_usb_client_connected(void);

esp_err_t link_ble_start(const link_config_t *cfg);
void link_ble_stop(void);
esp_err_t link_ble_send_text(const char *json, size_t len);
bool link_ble_client_connected(void);
