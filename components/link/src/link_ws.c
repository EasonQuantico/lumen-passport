// components/link/src/link_ws.c
// 数据面:Wi-Fi SoftAP + HTTPS/WSS(失败时回退 HTTP/WS,仅局域网)。
//
// 三条设计约束,代码就是按它们写的:
//   1) 静态分配。服务器句柄、收帧缓冲、客户端状态全部是文件级 static,启动/停止可反复
//      调用;stop 之后不留任何需要 free 的东西。
//   2) 收帧热路径零分配。二进制帧走"静态 16 KB 缓冲 → link_ingest_frame"的唯一路径,
//      不 malloc(LCD 帧 10 fps × 16 KB 的分配会把堆打碎)。
//   3) 单客户端。max_open_sockets = 2 = 1 个监听 socket + 1 个手机,httpd 用同一个任务
//      处理所有请求,所以静态缓冲不会被两个回调同时占用。
#include "link_internal.h"

#include "link_https.h"

#include <ctype.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <strings.h>

#include "esp_event.h"
#include "esp_http_server.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "esp_wifi_default.h"  // esp_netif_create_default_wifi_ap
#include "freertos/task.h"
#include "lwip/inet.h"
#include "lwip/sockets.h"
#include "nvs_flash.h"
#include "plog.h"

static const char *TAG = "link_ws";

static void configure_portal(const link_config_t *cfg);

// CMake 里当 www/index.html 存在时传 LINK_HAS_EMBEDDED_HTML=1;没有就自己定义成 0,
// 这样 #if 不会撞上 -Wundef,也不需要 __has_include 那种花招。
#ifndef LINK_HAS_EMBEDDED_HTML
#define LINK_HAS_EMBEDDED_HTML 0
#endif

#if LINK_HAS_EMBEDDED_HTML
// 由 idf_component_register(EMBED_FILES "www/index.html") 生成的内嵌符号
extern const uint8_t index_html_start[] asm("_binary_index_html_start");
extern const uint8_t index_html_end[] asm("_binary_index_html_end");
#endif


// 一帧的合法上限:24 B 头 + 16 KB 载荷。两段式收帧的第一段先用 0 拿长度,超过这个
// 数字就不必再读了。
#define WS_FRAME_MAX ((size_t)PASSPORT_PROTO_HEADER_SIZE + (size_t)PASSPORT_PROTO_MAX_PAYLOAD)
// 控制面 JSON 的上限。hello/state/ack/bye 都在 200 B 以内,512 留足余量。
#define WS_CTRL_MAX 1024  // 滤镜分片:768 字符 base64 + 分片头,留一半余量
// 客户端 5 s 没有任何成功收帧就算断开(与 USB 侧同一口径)。
#define WS_CLIENT_TIMEOUT_US (5 * 1000 * 1000)
// httpd_get_client_list 的入参上限;我们本来就只允许 1 个客户端,4 是安全余量。
#define WS_FD_MAX 4
// 僵死连接的回收阈值:不是当前会话、且存在超过这么多秒的套接字,直接关掉。
#define WS_STALE_SECONDS 15

static httpd_handle_t s_server;      // httpd 实例;0 = 未启动
static httpd_handle_t s_redirect_server;  // 仅 HTTPS 模式:80 端口跳转页
static esp_netif_t *s_ap_netif;      // SoftAP 的网络接口;stop 时要 esp_netif_destroy
static bool s_wifi_inited;           // esp_wifi_init 是否成功(决定要不要 deinit)
static bool s_wifi_started;          // esp_wifi_start 是否成功
static bool s_wifi_evt_registered;   // 手机连接/断开日志只注册一次
static bool s_started;               // 本文件对外可见的"已启动"
static bool s_https;                 // 当前 httpd 是否由 httpd_ssl_start 创建
static uint16_t s_port;              // 实际使用的端口
static int s_ws_fd = -1;             // 最近一次成功收帧的客户端 fd;-1 = 没有
static int64_t s_last_rx_us;         // 最近一次成功收帧的时刻(esp_timer_get_time)
static bool s_ip_evt_registered;     // DHCP 分配 IP 日志只注册一次
static int s_dns_sock = -1;          // 53 端口 DNS 套接字;-1 = 未启动
static TaskHandle_t s_dns_task;      // DNS 应答任务
static volatile bool s_dns_run;      // DNS 任务退出标志
static char s_portal_uri[80];        // HTTP 跳转目标(不再带认证材料)
static char s_ip_uri[80];            // 直接用 IP 访问时的 HTTPS 跳转目标
static char s_dhcp_uri[80];          // DHCP option 114,不能带 fragment

// 僵死连接回收(见 ws_reap_tick)。fd 由 httpd 分配、会被复用,所以只按"当前
// 客户端列表"里的 fd 记年龄;离开列表的槽位立刻清空。
static esp_timer_handle_t s_reap_timer;
struct ws_fd_age {
    int fd;
    int age_s;
};
static struct ws_fd_age s_fd_age[WS_FD_MAX];

static uint8_t s_frame[WS_FRAME_MAX];      // 二进制帧落地缓冲(唯一收帧缓冲)
static char s_ctrl[WS_CTRL_MAX + 1];       // 文本帧落地缓冲(+1 给结尾 0)

// ---------------------------------------------------------------------------
// 发送串行化
//
// mbedtls 的同一个 ssl context 不支持两个任务同时读写:一边 recv 大帧、一边
// send 心跳时,收到的明文流会错位,httpd_ws 随后报 "WS frame is not properly
// masked" 并把连接关掉。所以所有发送都先进这条两级(实际四槽)小队列,真正
// 写套接字只发生在调用 ws_tx_flush() 的任务里。
//
// 这里刻意不用互斥量:s_io_lock 曾经是"谁拿到谁写"的锁,而 httpd 在连接
// 出错时会直接删掉会话任务 —— 任务恰好死持锁时,整个 WS 通道就永久卡死
// (实测:网页照常能打开,但 /ws 再也收不到任何回复,只能断电恢复)。改成
// "队列索引用临界区保护 + 一个正在写的标志",即使任务被删也不会有残留锁。
// ---------------------------------------------------------------------------
#define WS_TXQ_SLOTS 4
#define WS_TXQ_LEN 1024  // 一条文本帧的上限:滤镜分片 768 字符 base64 + 分片头
static char s_txq[WS_TXQ_SLOTS][WS_TXQ_LEN];
static size_t s_txq_len[WS_TXQ_SLOTS];
static uint32_t s_txq_full_count = 0;  // 队列满的累计次数(日志限流用)
static int s_txq_head;
static int s_txq_tail;
static portMUX_TYPE s_txq_mux = portMUX_INITIALIZER_UNLOCKED;
static volatile int s_flushing;  // 1 = 已有任务在写套接字

// ---------------------------------------------------------------------------
// 小工具
// ---------------------------------------------------------------------------

// 带长度上限的字符串拷贝。src 来自定长配置数组,不保证 0 结尾,所以最多只扫
// cap 个字节:遇到 0 就停,扫满就截断。调用时 cap 取"目标容量与源字段容量的较小值",
// 这样既不会读到源数组之外,也一定给目标留出结尾 0。
static void copy_str(char *dst, size_t cap, const char *src) {
    if (dst == 0 || cap == 0) return;
    size_t i = 0;
    if (src != 0) {
        for (; i + 1 < cap; i++) {
            const char c = src[i];
            if (c == '\0') break;
            dst[i] = c;
        }
    }
    dst[i] = '\0';
}

// 定长配置字段的"字符串长度"(不含结尾 0),最多扫 cap 字节。
// 不用 strnlen:不想为一行长度判断去赌 newlib 的 POSIX 可见性开关。
static size_t field_len(const char *s, size_t cap) {
    size_t i = 0;
    if (s == 0) return 0;
    while (i < cap && s[i] != '\0') i++;
    return i;
}

// 记录/换绑当前客户端。fd 变化时向上层报"断开 + 接入"。
// 必须在 link_ingest_* 之前调用:被拒的帧会立刻回 ack,那时就得知道往哪个 fd 发。
static void ws_track_client(int fd) {
    s_last_rx_us = esp_timer_get_time();
    if (fd < 0) return;
    if (s_ws_fd == fd) return;
    if (s_ws_fd >= 0) link_notify_disconnected(LINK_TRANSPORT_WS);
    s_ws_fd = fd;
    link_notify_connected(LINK_TRANSPORT_WS);
}

// 客户端 fd 已经不在 httpd 的列表里(对端掉线/被回收):清掉本地记录。
static void ws_forget_client(void) {
    portENTER_CRITICAL(&s_txq_mux);
    s_ws_fd = -1;
    s_txq_head = 0;  // 对端没了,排队中的文本没有意义
    s_txq_tail = 0;
    portEXIT_CRITICAL(&s_txq_mux);
    s_last_rx_us = 0;
}

// 入队一条待发文本。成功返回 true。队列满时返回 false(调用方决定是否丢弃):
// 心跳每秒一条、每帧处理完都会 flush,正常情况下永远不会满。
static bool ws_tx_enqueue(const char *s, size_t len) {
    if (s == 0 || len == 0 || len >= WS_TXQ_LEN) return false;
    bool queued = false;
    portENTER_CRITICAL(&s_txq_mux);
    const int next = (s_txq_tail + 1) % WS_TXQ_SLOTS;
    if (next != s_txq_head) {
        memcpy(s_txq[s_txq_tail], s, len);
        s_txq_len[s_txq_tail] = len;
        s_txq_tail = next;
        queued = true;
    }
    portEXIT_CRITICAL(&s_txq_mux);
    return queued;
}

// 把排队的文本真正写到套接字上。只有调用它的任务会写;同一时刻第二个调用者
// 直接返回,已排队的内容由正在写的那个循环发完。
static void ws_tx_flush(void) {
    if (s_server == 0) return;
    if (s_flushing) return;
    s_flushing = 1;
    for (;;) {
        char buf[WS_TXQ_LEN];
        size_t len = 0;
        int fd;
        portENTER_CRITICAL(&s_txq_mux);
        fd = s_ws_fd;
        if (s_txq_head == s_txq_tail || fd < 0) {
            s_txq_head = s_txq_tail;  // 没有客户端:丢掉残留,免得发给下一个人
            portEXIT_CRITICAL(&s_txq_mux);
            s_flushing = 0;
            return;
        }
        len = s_txq_len[s_txq_head];
        memcpy(buf, s_txq[s_txq_head], len);
        s_txq_head = (s_txq_head + 1) % WS_TXQ_SLOTS;
        portEXIT_CRITICAL(&s_txq_mux);

        httpd_ws_frame_t f = {
            .type = HTTPD_WS_TYPE_TEXT,
            .payload = (uint8_t *)buf,
            .len = len,
            .final = true,
        };
        const esp_err_t err = httpd_ws_send_frame_async(s_server, fd, &f);
        if (err != ESP_OK) {
            PLOGW(TAG, "WS 发送失败: %s,关闭该连接", esp_err_to_name(err));
            ws_forget_client();
            // 对端已经收不下了:把这条连接从 httpd 的表里摘掉。否则 httpd 会一直
            // 留着这个死套接字,占着 ~20 KB TLS 会话内存,新握手只能分配失败 ——
            // 实测就是这样把 80 KB 空闲堆耗到 1 KB,再叠加阻塞写把服务端整体卡死。
            httpd_sess_trigger_close(s_server, fd);
            s_flushing = 0;
            return;
        }
    }
}

// ---------------------------------------------------------------------------
// 路由:/ 返回内嵌网页
// ---------------------------------------------------------------------------

static esp_err_t index_get_handler(httpd_req_t *req) {
#if LINK_HAS_EMBEDDED_HTML
    char host[64] = {0};
    if (httpd_req_get_hdr_value_str(req, "Host", host, sizeof(host)) == ESP_OK) {
        PLOGI(TAG, "网页请求 Host=%s", host);
    } else {
        PLOGW(TAG, "网页请求缺少 Host 头");
    }
    const size_t len = (size_t)(index_html_end - index_html_start);
    esp_err_t err = httpd_resp_set_type(req, "text/html");
    if (err != ESP_OK) return err;
    // 手机浏览器会积极缓存 `/`;固件升级后仍拿旧页面,就会出现"没有滤镜/按钮没反应"。
    // 页面很小,直接禁止缓存,保证每次刷新都和固件一致。
    (void)httpd_resp_set_hdr(req, "Cache-Control", "no-store, no-cache, must-revalidate, max-age=0");
    (void)httpd_resp_set_hdr(req, "Pragma", "no-cache");
    // 页面发完就让浏览器关掉这条连接:C3 上每条 TLS 会话约占 20 KB(16 KB 输入
    // 缓冲 + 4 KB 输出 + 状态),空闲的 keep-alive 页面连接会一直占着这个名额,
    // 叠加实时画面那条 WebSocket 之后空闲堆只剩二十几 KB,新握手就会分配失败。
    // 浏览器对 HTML 的 keep-alive 本来就没意义(页面只取一次),关掉零代价。
    (void)httpd_resp_set_hdr(req, "Connection", "close");
    // 不发 Content-Length 之外的额外头,直接整块发(chunked 由 httpd 处理)
    err = httpd_resp_send(req, (const char *)index_html_start, (ssize_t)len);
    if (err != ESP_OK) PLOGW(TAG, "发网页失败: %s", esp_err_to_name(err));
    return err;
#else
    // 没有内嵌资源时给一个明确的状态码,而不是空 200 —— 手机端能立刻看出是固件问题
    PLOGW(TAG, "请求 / 但 www/index.html 未内嵌");
    return httpd_resp_send_err(req, HTTPD_503_SERVICE_UNAVAILABLE, "index.html not embedded");
#endif
}

// ---------------------------------------------------------------------------
// 路由:/favicon.ico
// ---------------------------------------------------------------------------

// 浏览器会自己来要 /favicon.ico。没有这条路由时 httpd 回 404,更要命的是这次
// 多余请求会占掉一个 socket 名额,把 LRU 里最久没用的连接挤掉 —— 而那条连接
// 往往正是实时画面的 WebSocket,表现就是"画面自己断了"。这里回 204 并允许
// 长缓存,浏览器之后就不再来问。
static esp_err_t favicon_get_handler(httpd_req_t *req) {
    (void)httpd_resp_set_status(req, "204 No Content");
    (void)httpd_resp_set_hdr(req, "Cache-Control", "public, max-age=86400");
    return httpd_resp_send(req, NULL, 0);
}

// ---------------------------------------------------------------------------
// 路由:/ws 数据面
// ---------------------------------------------------------------------------

// 真正处理一帧(定义在下面)。
static esp_err_t ws_handle_frame(httpd_req_t *req, int fd);

// WS 入口。握手请求不是数据帧,直接返回;数据帧在这里处理,前后各 flush
// 一次待发文本 —— 这样所有对 TLS 上下文的写都发生在 httpd 任务自己身上,
// 不会再和它自己的 recv 撞车(见文件顶部"发送串行化"的说明)。
static esp_err_t ws_handler(httpd_req_t *req) {
    const int fd = httpd_req_to_sockfd(req);

    // 这一路是 HTTP 升级请求本身,不是数据帧。框架(esp_http_server 的 httpd_uri())
    // 在这个回调之前已经回过 101,并把 socket 切到了 WS 模式;此刻客户端一个字节
    // 都还没发,所以绝对不能往下走 httpd_ws_recv_frame() —— 那会把客户端第一帧的
    // 头两个字节(FIN/opcode 与 mask/长度)当成"帧头"读掉,帧流从这里永久错位,
    // 随后因为 pkt.final == false 被判成"分片帧"而返回 ESP_FAIL,httpd 直接关掉
    // 这个 socket,浏览器端只会看到 OPEN 之后立刻 CLOSE 1006。
    // IDF 的 WS 示例同样用 req->method == HTTP_GET 区分握手与数据帧。
    if (req->method == HTTP_GET) {
        PLOGI(TAG, "WebSocket 握手完成 fd=%d", fd);
        return ESP_OK;
    }

    // 不再跨任务抢互斥量:写套接字只发生在调用 ws_tx_flush() 的这个任务里,
    // 队列索引由临界区保护。这样即使 httpd 在连接出错时把本任务删掉,也不会
    // 留下被某个已死任务持着的锁,WS 通道不会因此永久卡死。
    ws_tx_flush();  // 进帧前先把排队的心跳/状态发出去
    const esp_err_t err = ws_handle_frame(req, fd);
    ws_tx_flush();  // 出帧后把 ingest 产生的 ack 发出去
    return err;
}

// 真正处理一帧。调用者已在进入时 flush 过一次队列。
static esp_err_t ws_handle_frame(httpd_req_t *req, int fd) {
    // 第一段:max_len = 0 只取帧头(类型、声明长度、是否分片),负载一个字节都不拷。
    // esp_http_server 的 httpd_ws_recv_frame() 会把帧头解析进 pkt,所以帧类型从这里拿;
    // IDF 没有 httpd_ws_get_frame_type() 这样的单独查询接口。
    httpd_ws_frame_t pkt;
    memset(&pkt, 0, sizeof(pkt));
    esp_err_t err = httpd_ws_recv_frame(req, &pkt, 0);
    if (err != ESP_OK) {
        PLOGW(TAG, "读帧头失败: %s (type=%d len=%u final=%d fd=%d)",
              esp_err_to_name(err), (int)pkt.type, (unsigned)pkt.len, (int)pkt.final, fd);
        return ESP_FAIL;
    }
    const httpd_ws_type_t type = pkt.type;

    // 诊断:只看前 12 帧(DEBUG 级)。默认 INFO 级别下不输出,现场需要时改
    // 日志级别即可看出帧流是否连续、是否被拆成多段。
    static int s_dbg_frames;
    if (s_dbg_frames < 12) {
        s_dbg_frames++;
        PLOGD(TAG, "帧#%d fd=%d type=%d len=%u final=%d", s_dbg_frames, fd, (int)type,
              (unsigned)pkt.len, (int)pkt.final);
    }

    if (type == HTTPD_WS_TYPE_CLOSE) {
        if (fd >= 0 && fd == s_ws_fd) {
            ws_forget_client();
            link_notify_disconnected(LINK_TRANSPORT_WS);
        }
        PLOGI(TAG, "客户端关闭 WebSocket");
        return ESP_OK;
    }

    // 协议规定一帧一条消息:分片一律拒绝,让对端重连而不是让上层拼半个 JSON
    if (pkt.final == false) {
        PLOGW(TAG, "拒绝分片帧(type=%d len=%u)", (int)type, (unsigned)pkt.len);
        return ESP_FAIL;
    }

    if (pkt.len == 0) {
        ws_track_client(fd);
        return ESP_OK;
    }

    if (type == HTTPD_WS_TYPE_BINARY) {
        if (pkt.len > sizeof(s_frame)) {
            PLOGW(TAG, "二进制帧超限 %u > %u", (unsigned)pkt.len, (unsigned)sizeof(s_frame));
            return ESP_FAIL;
        }
        // 第二段:按声明的长度读到静态缓冲
        pkt.payload = s_frame;
        err = httpd_ws_recv_frame(req, &pkt, pkt.len);
        if (err != ESP_OK) {
            PLOGW(TAG, "读二进制帧失败: %s", esp_err_to_name(err));
            return ESP_FAIL;
        }
        ws_track_client(fd);
        link_ingest_frame(LINK_TRANSPORT_WS, s_frame, pkt.len);
        return ESP_OK;
    }

    if (type == HTTPD_WS_TYPE_TEXT) {
        if (pkt.len > WS_CTRL_MAX) {
            PLOGW(TAG, "文本帧超限 %u > %u", (unsigned)pkt.len, (unsigned)WS_CTRL_MAX);
            return ESP_FAIL;
        }
        pkt.payload = (uint8_t *)s_ctrl;
        err = httpd_ws_recv_frame(req, &pkt, pkt.len);
        if (err != ESP_OK) {
            PLOGW(TAG, "读文本帧失败: %s", esp_err_to_name(err));
            return ESP_FAIL;
        }
        s_ctrl[pkt.len] = '\0';
        ws_track_client(fd);
        link_ingest_ctrl(LINK_TRANSPORT_WS, s_ctrl, pkt.len);
        return ESP_OK;
    }

    // PING/PONG/CONTINUE:handle_ws_control_frames = false,控制帧由 httpd 自己回,
    // 这里什么都不用做(分片在上面已经被拒了)。
    return ESP_OK;
}

// ---------------------------------------------------------------------------
// 启动 / 停止
// ---------------------------------------------------------------------------

// 极简 DNS:所有 A 查询都回答 192.168.4.1。手机连上 SoftAP 后会用
// connectivitycheck.gstatic.com / captive.apple.com 等域名做联网探测;把这些名字
// 指到设备,再让 80 端口返回 302,系统就会把本热点识别为“需要登录的网络”并自动
// 弹出网页。没有这个 DNS,手机只看到“无互联网”,部分系统会直接切回蜂窝网络。
static int dns_question_end(const uint8_t *buf, int n) {
    int p = 12;
    while (p < n) {
        const uint8_t len = buf[p];
        if (len == 0) {
            p++;
            break;
        }
        if ((len & 0xC0u) == 0xC0u) {
            p += 2;
            break;
        }
        p += 1 + len;
    }
    if (p + 4 > n) return -1;
    return p + 4;  // 跳过 QTYPE + QCLASS
}

static bool dns_name_is_portal(const uint8_t *buf, int qend) {
    char name[128];
    size_t out = 0;
    int p = 12;

    while (p < qend - 4) {
        const uint8_t len = buf[p++];
        if (len == 0) break;
        if ((len & 0xC0u) == 0xC0u) return false;
        if (p + len > qend - 4) return false;
        if (out > 0 && out + 1 < sizeof(name)) name[out++] = '.';
        for (uint8_t i = 0; i < len && out + 1 < sizeof(name); i++) {
            name[out++] = (char)tolower((unsigned char)buf[p++]);
        }
    }
    name[out] = '\0';
    PLOGI(TAG, "DNS 查询 %s", name);

    if (strcasecmp(name, LINK_WEB_HOST) == 0 ||
        strcasecmp(name, "www." LINK_WEB_HOST) == 0) {
        return true;
    }

    // Android/iOS 的联网探测域名也指回设备,让系统有机会弹出“登录网络”。
    // 其他域名返回 NXDOMAIN,不再做全局 DNS 劫持。
    static const char *const probes[] = {
        "connectivitycheck.gstatic.com",
        "connectivitycheck.android.com",
        "clients3.google.com",
        "captive.apple.com",
        "www.google.com",
        "wifiportal.meizu.com",
        "connectivitycheck.meizu.com",
        // 国产 ROM 各自的探测域名:名字解析不到设备上,系统就不会来请求 204,
        // 于是判定"该 Wi-Fi 无互联网"并把流量切到移动数据。
        "connect.rom.miui.com",
        "connectivitycheck.platform.hicloud.com",
        "wifi.vivo.com.cn",
        "connectivitycheck.oppo.com",
    };
    for (size_t i = 0; i < sizeof(probes) / sizeof(probes[0]); i++) {
        if (strcasecmp(name, probes[i]) == 0) return true;
    }
    return false;
}

static void dns_task(void *arg) {
    (void)arg;
    uint8_t query[512];
    uint8_t reply[512];

    while (s_dns_run) {
        struct sockaddr_in from;
        socklen_t from_len = sizeof(from);
        const int n = recvfrom(s_dns_sock, query, sizeof(query), 0, (struct sockaddr *)&from, &from_len);
        if (n < 12) continue;

        const int qend = dns_question_end(query, n);
        if (qend < 0 || qend > n) continue;

        const uint16_t qtype = ((uint16_t)query[qend - 4] << 8) | query[qend - 3];
        const bool portal = dns_name_is_portal(query, qend);
        const bool is_a = portal && (qtype == 1);
        const int answer_len = is_a ? 16 : 0;
        if (qend + answer_len > (int)sizeof(reply)) continue;

        memset(reply, 0, sizeof(reply));
        memcpy(reply, query, 2);       // transaction id
        // 位序:byte2 是 flags 高字节(QR/Opcode/AA/TC/RD),byte3 是低字节(RA/Z/RCODE)。
        // AA 是 byte2 的 0x04;RCODE 是 byte3 的低 4 位。早先把 0x84 写进 byte3,
        // 结果 RCODE=4(NOTIMP)、AA=0,系统解析器会丢弃答案。
        reply[2] = portal ? 0x85 : 0x81;  // QR+AA+RD / QR+RD
        reply[3] = portal ? 0x00 : 0x03;  // NOERROR / NXDOMAIN
        reply[5] = 1;                  // QDCOUNT
        reply[7] = is_a ? 1 : 0;       // ANCOUNT
        memcpy(reply + 12, query + 12, (size_t)(qend - 12));

        int out_len = qend;
        if (is_a) {
            reply[out_len++] = 0xC0;   // name pointer to offset 12
            reply[out_len++] = 0x0C;
            reply[out_len++] = 0x00;   // TYPE A
            reply[out_len++] = 0x01;
            reply[out_len++] = 0x00;   // CLASS IN
            reply[out_len++] = 0x01;
            reply[out_len++] = 0x00;   // TTL 60 s
            reply[out_len++] = 0x00;
            reply[out_len++] = 0x00;
            reply[out_len++] = 0x3C;
            reply[out_len++] = 0x00;   // RDLENGTH 4
            reply[out_len++] = 0x04;
            reply[out_len++] = 192;
            reply[out_len++] = 168;
            reply[out_len++] = 4;
            reply[out_len++] = 1;
        }

        (void)sendto(s_dns_sock, reply, (size_t)out_len, 0, (struct sockaddr *)&from, from_len);
    }

    s_dns_task = NULL;
    vTaskDelete(NULL);
}

static void start_dns_server(void) {
    if (s_dns_sock >= 0) return;

    s_dns_sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s_dns_sock < 0) {
        PLOGW(TAG, "DNS socket 创建失败");
        return;
    }

    const int reuse = 1;
    (void)setsockopt(s_dns_sock, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
    struct timeval tv = {.tv_sec = 0, .tv_usec = 500 * 1000};
    (void)setsockopt(s_dns_sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(53);
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(s_dns_sock, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        PLOGW(TAG, "DNS 53 端口绑定失败");
        close(s_dns_sock);
        s_dns_sock = -1;
        return;
    }

    s_dns_run = true;
    if (xTaskCreate(dns_task, "dns", 4096, NULL, 5, &s_dns_task) != pdPASS) {
        PLOGW(TAG, "DNS 任务创建失败");
        s_dns_run = false;
        close(s_dns_sock);
        s_dns_sock = -1;
        return;
    }
    PLOGI(TAG, "DNS 已启用:仅 lut.passport 与联网探测域名 → 192.168.4.1");
}

static void stop_dns_server(void) {
    if (s_dns_sock < 0) return;
    s_dns_run = false;
    close(s_dns_sock);
    s_dns_sock = -1;
    // 任务最多等一次 500 ms recvfrom 超时;不要在这里 join,避免 stop 被网络栈拖住。
    s_dns_task = NULL;
    PLOGI(TAG, "DNS 已停止");
}

static void wifi_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data) {
    (void)arg;
    if (base != WIFI_EVENT) return;
    if (id == WIFI_EVENT_AP_STACONNECTED) {
        const wifi_event_ap_staconnected_t *e = (const wifi_event_ap_staconnected_t *)data;
        PLOGI(TAG, "手机已连接 AP aid=%u", (unsigned)e->aid);
    } else if (id == WIFI_EVENT_AP_STADISCONNECTED) {
        const wifi_event_ap_stadisconnected_t *e = (const wifi_event_ap_stadisconnected_t *)data;
        PLOGW(TAG, "手机断开 AP aid=%u reason=%u", (unsigned)e->aid, (unsigned)e->reason);
    }
}

static void ip_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data) {
    (void)arg;
    if (base != IP_EVENT || id != IP_EVENT_AP_STAIPASSIGNED) return;
    const ip_event_ap_staipassigned_t *e = (const ip_event_ap_staipassigned_t *)data;
    PLOGI(TAG, "手机获得 IP " IPSTR, IP2STR(&e->ip));
}

static esp_err_t ws_start_wifi(const link_config_t *cfg) {
    esp_err_t err = nvs_flash_init();
    if (err == ESP_OK) {
        // 正常
    } else if (err == ESP_ERR_INVALID_STATE) {
        // 已经初始化过,不是错误
    } else {
        // 不擦分区:NVS 里可能存着设备身份。Wi-Fi 配置走 WIFI_STORAGE_RAM,不写 NVS,
        // 所以 NVS 有点问题也还有机会起来;真起不来会在下面 esp_wifi_init 处报错。
        PLOGW(TAG, "NVS 初始化失败(%s),继续尝试启动 Wi-Fi", esp_err_to_name(err));
    }

    err = esp_netif_init();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        PLOGE(TAG, "esp_netif_init 失败: %s", esp_err_to_name(err));
        return err;
    }

    err = esp_event_loop_create_default();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        PLOGE(TAG, "事件循环创建失败: %s", esp_err_to_name(err));
        return err;
    }
    if (!s_wifi_evt_registered) {
        err = esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_event_handler, NULL);
        if (err == ESP_OK) {
            s_wifi_evt_registered = true;
        } else {
            PLOGW(TAG, "AP 连接事件日志注册失败: %s", esp_err_to_name(err));
        }
    }
    if (!s_ip_evt_registered) {
        err = esp_event_handler_register(IP_EVENT, IP_EVENT_AP_STAIPASSIGNED, ip_event_handler, NULL);
        if (err == ESP_OK) {
            s_ip_evt_registered = true;
        } else {
            PLOGW(TAG, "DHCP 分配事件日志注册失败: %s", esp_err_to_name(err));
        }
    }

    s_ap_netif = esp_netif_create_default_wifi_ap();
    if (s_ap_netif == 0) {
        PLOGE(TAG, "SoftAP 网络接口创建失败");
        return ESP_FAIL;
    }

    wifi_init_config_t init_cfg = WIFI_INIT_CONFIG_DEFAULT();
    err = esp_wifi_init(&init_cfg);
    if (err != ESP_OK) {
        PLOGE(TAG, "esp_wifi_init 失败: %s", esp_err_to_name(err));
        return err;
    }
    s_wifi_inited = true;

    // AP 配置放 RAM:不写 NVS(省 flash 磨损),每次开机都由 link_config_t 决定
    err = esp_wifi_set_storage(WIFI_STORAGE_RAM);
    if (err != ESP_OK) PLOGW(TAG, "esp_wifi_set_storage 失败: %s", esp_err_to_name(err));

    err = esp_wifi_set_mode(WIFI_MODE_AP);
    if (err != ESP_OK) {
        PLOGE(TAG, "esp_wifi_set_mode 失败: %s", esp_err_to_name(err));
        return err;
    }

    wifi_config_t wc;
    memset(&wc, 0, sizeof(wc));
    // cap 取源字段容量(sizeof(cfg->ap_ssid) = 32 = wifi 的 ssid 数组长度)
    copy_str((char *)wc.ap.ssid, sizeof(cfg->ap_ssid), cfg->ap_ssid);
    if (wc.ap.ssid[0] == '\0') {
        // 空 SSID 会被 IDF 拒掉;给一个可用的默认名,免得整条链路起不来
        copy_str((char *)wc.ap.ssid, sizeof(cfg->ap_ssid), "FoloPassport");
        PLOGW(TAG, "AP SSID 为空,改用默认名");
    }
    wc.ap.ssid_len = (uint8_t)strlen((const char *)wc.ap.ssid);
    wc.ap.channel = (uint8_t)LINK_AP_CHANNEL;
    wc.ap.max_connection = 4;  // 手机重连时旧连接可能尚未老化,留出余量避免被拒
    wc.ap.ssid_hidden = 0;
    wc.ap.beacon_interval = 100;

    // 密码是定长 16 字节字段,可能没有 0 结尾:用 field_len 取长度,别用 strlen 越界
    if (field_len(cfg->ap_pass, sizeof(cfg->ap_pass)) >= 8) {
        copy_str((char *)wc.ap.password, sizeof(cfg->ap_pass), cfg->ap_pass);
        wc.ap.authmode = WIFI_AUTH_WPA2_PSK;
    } else {
        // WPA2 硬性下限 8 位:不满足就开开放网络,并把"密码无效"讲清楚,
        // 否则手机照着屏上/BLE 里的密码连会一直失败。
        memset(wc.ap.password, 0, sizeof(wc.ap.password));
        wc.ap.authmode = WIFI_AUTH_OPEN;
        PLOGW(TAG, "AP 密码不足 8 位,已降级为开放网络(对外公布的密码无效)");
    }

    err = esp_wifi_set_config(WIFI_IF_AP, &wc);
    if (err != ESP_OK) {
        PLOGE(TAG, "esp_wifi_set_config 失败: %s", esp_err_to_name(err));
        return err;
    }

    // DHCP server 由 esp_wifi_start() 启动,option 114/DNS 必须在此之前写入。
    configure_portal(cfg);

    err = esp_wifi_start();
    if (err != ESP_OK) {
        PLOGE(TAG, "esp_wifi_start 失败: %s", esp_err_to_name(err));
        return err;
    }
    s_wifi_started = true;
    if (s_ap_netif != NULL) {
        esp_netif_dns_info_t dns = {0};
        dns.ip.type = ESP_IPADDR_TYPE_V4;
        dns.ip.u_addr.ip4.addr = inet_addr(LINK_AP_IP);
        const esp_err_t derr = esp_netif_set_dns_info(s_ap_netif, ESP_NETIF_DNS_MAIN, &dns);
        if (derr != ESP_OK) PLOGW(TAG, "DHCP DNS 设置失败: %s", esp_err_to_name(derr));
    }
    start_dns_server();
    return ESP_OK;
}

// Android 的连通性探测。手机连上 AP 后会请求若干域名下的 /generate_204(国产机型
// 还常用 /gen_204),期望拿到一个"204 No Content"。拿不到 204,系统就认定这块
// Wi-Fi 没有互联网,开着移动数据时会把局域网流量整体切到蜂窝网络 —— 表现就是
// "连上了 AP,但浏览器打不开 192.168.4.1"。这里明确回答 204,让系统保留 Wi-Fi
// 路由;真正需要强制门户弹窗的部分交给 DHCP option 114 + 80 端口 302。
static esp_err_t no_content_handler(httpd_req_t *req) {
    PLOGI(TAG, "连通性探测 %s -> 204", req->uri);
    httpd_resp_set_status(req, "204 No Content");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_send(req, NULL, 0);
    return ESP_OK;
}

// 手机上手动输入 http://lut.passport 时给一个明确的跳转,而不是超时/空白。
// 只监听 80,不承载页面内容;HTTPS 才是真正的应用入口。
static esp_err_t redirect_handler(httpd_req_t *req) {
    const char *target = s_portal_uri[0] ? s_portal_uri : "https://lut.passport/";
    char host[64] = {0};
    if (httpd_req_get_hdr_value_str(req, "Host", host, sizeof(host)) == ESP_OK) {
        if (strcasecmp(host, LINK_WEB_HOST) != 0 &&
            strcasecmp(host, "www." LINK_WEB_HOST) != 0) {
            // 手机可能用 IP 或其它 Host 直接访问 80 端口;这些请求必须跳到
            // 证书 SAN 里也包含的 IP,不能一律跳到域名(域名可能被系统 DNS 绕过)。
            target = s_ip_uri[0] ? s_ip_uri : target;
        }
    }
    PLOGI(TAG, "HTTP 跳转 Host=%s -> %s", host[0] ? host : "-", target);
    httpd_resp_set_status(req, "302 Found");
    httpd_resp_set_hdr(req, "Location", target);
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_send(req, NULL, 0);
    return ESP_OK;
}

// DHCP option 114 让 Android/iOS 把本热点标记为 captive portal;再配合固定域名
// 的 DNS 解析和 80 端口 302,连上 Wi-Fi 后系统会自动弹出网页(或显示“登录网络”通知)。
// 必须在 esp_wifi_start() 之前写 option:之后 DHCP server 已启动,再 stop/start
// 会让部分手机拿不到地址(实测 Meizu 21 Pro 关联成功但没有 DHCP lease)。
static void configure_portal(const link_config_t *cfg) {
    (void)cfg;  // 入口不再携带认证材料；旧客户端的手工/书签链接仍可兼容。
    snprintf(s_portal_uri, sizeof(s_portal_uri), "%s://%s%s/",
             s_https ? "https" : "http", LINK_WEB_HOST, s_https ? "" : ":8080");
    snprintf(s_ip_uri, sizeof(s_ip_uri), "%s://%s%s/",
             s_https ? "https" : "http", LINK_AP_IP, s_https ? "" : ":8080");
    snprintf(s_dhcp_uri, sizeof(s_dhcp_uri), "%s://%s%s/",
             s_https ? "https" : "http", LINK_WEB_HOST, s_https ? "" : ":8080");

    if (s_ap_netif != NULL) {
        // RFC 8910 的 captive-portal URI 不要带 fragment;之前带 #token 的 URI
        // 会让部分 Android DHCP 客户端丢弃整个 offer,表现为关联成功但拿不到 IP。
        esp_err_t err = esp_netif_dhcps_option(s_ap_netif, ESP_NETIF_OP_SET,
                                               ESP_NETIF_CAPTIVEPORTAL_URI, s_dhcp_uri,
                                               (uint32_t)strlen(s_dhcp_uri) + 1);
        if (err != ESP_OK) {
            PLOGW(TAG, "DHCP option 114 设置失败: %s", esp_err_to_name(err));
        }
    }
    PLOGI(TAG, "引导页 URI: %s", s_portal_uri);
}

static void start_http_redirect(void) {
    if (s_redirect_server != 0) return;

    httpd_config_t rc = HTTPD_DEFAULT_CONFIG();
    rc.server_port = 80;
    rc.max_open_sockets = 3;
    rc.lru_purge_enable = true;
    rc.stack_size = 4096;
    // HTTPD_DEFAULT_CONFIG() 的 uri_match_fn 是 NULL,此时 httpd_uri() 只做
    // 精确匹配,"/*" 这种通配写法永远匹配不上,所有请求都会变成 404。
    // 抓包实测:注册了 "/*" 之后每个 Host/路径都回 404,手机端因此看不到
    // 强制门户页面。必须显式指定通配匹配器。
    rc.uri_match_fn = httpd_uri_match_wildcard;
    esp_err_t err = httpd_start(&s_redirect_server, &rc);
    if (err != ESP_OK) {
        PLOGW(TAG, "HTTP 80 跳转服务启动失败: %s", esp_err_to_name(err));
        s_redirect_server = 0;
        return;
    }

    // 必须比 "/*" 先注册:httpd 按注册顺序取第一个匹配的 handler,通配路由会
    // 把 /generate_204 一起吃掉,探测就变成 302,Android 判定"需要登录"。
    static const char *const probe_uris[] = {"/generate_204", "/gen_204"};
    for (size_t i = 0; i < sizeof(probe_uris) / sizeof(probe_uris[0]); i++) {
        httpd_uri_t probe = {
            .uri = probe_uris[i],
            .method = HTTP_GET,
            .handler = no_content_handler,
        };
        err = httpd_register_uri_handler(s_redirect_server, &probe);
        if (err != ESP_OK) {
            PLOGW(TAG, "注册 %s 失败: %s", probe_uris[i], esp_err_to_name(err));
        }
    }

    httpd_uri_t uri = {
        .uri = "/*",
        .method = HTTP_GET,
        .handler = redirect_handler,
    };
    err = httpd_register_uri_handler(s_redirect_server, &uri);
    if (err != ESP_OK) {
        PLOGW(TAG, "HTTP 80 跳转路由注册失败: %s", esp_err_to_name(err));
        httpd_stop(s_redirect_server);
        s_redirect_server = 0;
        return;
    }
    PLOGI(TAG, "HTTP 80 引导已启用 → %s", s_portal_uri);
}

// 每秒巡检一次 httpd 的客户端列表,回收"不是当前会话"的套接字。
//
// 为什么需要:httpd(以及 esp_tls)只给两个槽位,每条连接都是一份 ~24 KB 的 TLS
// 会话。手机页面崩掉、调试浏览器被 kill、或页面在重连时留下半开连接,都会产生
// "TLS 握手完成但没进 /ws 会话"的套接字;这类连接不会被任何 recv 唤醒,也就
// 永远不会自己关闭。槽位占满后,下一次 TLS 握手只能停在半路 —— 页面看到的现象
// 就是状态永远"握手中",重启设备才能恢复。这里主动收尸,让重连能自愈。
static void ws_reap_tick(void *arg) {
    (void)arg;
    if (s_server == 0) return;

    int fds[WS_FD_MAX];
    size_t n = WS_FD_MAX;
    if (httpd_get_client_list(s_server, &n, fds) != ESP_OK) return;

    // 1) 新出现的 fd 建槽,已存在的老一岁;越过阈值的关掉。
    for (size_t i = 0; i < n && i < WS_FD_MAX; i++) {
        const int fd = fds[i];
        if (fd == s_ws_fd) continue;  // 当前会话不按年龄回收
        int slot = -1;
        for (size_t k = 0; k < WS_FD_MAX; k++) {
            if (s_fd_age[k].fd == fd) {
                slot = (int)k;
                break;
            }
        }
        if (slot < 0) {
            for (size_t k = 0; k < WS_FD_MAX; k++) {
                if (s_fd_age[k].fd < 0) {
                    slot = (int)k;
                    break;
                }
            }
            if (slot < 0) continue;  // 槽位满(不可能:WS_FD_MAX ≥ 客户端上限)
            s_fd_age[slot].fd = fd;
            s_fd_age[slot].age_s = 0;
        }
        if (++s_fd_age[slot].age_s >= WS_STALE_SECONDS) {
            PLOGW(TAG, "回收僵死连接 fd=%d(%d s 未进入 WS 会话)", fd, s_fd_age[slot].age_s);
            s_fd_age[slot].fd = -1;
            s_fd_age[slot].age_s = 0;
            httpd_sess_trigger_close(s_server, fd);
        }
    }

    // 2) 已经离开客户端列表的槽位清空,免得 fd 被复用后继承旧年龄。
    for (size_t k = 0; k < WS_FD_MAX; k++) {
        if (s_fd_age[k].fd < 0) continue;
        bool present = false;
        for (size_t i = 0; i < n && i < WS_FD_MAX; i++) {
            if (fds[i] == s_fd_age[k].fd) {
                present = true;
                break;
            }
        }
        if (!present) {
            s_fd_age[k].fd = -1;
            s_fd_age[k].age_s = 0;
        }
    }
}

static esp_err_t register_http_handlers(void) {
    httpd_uri_t uri_root = {
        .uri = "/",
        .method = HTTP_GET,
        .handler = index_get_handler,
    };
    esp_err_t err = httpd_register_uri_handler(s_server, &uri_root);
    if (err != ESP_OK) {
        PLOGE(TAG, "注册 / 失败: %s", esp_err_to_name(err));
        return err;
    }

    httpd_uri_t uri_favicon = {
        .uri = "/favicon.ico",
        .method = HTTP_GET,
        .handler = favicon_get_handler,
    };
    err = httpd_register_uri_handler(s_server, &uri_favicon);
    if (err != ESP_OK) {
        // 图标只是锦上添花,注册失败不影响实时画面
        PLOGW(TAG, "注册 /favicon.ico 失败: %s", esp_err_to_name(err));
    }

    httpd_uri_t uri_ws = {
        .uri = "/ws",
        .method = HTTP_GET,
        .handler = ws_handler,
        .is_websocket = true,
        // 控制帧(PING/CLOSE)交给 httpd:我们不需要自己的 ping 逻辑,
        // 少一个分支就少一次"回错帧"的机会
        .handle_ws_control_frames = false,
    };
    err = httpd_register_uri_handler(s_server, &uri_ws);
    if (err != ESP_OK) {
        PLOGE(TAG, "注册 /ws 失败: %s", esp_err_to_name(err));
        return err;
    }
    return ESP_OK;
}

esp_err_t link_ws_start(const link_config_t *cfg) {
    if (cfg == 0) return ESP_ERR_INVALID_ARG;
    if (s_started) return ESP_ERR_INVALID_STATE;

    // 443 = HTTPS/WSS(手机 getUserMedia 需要安全上下文);8080 = 明文回退。
    // 默认走 TLS,但 TLS 握手缓冲在无 PSRAM 的 C3 上比较紧,失败时不能把整条
    // 链路一起拖死:退回 HTTP,让手机至少还能用拍照导入。
    const bool want_tls = (cfg->port == 0 || cfg->port == LINK_HTTPS_PORT_DEFAULT || cfg->port == 443);
    s_https = want_tls;
    s_port = want_tls ? (uint16_t)LINK_HTTPS_PORT_DEFAULT : ((cfg->port != 0) ? cfg->port : (uint16_t)LINK_PORT_DEFAULT);
    ws_forget_client();

    esp_err_t err = ESP_OK;
    // 发送队列的索引由 s_txq_mux 临界区保护,不再需要跨任务互斥量
    s_txq_head = 0;
    s_txq_tail = 0;
    s_flushing = 0;
    err = ws_start_wifi(cfg);
    if (err != ESP_OK) goto fail;

    if (want_tls) {
        void *tls_server = NULL;
        err = link_https_start(&tls_server, s_port);
        s_server = (httpd_handle_t)tls_server;
        if (err != ESP_OK) {
            PLOGW(TAG, "HTTPS 启动失败(%s),回退到 HTTP 8080(相机将改用系统拍照)",
                  esp_err_to_name(err));
            s_server = 0;
            s_https = false;
            s_port = (uint16_t)LINK_PORT_DEFAULT;
            httpd_config_t hc = HTTPD_DEFAULT_CONFIG();
            hc.server_port = s_port;
            hc.max_open_sockets = 2;
            hc.lru_purge_enable = true;
            hc.stack_size = 6144;
            err = httpd_start(&s_server, &hc);
            if (err != ESP_OK) {
                PLOGE(TAG, "HTTP 回退也失败: %s", esp_err_to_name(err));
                s_server = 0;
                goto fail;
            }
        }
    } else {
        httpd_config_t hc = HTTPD_DEFAULT_CONFIG();
        hc.server_port = s_port;
        hc.max_open_sockets = 2;
        hc.lru_purge_enable = true;
        hc.stack_size = 6144;
        err = httpd_start(&s_server, &hc);
        if (err != ESP_OK) {
            PLOGE(TAG, "httpd_start 失败: %s", esp_err_to_name(err));
            s_server = 0;
            goto fail;
        }
    }

    err = register_http_handlers();
    if (err != ESP_OK) goto fail;

    start_http_redirect();

    s_started = true;

    // 僵死连接回收巡检:1 s 一次,见 ws_reap_tick 的说明。建不出来不影响主功能。
    for (size_t i = 0; i < WS_FD_MAX; i++) {
        s_fd_age[i].fd = -1;
        s_fd_age[i].age_s = 0;
    }
    if (s_reap_timer == 0) {
        const esp_timer_create_args_t reap_args = {
            .callback = ws_reap_tick,
            .name = "ws_reap",
        };
        if (esp_timer_create(&reap_args, &s_reap_timer) == ESP_OK) {
            if (esp_timer_start_periodic(s_reap_timer, 1000 * 1000) != ESP_OK) {
                PLOGW(TAG, "僵死连接巡检启动失败");
            }
        } else {
            PLOGW(TAG, "僵死连接巡检创建失败");
        }
    }
    // 密码按 link.h 的约定打在串口日志里(令牌不打印)。精度上限 = 字段容量,
    // 配置里没有 0 结尾也不会读越界。
    PLOGI(TAG, "SoftAP 就绪 ssid=%.31s pass=%.15s ip=%s %s://%s:%u/", cfg->ap_ssid, cfg->ap_pass,
          LINK_AP_IP, s_https ? "https" : "http", LINK_WEB_HOST, (unsigned)s_port);
    return ESP_OK;

fail:
    // 任何一步失败都整段回滚,不留半启动状态(link_ws_stop 自身幂等)
    link_ws_stop();
    return err;
}

void link_ws_stop(void) {
    if (s_reap_timer != 0) {
        esp_timer_stop(s_reap_timer);
        esp_timer_delete(s_reap_timer);
        s_reap_timer = 0;
    }
    if (s_redirect_server != 0) {
        const esp_err_t rerr = httpd_stop(s_redirect_server);
        if (rerr != ESP_OK) PLOGW(TAG, "httpd_stop(redirect): %s", esp_err_to_name(rerr));
        s_redirect_server = 0;
    }
    if (s_server != 0) {
        if (s_https) {
            link_https_stop((void *)s_server);
        } else {
            const esp_err_t err = httpd_stop(s_server);
            if (err != ESP_OK) PLOGW(TAG, "httpd_stop: %s", esp_err_to_name(err));
        }
        s_server = 0;
    }
    stop_dns_server();
    s_portal_uri[0] = '\0';
    if (s_wifi_started) {
        esp_wifi_stop();
        s_wifi_started = false;
    }
    if (s_wifi_inited) {
        esp_wifi_deinit();
        s_wifi_inited = false;
    }
    if (s_ap_netif != 0) {
        esp_netif_destroy(s_ap_netif);
        s_ap_netif = 0;
    }
    if (s_started) PLOGI(TAG, "WS 数据面已停止");
    s_started = false;
    s_port = 0;
    ws_forget_client();
}

// ---------------------------------------------------------------------------
// 发送与状态查询
// ---------------------------------------------------------------------------

esp_err_t link_ws_send_text(const char *json, size_t len) {
    if (json == 0 || len == 0) return ESP_ERR_INVALID_ARG;
    if (!s_started || s_server == 0) return ESP_ERR_INVALID_STATE;

    const int fd = s_ws_fd;
    if (fd < 0) return ESP_ERR_INVALID_STATE;  // 还没有客户端

    // httpd 的客户端列表是唯一可信来源:对端掉线后 fd 会被回收再复用,
    // 只信自己记的那个数字有发错人的风险。
    int fds[WS_FD_MAX];
    size_t n = WS_FD_MAX;  // 入参是上限,出参是实际数量
    const esp_err_t err = httpd_get_client_list(s_server, &n, fds);
    if (err != ESP_OK) {
        PLOGW(TAG, "取客户端列表失败: %s", esp_err_to_name(err));
        return err;
    }
    bool found = false;
    for (size_t i = 0; i < n && i < WS_FD_MAX; i++) {
        if (fds[i] == fd) {
            found = true;
            break;
        }
    }
    if (!found) {
        ws_forget_client();
        return ESP_ERR_INVALID_STATE;
    }

    if (!ws_tx_enqueue(json, len)) {
        // 队列满说明 httpd 任务没能及时 flush(通常是对端不读、套接字写阻塞)。
        // 只记首次与每 100 次,免得一次阻塞把日志刷爆。
        if (s_txq_full_count++ % 100u == 0u) {
            PLOGW(TAG, "发送队列已满,丢弃 %u 字节(累计 %u)", (unsigned)len,
                  (unsigned)s_txq_full_count);
        }
        return ESP_ERR_NO_MEM;
    }
    // 只入队,不在这里写套接字:httpd 任务可能正卡在 mbedtls 的 recv 里,
    // 同一时刻对它写会让明文流错位。真正发出去由 ws_handler 前后两次 flush 完成,
    // 手机端每秒一条 ping 保证空闲时也有人唤醒 httpd 任务。
    return ESP_OK;
}

uint16_t link_ws_port(void) { return s_started ? s_port : 0; }

bool link_ws_is_https(void) { return s_started && s_https; }

bool link_ws_client_connected(void) {
    if (!s_started || s_server == 0) return false;
    if (s_ws_fd < 0) return false;
    const int64_t last = s_last_rx_us;
    if (last <= 0) return false;
    return (esp_timer_get_time() - last) < (int64_t)WS_CLIENT_TIMEOUT_US;
}

int link_ws_rssi(void) {
    if (!s_wifi_started) return 0;
    wifi_sta_list_t list;
    memset(&list, 0, sizeof(list));
    if (esp_wifi_ap_get_sta_list(&list) == ESP_OK && list.num > 0) {
        return (int)list.sta[0].rssi;
    }
    return 0;  // 无客户端:上层按"未知"处理
}
