// components/link/src/link.c
// 链路核心:会话状态、帧校验流水线、序号窗口、限速、ack 发送、统计。
//
// 线程模型:WS 回调在 httpd 任务里、USB 在自有任务里、BLE 在 NimBLE host 任务里,
// 三者都可能同时进来,所以共享状态一律用一把 mutex 保护;回调(on_frame/on_ctrl)
// 在持锁状态下调用 —— 上层必须只做"拷走数据 + 通知",不许阻塞(见 app 里的队列化)。
#include "link_internal.h"

#include <stdio.h>
#include <string.h>

#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "plog.h"
#include "render.h"

static const char *TAG = "link";

// 数据面能长期稳定承载的整图上限(张/秒)。TLS 实测约 480 KB/s,一张 3:4
// 取景面是 180×240×2 = 86 KB；设备硬上限 6 张/秒，手机按 230 ms 节流到约 4 张/秒。
#define LINK_FPS_CEILING 6u

typedef struct {
    bool started;
    link_config_t cfg;
    link_callbacks_t cbs;
    SemaphoreHandle_t lock;

    bool session_open;
    link_transport_t session_transport;
    link_seqwin_t seqwin;
    link_rate_t rate;
    link_picture_t picture;
    uint32_t fps_cap;
    uint32_t ack_count;
    int page_ver;  // hello 里 caps.page;0 = 老页面没报

    link_stats_t stats;
    uint32_t fps_counters[8];
    uint64_t fps_window_start_ms;
} link_runtime_t;

static link_runtime_t s_link;

static void lock(void) {
    if (s_link.lock) xSemaphoreTake(s_link.lock, portMAX_DELAY);
}

static void unlock(void) {
    if (s_link.lock) xSemaphoreGive(s_link.lock);
}

static uint64_t now_ms(void) {
    return (uint64_t)(esp_timer_get_time() / 1000);
}

static esp_err_t transport_send(link_transport_t t, const char *json, size_t len) {
    switch (t) {
        case LINK_TRANSPORT_WS: return link_ws_send_text(json, len);
        case LINK_TRANSPORT_USB: return link_usb_send_text(json, len);
        case LINK_TRANSPORT_BLE: return link_ble_send_text(json, len);
        default: return ESP_ERR_INVALID_ARG;
    }
}

static void send_ack(link_transport_t t, uint32_t seq, passport_err_t code) {
    char buf[64];
    const size_t n = link_ctrl_ack(buf, sizeof(buf), seq, code);
    if (n == 0) return;
    (void)transport_send(t, buf, n);
    s_link.ack_count++;
}

static void send_bye(link_transport_t t, const char *reason) {
    char buf[64];
    const size_t n = link_ctrl_bye(buf, sizeof(buf), reason);
    if (n == 0) return;
    (void)transport_send(t, buf, n);
}

void link_ingest_frame(link_transport_t t, const uint8_t *data, size_t len) {
    if (!s_link.started || data == 0 || len == 0) return;

    link_frame_t frame;
    bool has_seq = len >= (size_t)PASSPORT_PROTO_HEADER_SIZE;
    uint32_t seq = 0;
    if (has_seq) {
        seq = (uint32_t)data[PASSPORT_PROTO_SEQ_OFFSET] |
              ((uint32_t)data[PASSPORT_PROTO_SEQ_OFFSET + 1] << 8) |
              ((uint32_t)data[PASSPORT_PROTO_SEQ_OFFSET + 2] << 16) |
              ((uint32_t)data[PASSPORT_PROTO_SEQ_OFFSET + 3] << 24);
    }

    const passport_err_t decoded = link_decode_frame(data, len, &frame);
    if (decoded != OK) {
        PLOGW(TAG, "拒帧 %s (len=%u seq=%lu)", link_err_name(decoded), (unsigned)len,
              (unsigned long)seq);
        lock();
        if (decoded == ERR_SEQ) {
            s_link.stats.seq_errors++;
        } else {
            s_link.stats.bad_frames++;
        }
        const bool open = s_link.session_open;
        unlock();
        if (open) send_ack(t, seq, decoded);
        return;
    }

    lock();
    const bool open = s_link.session_open;
    unlock();
    if (!open) {
        // 没 hello 就发帧:按"没有会话"拒绝,让上层能显示"请先握手"
        send_ack(t, seq, ERR_NO_SESSION);
        lock();
        s_link.stats.bad_frames++;
        unlock();
        return;
    }

    lock();
    const passport_err_t seq_rc = link_seqwin_accept(&s_link.seqwin, seq);
    if (seq_rc != OK) {
        s_link.stats.seq_errors++;
        unlock();
        send_ack(t, seq, ERR_SEQ);
        return;
    }
    // 限速按"张"算:一张图的第一条带过闸,整张图要么一起放行、要么一起丢弃,
    // 这样被限速时不会出现"上半张是新图、下半张是旧图"的撕裂画面。
    bool new_picture = false;
    const bool allowed =
        link_picture_gate(&s_link.rate, &s_link.picture, frame.hdr.y0, now_ms(), &new_picture);
    const uint32_t cap = s_link.fps_cap;
    if (!allowed) {
        if (new_picture) s_link.stats.dropped++;  // 丢的是整张图,一张只记一次
        unlock();
        if (cap == 0 && new_picture) send_ack(t, seq, ERR_LOW_BATTERY);
        return;
    }
    s_link.stats.frames++;
    if (new_picture) s_link.fps_counters[0]++;  // 只数整张图,link_fps() 才是真正的"张/秒"
    const link_frame_cb_t cb = s_link.cbs.on_frame;
    void *user = s_link.cbs.user;
    unlock();

    if (cb) cb(&frame, user);
}

void link_ingest_ctrl(link_transport_t t, const char *json, size_t len) {
    if (!s_link.started || json == 0 || len == 0) return;

    char type[16];
    if (!link_json_get_string(json, len, "t", type, sizeof(type))) {
        send_ack(t, 0, ERR_FMT);
        return;
    }

    if (strcmp(type, "hello") == 0) {
        // 已有会话时拒绝第二个 hello：否则第二个连接可以在旧会话仍持有时重设
        // 序号窗口/回调，两个发送方还会抢同一个 TLS 发送队列。
        lock();
        const bool busy = s_link.session_open;
        unlock();
        if (busy) {
            PLOGW(TAG, "拒绝重复 hello（会话已打开）");
            send_ack(t, 0, ERR_BUSY);
            send_bye(t, "fatal");
            return;
        }
        const passport_err_t rc = link_validate_hello(json, len, s_link.cfg.token);
        if (rc != OK) {
            PLOGW(TAG, "hello 被拒: %s", link_err_name(rc));
            send_ack(t, 0, rc);
            send_bye(t, "fatal");
            return;
        }
        lock();
        s_link.session_open = true;
        s_link.session_transport = t;
        // 页面版本:固件里嵌的网页每次改动都会 +1,旧页面(浏览器缓存)报的版本
        // 比 LINK_PAGE_VER 小,app 层据此在状态栏闪 "UPD" 提示刷新。
        long pv = 0;
        s_link.page_ver = link_json_get_int(json, len, "page", &pv) ? (int)pv : 0;
        link_seqwin_reset(&s_link.seqwin);
        link_picture_reset(&s_link.picture);
        link_rate_init(&s_link.rate, s_link.fps_cap);
        unlock();
        PLOGI(TAG, "会话建立(transport=%d, page=%d)", (int)t, s_link.page_ver);
        if (s_link.cbs.on_connect) s_link.cbs.on_connect(s_link.cbs.user);
        return;
    }

    // 所有非 hello 控制面消息（包括 bye/lut/capture）都必须先通过 hello 的令牌验证。
    // 以前只有数据帧检查 session_open，未握手的客户端可以直接发 lut/del 擦写 flash。
    lock();
    const bool session_open = s_link.session_open;
    unlock();
    if (!session_open) {
        PLOGW(TAG, "未握手控制面消息被拒: t=%s", type);
        send_ack(t, 0, ERR_NO_SESSION);
        return;
    }

    if (strcmp(type, "bye") == 0) {
        lock();
        s_link.session_open = false;
        s_link.page_ver = 0;
        unlock();
        PLOGI(TAG, "对端主动结束会话");
        if (s_link.cbs.on_disconnect) s_link.cbs.on_disconnect(s_link.cbs.user);
        return;
    }

    if (strcmp(type, "ack") == 0 || strcmp(type, "state") == 0) {
        // 对端发来的 ack/state 只记日志:v1 里设备不消费
        PLOGD(TAG, "忽略控制面消息 t=%s", type);
        return;
    }

    if (strcmp(type, "ping") == 0) {
        // 手机端每秒一条空心跳。它没有任何语义,唯一作用是让 httpd 任务进一次
        // 收帧路径 —— 设备只在 httpd 任务里写套接字(见 link_ws.c 的发送队列),
        // 没有这条 ping,手机不推流时就没人把排队中的 state 发出去。
        PLOGD(TAG, "收到手机端 ping");
        return;
    }

    // 应用层控制消息(LUT 状态 / 手机端事件)。link 不理解其语义,只负责在
    // hello 校验通过后原样交给应用;回调在 link 锁内执行,应用侧必须短。
    if (strcmp(type, "lut") == 0 || strcmp(type, "capture") == 0) {
        if (s_link.cbs.on_ctrl) s_link.cbs.on_ctrl(json, len, s_link.cbs.user);
        return;
    }

    send_ack(t, 0, ERR_TYPE);
}

void link_notify_connected(link_transport_t t) {
    PLOGI(TAG, "客户端接入(transport=%d)", (int)t);
}

void link_notify_disconnected(link_transport_t t) {
    PLOGW(TAG, "客户端断开(transport=%d)", (int)t);
    lock();
    if (s_link.session_transport == t) s_link.session_open = false;
    unlock();
    if (s_link.cbs.on_disconnect) s_link.cbs.on_disconnect(s_link.cbs.user);
}

bool link_session_open(void) {
    lock();
    const bool open = s_link.session_open;
    unlock();
    return open;
}

const link_config_t *link_get_config(void) {
    return &s_link.cfg;
}

esp_err_t link_start(const link_config_t *cfg, const link_callbacks_t *cbs) {
    if (cfg == 0) return ESP_ERR_INVALID_ARG;
    if (s_link.started) return ESP_ERR_INVALID_STATE;

    memset(&s_link, 0, sizeof(s_link));
    s_link.cfg = *cfg;
    if (cbs) s_link.cbs = *cbs;
    // 实测 TLS 数据面约 480 KB/s,而一张 180×240 的整图是 86 KB —— 理论天花板
    // 约 5 张/秒。手机页面按 230 ms 发,这里留 6 张/秒的硬上限:再高只会把
    // httpd 的收帧缓冲和面板刷新一起压满,表现为画面越来越旧、连接被反复重建。
    s_link.fps_cap = LINK_FPS_CEILING;
    link_rate_init(&s_link.rate, s_link.fps_cap);
    link_picture_reset(&s_link.picture);
    link_seqwin_reset(&s_link.seqwin);
    s_link.fps_window_start_ms = now_ms();
    s_link.lock = xSemaphoreCreateMutex();
    if (s_link.lock == 0) return ESP_ERR_NO_MEM;

    esp_err_t err = link_ws_start(&s_link.cfg);
    if (err != ESP_OK) {
        PLOGE(TAG, "WebSocket 服务启动失败: %s", esp_err_to_name(err));
        vSemaphoreDelete(s_link.lock);
        s_link.lock = 0;
        return err;
    }

    if (s_link.cfg.enable_ble) {
        err = link_ble_start(&s_link.cfg);
        if (err != ESP_OK) {
            // BLE 只是便利通道,失败不拦住主链路
            PLOGW(TAG, "BLE 控制面未启动: %s", esp_err_to_name(err));
        }
    }
    if (s_link.cfg.enable_usb) {
        err = link_usb_start(&s_link.cfg);
        if (err != ESP_OK) {
            PLOGW(TAG, "USB 回环未启动: %s", esp_err_to_name(err));
        }
    }

    s_link.started = true;
    PLOGI(TAG, "链路就绪 %s://%s:%u/  AP=%s", link_ws_is_https() ? "https" : "http", LINK_WEB_HOST,
          (unsigned)link_ws_port(), s_link.cfg.ap_ssid);
    return ESP_OK;
}

void link_stop(void) {
    if (!s_link.started) return;
    if (s_link.session_open) send_bye(s_link.session_transport, "shutdown");
    link_usb_stop();
    link_ble_stop();
    link_ws_stop();
    s_link.started = false;
    if (s_link.lock) {
        vSemaphoreDelete(s_link.lock);
        s_link.lock = 0;
    }
}

esp_err_t link_send_text(const char *json, size_t len) {
    if (!s_link.started || json == 0) return ESP_ERR_INVALID_STATE;
    link_transport_t t = LINK_TRANSPORT_WS;
    lock();
    if (s_link.session_open) t = s_link.session_transport;
    unlock();
    return transport_send(t, json, len);
}

// 手机页面版本(hello 的 caps.page)。0 = 页面没报(旧页面 / 没有会话)。
int link_client_page_version(void) {
    if (!s_link.started) return 0;
    return s_link.page_ver;
}

bool link_connected(void) {
    if (!s_link.started) return false;
    return s_link.session_open || link_ws_client_connected() || link_usb_client_connected() ||
           link_ble_client_connected();
}

const char *link_ap_ip(void) {
    return LINK_AP_IP;
}

uint16_t link_port(void) {
    return link_ws_port();
}

bool link_is_https(void) {
    return link_ws_is_https();
}

int link_rssi_dbm(void) {
    return link_ws_rssi();
}

link_stats_t link_get_stats(void) {
    lock();
    const link_stats_t copy = s_link.stats;
    unlock();
    return copy;
}

void link_reset_stats(void) {
    lock();
    memset(&s_link.stats, 0, sizeof(s_link.stats));
    unlock();
}

void link_set_fps_cap(uint32_t fps) {
    // 电量策略只会往下压,但调用方也可能传更大的值:统一夹到数据面能承受的上限
    if (fps > LINK_FPS_CEILING) fps = LINK_FPS_CEILING;
    lock();
    s_link.fps_cap = fps;
    link_rate_set_cap(&s_link.rate, fps);
    unlock();
}

uint32_t link_fps(void) {
    // 用整秒窗口折算:每 1 s 把累计帧数折成 fps,避免浮点与长窗口延迟
    static uint64_t window_start;
    static uint32_t window_frames;
    static uint32_t last_fps;

    lock();
    const uint32_t frames = s_link.fps_counters[0];
    unlock();

    const uint64_t now = now_ms();
    if (window_start == 0) {
        window_start = now;
        window_frames = frames;
        return last_fps;
    }
    const uint64_t elapsed = now - window_start;
    if (elapsed >= 1000) {
        last_fps = (uint32_t)(((uint64_t)(frames - window_frames) * 1000u) / elapsed);
        window_start = now;
        window_frames = frames;
    }
    return last_fps;
}
