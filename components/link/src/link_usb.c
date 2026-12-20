// components/link/src/link_usb.c
// USB Serial/JTAG 回环:电脑插上线就能当第二个数据面(调试用,不需要 Wi-Fi)。
//
// 分帧:2 字节小端长度前缀 + N 字节负载。负载首字节是 '{'(0x7B)当控制面 JSON,
// 否则当二进制帧。选长度前缀而不是换行分隔,是因为二进制帧里必然出现 0x0A,
// 换行分帧在数据面上没法用。
//
// 注意(实机必读):本板控制台也走 USB Serial/JTAG(GPIO18/19),驱动安装后控制台
// 输出与我们的写会共享同一个端点。cfg->enable_usb 默认应为关;打开时串口日志可能
// 混进数据流,靠长度前缀还能对齐,但日志会变成噪声。
#include "link_internal.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "driver/usb_serial_jtag.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "plog.h"

static const char *TAG = "link_usb";

// 负载上限与 WS 侧同一口径:24 B 头 + 16 KB 载荷
#define USB_FRAME_MAX ((size_t)PASSPORT_PROTO_HEADER_SIZE + (size_t)PASSPORT_PROTO_MAX_PAYLOAD)
#define USB_READ_CHUNK 256
#define USB_CLIENT_TIMEOUT_US (5 * 1000 * 1000)
#define USB_TASK_STACK 4096
#define USB_TASK_PRIO 4
#define USB_LEN_PREFIX 2

// 解帧状态机
typedef enum {
    USB_ST_LEN = 0,  // 正在收 2 字节长度前缀
    USB_ST_BODY,     // 正在收负载
    USB_ST_DROP,     // 长度非法,丢弃声明的那段字节以重新对齐
} usb_state_t;

static bool s_started;
static TaskHandle_t s_task;
static SemaphoreHandle_t s_tx_lock;     // 串行化写(前缀 + 负载不能被别的任务插进来)
static volatile bool s_stop_req;        // 请求任务自己退出
static volatile int64_t s_last_rx_us;   // 最近一次读到数据的时间

static usb_state_t s_state;
static uint8_t s_lenbuf[USB_LEN_PREFIX];
static size_t s_lengot;
static size_t s_need;    // 声明的负载长度
static size_t s_got;     // 已收负载字节
static uint32_t s_drop;  // USB_ST_DROP 还要丢多少字节
static uint8_t *s_rx;  // 收帧缓冲:start 时一次性分配,stop 时释放。
                       // 之所以不设成静态数组:USB 默认是关的,常驻 16 KB 太贵
                       // (C3 无 PSRAM)。它只在启动路径分配,不在收帧热路径分配。

// ---------------------------------------------------------------------------
// 分发
// ---------------------------------------------------------------------------

static void usb_dispatch(const uint8_t *buf, size_t len) {
    if (len == 0) return;
    // 首字节是 '{' 就当控制面文本;JSON 一定以 '{' 开头,二进制帧首字节是 magic 'F'(0x46)
    if (buf[0] == (uint8_t)'{') {
        link_ingest_ctrl(LINK_TRANSPORT_USB, (const char *)buf, len);
    } else {
        link_ingest_frame(LINK_TRANSPORT_USB, buf, len);
    }
}

// 把读到的字节喂进状态机。允许任意切分:一次读可以只含半个长度前缀,
// 也可以横跨三条消息。
static void usb_feed(const uint8_t *p, size_t n) {
    if (s_rx == 0) {  // 没装好缓冲(不该发生):丢弃并复位,别往空指针里写
        s_state = USB_ST_LEN;
        s_lengot = 0;
        s_got = 0;
        s_need = 0;
        s_drop = 0;
        return;
    }
    size_t i = 0;
    while (i < n) {
        switch (s_state) {
            case USB_ST_LEN:
                s_lenbuf[s_lengot++] = p[i++];
                if (s_lengot < USB_LEN_PREFIX) break;
                s_need = (size_t)s_lenbuf[0] | ((size_t)s_lenbuf[1] << 8);
                s_lengot = 0;
                if (s_need == 0) {
                    // 空负载:没有可交付的东西,直接回长度态
                    s_state = USB_ST_LEN;
                } else if (s_need > USB_FRAME_MAX) {
                    // 声明长度超限:这个长度不可信,把声明的这段丢完再找下一个前缀
                    PLOGW(TAG, "长度前缀非法(%u),丢弃并对齐", (unsigned)s_need);
                    s_drop = (uint32_t)s_need;  // u16 上限 65535,不会溢出
                    s_state = USB_ST_DROP;
                } else {
                    s_got = 0;
                    s_state = USB_ST_BODY;
                }
                break;

            case USB_ST_BODY: {
                const size_t room = s_need - s_got;
                size_t take = n - i;
                if (take > room) take = room;
                if (take == 0) {  // 理论上到不了,防御性复位,避免死循环
                    s_state = USB_ST_LEN;
                    s_got = 0;
                    break;
                }
                memcpy(&s_rx[s_got], &p[i], take);
                s_got += take;
                i += take;
                if (s_got == s_need) {
                    // 文本消息的解析器按 C 字符串看,补结尾 0(缓冲特意多留了 1 字节)
                    s_rx[s_need] = '\0';
                    usb_dispatch(s_rx, s_need);
                    s_got = 0;
                    s_need = 0;
                    s_state = USB_ST_LEN;
                }
                break;
            }

            case USB_ST_DROP: {
                size_t take = n - i;
                if (take > (size_t)s_drop) take = (size_t)s_drop;
                if (take == 0) {
                    s_drop = 0;
                    s_state = USB_ST_LEN;
                    break;
                }
                i += take;
                s_drop -= (uint32_t)take;
                if (s_drop == 0) s_state = USB_ST_LEN;
                break;
            }

            default:
                s_state = USB_ST_LEN;
                s_lengot = 0;
                s_got = 0;
                s_need = 0;
                s_drop = 0;
                break;
        }
    }
}

// ---------------------------------------------------------------------------
// 收数据任务
// ---------------------------------------------------------------------------

static void usb_task(void *arg) {
    (void)arg;
    uint8_t chunk[USB_READ_CHUNK];
    PLOGI(TAG, "USB 回环任务已启动");

    for (;;) {
        if (s_stop_req) break;

        const int n = usb_serial_jtag_read_bytes(chunk, sizeof(chunk), pdMS_TO_TICKS(20));
        if (n > 0) {
            s_last_rx_us = esp_timer_get_time();
            usb_feed(chunk, (size_t)n);
        } else if (n < 0) {
            PLOGW(TAG, "USB 读失败: %d", n);
            vTaskDelay(pdMS_TO_TICKS(50));  // 别把 CPU 烧在失败循环里
        }
    }

    PLOGI(TAG, "USB 回环任务退出");
    s_task = 0;
    vTaskDelete(0);
}

// ---------------------------------------------------------------------------
// 对外接口
// ---------------------------------------------------------------------------

esp_err_t link_usb_start(const link_config_t *cfg) {
    (void)cfg;  // USB 回环不依赖配置(令牌/端口都在控制面里)
    if (s_started) return ESP_ERR_INVALID_STATE;

    usb_serial_jtag_driver_config_t dcfg = USB_SERIAL_JTAG_DRIVER_CONFIG_DEFAULT();
    dcfg.rx_buffer_size = 2048;
    dcfg.tx_buffer_size = 2048;

    esp_err_t err = usb_serial_jtag_driver_install(&dcfg);
    if (err != ESP_OK) {
        // 常见原因:控制台占了同一个端点。调用方(link.c)会降级,不影响主链路。
        PLOGE(TAG, "USB Serial/JTAG 驱动安装失败: %s", esp_err_to_name(err));
        return err;
    }

    s_tx_lock = xSemaphoreCreateMutex();
    if (s_tx_lock == 0) {
        PLOGE(TAG, "USB 发送锁创建失败");
        usb_serial_jtag_driver_uninstall();
        return ESP_ERR_NO_MEM;
    }

    // 收帧缓冲:24 B 头 + 16 KB 载荷 + 1 字节结尾 0。一次分配,之后热路径不再碰堆。
    s_rx = (uint8_t *)heap_caps_malloc(USB_FRAME_MAX + 1, MALLOC_CAP_8BIT);
    if (s_rx == 0) {
        PLOGE(TAG, "USB 收帧缓冲分配失败(%u 字节)", (unsigned)(USB_FRAME_MAX + 1));
        vSemaphoreDelete(s_tx_lock);
        s_tx_lock = 0;
        usb_serial_jtag_driver_uninstall();
        return ESP_ERR_NO_MEM;
    }

    // 复位分帧状态:上一次停止时可能停在半条消息里
    s_state = USB_ST_LEN;
    s_lengot = 0;
    s_need = 0;
    s_got = 0;
    s_drop = 0;
    s_last_rx_us = 0;
    s_stop_req = false;

    const BaseType_t ok = xTaskCreate(usb_task, "link_usb", USB_TASK_STACK, 0, USB_TASK_PRIO, &s_task);
    if (ok != pdPASS) {
        PLOGE(TAG, "USB 任务创建失败");
        s_task = 0;
        heap_caps_free(s_rx);
        s_rx = 0;
        vSemaphoreDelete(s_tx_lock);
        s_tx_lock = 0;
        usb_serial_jtag_driver_uninstall();
        return ESP_ERR_NO_MEM;
    }

    s_started = true;
    PLOGI(TAG, "USB 回环就绪(2 字节长度前缀分帧)");
    return ESP_OK;
}

void link_usb_stop(void) {
    if (!s_started) return;  // 幂等
    s_started = false;

    if (s_task != 0 && s_task != xTaskGetCurrentTaskHandle()) {
        // 先礼后兵:让任务在 20 ms 超时后自己退出,最多等 200 ms,再强删
        s_stop_req = true;
        for (int i = 0; i < 20 && s_task != 0; i++) vTaskDelay(pdMS_TO_TICKS(10));
        if (s_task != 0) {
            PLOGW(TAG, "USB 任务未按时退出,强制删除");
            vTaskDelete(s_task);
            s_task = 0;
        }
    }

    // 任务已经不在读 socket 了,这时卸载驱动才是安全的
    const esp_err_t err = usb_serial_jtag_driver_uninstall();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        PLOGW(TAG, "USB 驱动卸载失败: %s", esp_err_to_name(err));
    }

    if (s_tx_lock != 0) {
        vSemaphoreDelete(s_tx_lock);
        s_tx_lock = 0;
    }

    // 收数据任务已经不在跑了,这时释放收帧缓冲才是安全的
    if (s_rx != 0) {
        heap_caps_free(s_rx);
        s_rx = 0;
    }

    s_stop_req = false;
    s_last_rx_us = 0;
    s_state = USB_ST_LEN;
    s_lengot = 0;
    s_need = 0;
    s_got = 0;
    s_drop = 0;
    PLOGI(TAG, "USB 回环已停止");
}

esp_err_t link_usb_send_text(const char *json, size_t len) {
    if (json == 0 || len == 0) return ESP_ERR_INVALID_ARG;
    if (!s_started) return ESP_ERR_INVALID_STATE;
    if (len > 0xFFFFu) return ESP_ERR_INVALID_ARG;  // 长度前缀只有 16 位

    const uint8_t prefix[USB_LEN_PREFIX] = {
        (uint8_t)(len & 0xFFu),
        (uint8_t)((len >> 8) & 0xFFu),
    };

    // 前缀和负载必须连在一起写,否则别的任务的输出会插到中间,对端就对齐不上了
    if (s_tx_lock != 0 && xSemaphoreTake(s_tx_lock, pdMS_TO_TICKS(100)) != pdTRUE) {
        PLOGW(TAG, "取发送锁超时");
        return ESP_FAIL;
    }

    esp_err_t rc = ESP_OK;
    const int w1 = usb_serial_jtag_write_bytes(prefix, sizeof(prefix), pdMS_TO_TICKS(50));
    if (w1 != (int)sizeof(prefix)) {
        PLOGW(TAG, "写长度前缀失败: %d", w1);
        rc = ESP_FAIL;
    } else {
        const int w2 = usb_serial_jtag_write_bytes(json, len, pdMS_TO_TICKS(100));
        if (w2 != (int)len) {
            // 半条消息已经写出去,对端会按坏帧丢弃;这里只能报错,不能重试
            PLOGW(TAG, "写负载不完整: %d/%u", w2, (unsigned)len);
            rc = ESP_FAIL;
        }
    }

    if (s_tx_lock != 0) xSemaphoreGive(s_tx_lock);
    return rc;
}

bool link_usb_client_connected(void) {
    if (!s_started) return false;
    const int64_t last = s_last_rx_us;
    if (last <= 0) return false;
    return (esp_timer_get_time() - last) < (int64_t)USB_CLIENT_TIMEOUT_US;
}
