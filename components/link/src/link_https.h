// components/link/src/link_https.h
// TLS httpd 的极小封装:把 esp_https_server.h 限制在一个翻译单元里,
// 避免它的 ets_sys.h 枚举 OK 和 passport_protocol.h 的 OK 撞名。
#pragma once

#include <stdint.h>

#include "esp_err.h"

esp_err_t link_https_start(void **out_handle, uint16_t port);
void link_https_stop(void *handle);
