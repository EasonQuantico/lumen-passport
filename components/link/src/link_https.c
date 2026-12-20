// components/link/src/link_https.c
// 只负责“用自签名证书起一个 TLS httpd”这一件事。
//
// 单独成文件的原因很实际:esp_https_server.h 会经 mbedTLS/esp_rom 拉进 ets_sys.h,
// 那里的枚举常量 OK 与本仓库 passport_protocol.h 的 passport_err_t::OK 同名,
// 在同一个翻译单元里会直接编译失败。把 TLS 头关在这里,link_ws.c 就仍然只依赖
// esp_http_server.h,协议层的命名不用为了一个枚举去改。
#include "link_https.h"

#include <stddef.h>
#include <stdint.h>

#include "esp_https_server.h"
#include "esp_log.h"

static const char *TAG = "link_https";

// CMake 的 EMBED_TXTFILES 生成符号;_binary_<文件名>_start/end。
extern const uint8_t server_crt_start[] asm("_binary_server_crt_start");
extern const uint8_t server_crt_end[] asm("_binary_server_crt_end");
extern const uint8_t server_key_start[] asm("_binary_server_key_start");
extern const uint8_t server_key_end[] asm("_binary_server_key_end");

esp_err_t link_https_start(void **out_handle, uint16_t port) {
    if (out_handle == NULL) return ESP_ERR_INVALID_ARG;
    *out_handle = NULL;

    httpd_ssl_config_t sc = HTTPD_SSL_CONFIG_DEFAULT();
    sc.servercert = server_crt_start;
    sc.servercert_len = (size_t)(server_crt_end - server_crt_start);
    sc.prvtkey_pem = server_key_start;
    sc.prvtkey_len = (size_t)(server_key_end - server_key_start);
    sc.port_secure = port;
    // 只留"1 个监听 + 1 条客户端"。原因不是内存,而是并发 TLS:
    // 手机浏览器在页面加载后会自己发起一批额外连接(连通性探测、图标、重试),
    // 每多一条连接就等于在 WS 正在解密记录的同时再做一次 TLS 握手。实测
    // 纯 WebSocket 客户端连推 60 s 零错误;换成 Chrome 推流则平均每 6 s 出现
    // 一次 `esp-tls-mbedtls: read error :-0x7100`(随后 httpd_ws 把残留字节当
    // 帧头,报 "WS frame is not properly masked" 并断开)。名额给满 + 关闭
    // LRU 回收:多出来的连接直接关在 accept 阶段,谁也不去动那条实时画面。
    sc.httpd.max_open_sockets = 2;
    // 槽位被占满(上一次页面没正常关闭)时让 httpd 回收最久不用的连接:
    // 否则手机重新打开页面会一直卡在 TLS 握手,直到 lwIP 自身超时。
    sc.httpd.lru_purge_enable = true;
    sc.httpd.stack_size = 8192;

    httpd_handle_t server = NULL;
    const esp_err_t err = httpd_ssl_start(&server, &sc);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "httpd_ssl_start(%u) 失败: %s", (unsigned)port, esp_err_to_name(err));
        return err;
    }
    *out_handle = (void *)server;
    return ESP_OK;
}

void link_https_stop(void *handle) {
    if (handle == NULL) return;
    const esp_err_t err = httpd_ssl_stop((httpd_handle_t)handle);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "httpd_ssl_stop: %s", esp_err_to_name(err));
    }
}
