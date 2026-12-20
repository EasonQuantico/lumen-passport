/* tests/backscreen/stub/esp_err.h
 *
 * host 测试用的极简 esp_err.h。真机构建时 IDF 会提供真的头文件(它排在
 * include 搜索路径更前面),这里的版本只为了让「纯逻辑层」在没有 ESP-IDF 的
 * 机器上也能编译 -- 因此只放被那些源文件真正用到的符号。
 */
#pragma once

typedef int esp_err_t;

#define ESP_OK 0
#define ESP_FAIL -1

#define ESP_ERR_NO_MEM 0x101
#define ESP_ERR_INVALID_ARG 0x102
#define ESP_ERR_INVALID_STATE 0x103
#define ESP_ERR_INVALID_SIZE 0x104
#define ESP_ERR_NOT_FOUND 0x105
#define ESP_ERR_NOT_SUPPORTED 0x106
#define ESP_ERR_TIMEOUT 0x107
#define ESP_ERR_INVALID_CRC 0x108

#define ESP_ERROR_CHECK(x) (void)(x)
const char *esp_err_to_name(esp_err_t err);
