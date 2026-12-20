// components/link/src/link_ble.c
// 控制面:一个自定义服务 + 两个特征。
//   info(只读)   :读出 "ssid|pass|ip|port|token|fw_ver|ble",让手机在接 Wi-Fi 之前
//                  就把连接信息拿到(省掉"设备屏小、密码难抄"这一步)。
//   ctrl(写+notify):手机把 hello/state/bye 写进来,设备用 notify 把 ack/state 推回去。
//
// 为什么 BLE 只做控制面:2.4 GHz 共存下 BLE 有效吞吐远小于一帧 16 KB 的 10 fps 需求,
// 传帧必须走 Wi-Fi;BLE 的职责只是"把 Wi-Fi 的连接参数递给手机"。
//
// 未启用 BT(或选的不是 NimBLE)时整篇退化成空实现:start 返回 ESP_ERR_NOT_SUPPORTED,
// 让 link.c 记一条警告后继续跑 Wi-Fi 链路。
#include "link_internal.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "plog.h"

static const char *TAG = "link_ble";

// 只有"BT 打开"且"host 是 NimBLE"才编译真实实现。CONFIG_BT_ENABLED 打开但选了
// Bluedroid 时,NimBLE 头文件根本不存在,硬编译必然失败,所以两个条件都判。
// 用嵌套 #ifdef 而不是一条 #if ... && CONFIG_BT_ENABLED:后者在宏未定义时依赖
// "未定义标识符当 0"的规则,遇到 -Wundef 会刷警告。
#ifdef CONFIG_BT_ENABLED
#if CONFIG_BT_ENABLED
#if defined(CONFIG_BT_NIMBLE_ENABLED) && CONFIG_BT_NIMBLE_ENABLED
#define LINK_BLE_REAL 1
#endif
#endif
#endif

#ifndef LINK_BLE_REAL
#define LINK_BLE_REAL 0
#endif

#if LINK_BLE_REAL

#include <stdio.h>
#include <string.h>

#include "esp_err.h"
#include "host/ble_att.h"
#include "host/ble_gap.h"
#include "host/ble_gatt.h"
#include "host/ble_hs.h"
#include "host/ble_hs_adv.h"
#include "host/ble_hs_id.h"
#include "host/ble_hs_mbuf.h"
#include "host/ble_uuid.h"
#include "host/util/util.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "os/os_mbuf.h"
#include "services/gap/ble_svc_gap.h"
#include "services/gatt/ble_svc_gatt.h"

#define BLE_DEVICE_NAME "FoloPassport"   // 与仓库基线广播名保持一致
#define BLE_INFO_MAX 160                 // info 特征一行文本的上限
#define BLE_CTRL_MAX 256                 // ctrl 特征一次写入的上限(单次 MTU 内)

// ---------------------------------------------------------------------------
// UUID
// ---------------------------------------------------------------------------
// 服务 UUID 的人类可读形式(手机端/nRF Connect 显示):
//   50415353-504f-5254-2d42-534352000001
// 前 13 个字节就是 ASCII "PASSPORT-BSCR",后 3 字节是 00 00 01 —— 抓包时肉眼可认。
// BLE_UUID128_INIT 的入参是"小端顺序"(value[0] 是最低有效字节),所以下面按倒序写。
// 三个 UUID 都是 static 而非 static const:ble_hs_adv_fields.uuids128 的指针类型在不同
// NimBLE 版本里 const 限定不一致,留成可写指针两边都能编过(我们从不改它)。
static ble_uuid128_t s_svc_uuid = BLE_UUID128_INIT(
    0x01, 0x00, 0x00, 0x52, 0x43, 0x53, 0x42, 0x2d, 0x54, 0x52, 0x4f, 0x50, 0x53, 0x53, 0x41, 0x50);
// info 特征:...-534352000002
static ble_uuid128_t s_info_uuid = BLE_UUID128_INIT(
    0x02, 0x00, 0x00, 0x52, 0x43, 0x53, 0x42, 0x2d, 0x54, 0x52, 0x4f, 0x50, 0x53, 0x53, 0x41, 0x50);
// ctrl 特征:...-534352000003
static ble_uuid128_t s_ctrl_uuid = BLE_UUID128_INIT(
    0x03, 0x00, 0x00, 0x52, 0x43, 0x53, 0x42, 0x2d, 0x54, 0x52, 0x4f, 0x50, 0x53, 0x53, 0x41, 0x50);

// ---------------------------------------------------------------------------
// 状态
// ---------------------------------------------------------------------------

static bool s_started;
static uint8_t s_own_addr_type;
static uint16_t s_conn_handle = BLE_HS_CONN_HANDLE_NONE;
static uint16_t s_ctrl_val_handle;  // ctrl 特征的值句柄:notify 必须用它
static char s_ctrl[BLE_CTRL_MAX];   // 写入落地缓冲(静态:写入路径不分配)
static char s_info[BLE_INFO_MAX];   // info 读出缓冲(静态:读路径不分配)

static int info_chr_access(uint16_t conn_handle, uint16_t attr_handle,
                           struct ble_gatt_access_ctxt *ctxt, void *arg);
static int ctrl_chr_access(uint16_t conn_handle, uint16_t attr_handle,
                           struct ble_gatt_access_ctxt *ctxt, void *arg);

// 特征表(以全 0 元素结尾)。保持非 const:NimBLE 注册时会把值句柄回填进来。
// NimBLE 2.x 的 ble_gatt_chr_def 只认 .uuid(ble_uuid_t*),没有 .uuid128 成员,
// 所以 128 位 UUID 要取 &s_xxx_uuid.u。
static struct ble_gatt_chr_def s_chrs[] = {
    {
        .uuid = &s_info_uuid.u,
        .access_cb = info_chr_access,
        .flags = BLE_GATT_CHR_F_READ,
    },
    {
        .uuid = &s_ctrl_uuid.u,
        .access_cb = ctrl_chr_access,
        // NOTIFY 时 NimBLE 会自动补上 CCCD 描述符,不需要另外声明
        .flags = BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_NOTIFY,
    },
    {0},  // 结尾哨兵
};

static const struct ble_gatt_svc_def s_svcs[] = {
    {
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = &s_svc_uuid.u,
        .characteristics = s_chrs,
    },
    {0},  // 结尾哨兵
};

// ---------------------------------------------------------------------------
// 特征读写
// ---------------------------------------------------------------------------

static int info_chr_access(uint16_t conn_handle, uint16_t attr_handle,
                           struct ble_gatt_access_ctxt *ctxt, void *arg) {
    (void)conn_handle;
    (void)attr_handle;
    (void)arg;

    if (ctxt->op != BLE_GATT_ACCESS_OP_READ_CHR) return BLE_ATT_ERR_UNLIKELY;

    const link_config_t *cfg = link_get_config();
    const uint16_t port = (cfg != 0 && cfg->port != 0) ? cfg->port : (uint16_t)LINK_PORT_DEFAULT;
    // 配置里都是定长数组,可能没有 0 结尾:每个 %s 都带精度上限(字段容量 - 1),
    // 既不会读越界,也让 GCC 能算出最长 117 字节 < 缓冲,免得 -Wformat-truncation 报警
    const int n = snprintf(s_info, sizeof(s_info), "%.31s|%.15s|%s|%u|%.19s|%.23s|ble",
                           (cfg != 0) ? cfg->ap_ssid : "", (cfg != 0) ? cfg->ap_pass : "",
                           LINK_AP_IP, (unsigned)port, (cfg != 0) ? cfg->token : "",
                           (cfg != 0) ? cfg->fw_ver : "");
    if (n < 0) return BLE_ATT_ERR_UNLIKELY;
    // 长度固定,超了只可能是配置字段异常:截断照发,手机上至少还能看到前几段
    const uint16_t len = ((size_t)n >= sizeof(s_info)) ? (uint16_t)(sizeof(s_info) - 1) : (uint16_t)n;
    if ((size_t)n >= sizeof(s_info)) PLOGW(TAG, "info 文本被截断(%d 字节)", n);

    if (os_mbuf_append(ctxt->om, s_info, len) != 0) return BLE_ATT_ERR_INSUFFICIENT_RES;
    return 0;
}

static int ctrl_chr_access(uint16_t conn_handle, uint16_t attr_handle,
                           struct ble_gatt_access_ctxt *ctxt, void *arg) {
    (void)arg;

    if (ctxt->op != BLE_GATT_ACCESS_OP_WRITE_CHR) return BLE_ATT_ERR_UNLIKELY;

    const uint16_t len = OS_MBUF_PKTLEN(ctxt->om);
    if (len == 0) return 0;
    if (len >= (uint16_t)sizeof(s_ctrl)) {
        PLOGW(TAG, "BLE 写入超限(%u),丢弃", (unsigned)len);
        return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    }
    if (os_mbuf_copydata(ctxt->om, 0, len, s_ctrl) != 0) return BLE_ATT_ERR_UNLIKELY;
    s_ctrl[len] = '\0';

    // 顺手把句柄记下来:notify 只能在"知道值句柄 + 知道 conn_handle"时发得出去
    s_ctrl_val_handle = attr_handle;
    s_conn_handle = conn_handle;

    // 注意:BLE 一次写入受 MTU 限制(默认 23 → 20 字节负载),写 hello 需要
    // CONFIG_BT_NIMBLE_ATT_PREFERRED_MTU 放大到 128 以上,并在手机侧协商。
    // 超长写(long write)会被协议栈拆成多次回调,那不是"一条消息",这里不做拼接。
    link_ingest_ctrl(LINK_TRANSPORT_BLE, s_ctrl, len);
    return 0;
}

// ---------------------------------------------------------------------------
// 广播与连接事件
// ---------------------------------------------------------------------------

static void ble_advertise(void);

static int ble_gap_event_cb(struct ble_gap_event *event, void *arg) {
    (void)arg;
    switch (event->type) {
        case BLE_GAP_EVENT_CONNECT:
            if (event->connect.status == 0) {
                s_conn_handle = event->connect.conn_handle;
                PLOGI(TAG, "手机已连接(conn=%u)", (unsigned)s_conn_handle);
                link_notify_connected(LINK_TRANSPORT_BLE);
            } else {
                PLOGW(TAG, "连接失败(status=%d),重新广播", event->connect.status);
                ble_advertise();
            }
            return 0;

        case BLE_GAP_EVENT_DISCONNECT:
            PLOGI(TAG, "手机断开(reason=%d)", event->disconnect.reason);
            s_conn_handle = BLE_HS_CONN_HANDLE_NONE;
            link_notify_disconnected(LINK_TRANSPORT_BLE);
            ble_advertise();  // 没连接时一直可被搜到
            return 0;

        case BLE_GAP_EVENT_ADV_COMPLETE:
            ble_advertise();
            return 0;

        case BLE_GAP_EVENT_MTU:
            PLOGI(TAG, "MTU 协商完成: %u", (unsigned)event->mtu.value);
            return 0;

        case BLE_GAP_EVENT_SUBSCRIBE:
            PLOGI(TAG, "订阅变化 attr=%u notify=%d", (unsigned)event->subscribe.attr_handle,
                  (int)event->subscribe.cur_notify);
            if (event->subscribe.cur_notify) s_ctrl_val_handle = event->subscribe.attr_handle;
            return 0;

        default:
            return 0;
    }
}

static void ble_advertise(void) {
    struct ble_hs_adv_fields fields;
    memset(&fields, 0, sizeof(fields));
    fields.flags = BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP;
    fields.name = (uint8_t *)BLE_DEVICE_NAME;
    fields.name_len = (uint8_t)strlen(BLE_DEVICE_NAME);
    fields.name_is_complete = 1;

    int rc = ble_gap_adv_set_fields(&fields);
    if (rc != 0) {
        PLOGW(TAG, "广播字段设置失败 rc=%d", rc);
        return;
    }

    // 128-bit 服务 UUID 放扫描响应里:广播包 31 字节装不下(flags+名字已占 17)
    struct ble_hs_adv_fields rsp;
    memset(&rsp, 0, sizeof(rsp));
    rsp.uuids128 = &s_svc_uuid;
    rsp.num_uuids128 = 1;
    rsp.uuids128_is_complete = 1;
    rc = ble_gap_adv_rsp_set_fields(&rsp);
    if (rc != 0) PLOGW(TAG, "扫描响应设置失败 rc=%d", rc);

    struct ble_gap_adv_params params;
    memset(&params, 0, sizeof(params));
    params.conn_mode = BLE_GAP_CONN_MODE_UND;
    params.disc_mode = BLE_GAP_DISC_MODE_GEN;

    rc = ble_gap_adv_start(s_own_addr_type, 0, BLE_HS_FOREVER, &params, ble_gap_event_cb, 0);
    if (rc != 0) {
        PLOGW(TAG, "广播启动失败 rc=%d", rc);
    } else {
        PLOGI(TAG, "BLE 广播中,名称 %s", BLE_DEVICE_NAME);
    }
}

// ---------------------------------------------------------------------------
// host 生命周期
// ---------------------------------------------------------------------------

static void ble_on_reset(int reason) {
    PLOGW(TAG, "NimBLE 复位(reason=%d)", reason);
    s_conn_handle = BLE_HS_CONN_HANDLE_NONE;
}

static void ble_on_sync(void) {
    int rc = ble_hs_util_ensure_addr(0);
    if (rc != 0) {
        PLOGE(TAG, "ble_hs_util_ensure_addr 失败 rc=%d", rc);
        return;
    }
    rc = ble_hs_id_infer_auto(0, &s_own_addr_type);
    if (rc != 0) {
        PLOGE(TAG, "ble_hs_id_infer_auto 失败 rc=%d", rc);
        return;
    }
    PLOGI(TAG, "NimBLE 同步完成(addr_type=%u)", (unsigned)s_own_addr_type);
    ble_advertise();
}

static void ble_host_task(void *param) {
    (void)param;
    PLOGI(TAG, "NimBLE host 任务启动");
    nimble_port_run();  // 直到 nimble_port_stop() 被调用
    nimble_port_freertos_deinit();
}

// ---------------------------------------------------------------------------
// 对外接口
// ---------------------------------------------------------------------------

esp_err_t link_ble_start(const link_config_t *cfg) {
    if (cfg == 0) return ESP_ERR_INVALID_ARG;
    if (s_started) return ESP_ERR_INVALID_STATE;

    // dsc_handle 在顶部声明:后面几处 goto fail 都在这之后,躲开"跳过初始化"类警告
    uint16_t dsc_handle = 0;
    esp_err_t err = nimble_port_init();
    if (err != ESP_OK) {
        PLOGE(TAG, "nimble_port_init 失败: %s", esp_err_to_name(err));
        return err;
    }

    ble_hs_cfg.sync_cb = ble_on_sync;
    ble_hs_cfg.reset_cb = ble_on_reset;

    ble_svc_gap_init();
    ble_svc_gatt_init();

    int rc = ble_svc_gap_device_name_set(BLE_DEVICE_NAME);
    if (rc != 0) PLOGW(TAG, "设置设备名失败 rc=%d", rc);

    rc = ble_gatts_count_cfg(s_svcs);
    if (rc != 0) {
        PLOGE(TAG, "ble_gatts_count_cfg 失败 rc=%d", rc);
        goto fail;
    }
    rc = ble_gatts_add_svcs(s_svcs);
    if (rc != 0) {
        PLOGE(TAG, "ble_gatts_add_svcs 失败 rc=%d", rc);
        goto fail;
    }

    // 先把 ctrl 的值句柄查出来,这样即使手机还没写过数据也能 notify。
    // 查不到不致命:第一次写入或订阅时会在回调里补上。
    // dsc_handle 传真实变量而不是 NULL:不同版本对 NULL 的容忍度不一样。
    s_ctrl_val_handle = 0;
    (void)ble_gatts_find_chr(&s_svc_uuid.u, &s_ctrl_uuid.u, &dsc_handle, &s_ctrl_val_handle);

    nimble_port_freertos_init(ble_host_task);
    s_started = true;
    PLOGI(TAG, "BLE 控制面已启动 名称=%s", BLE_DEVICE_NAME);
    return ESP_OK;

fail:
    (void)nimble_port_deinit();
    s_started = false;
    return ESP_FAIL;
}

void link_ble_stop(void) {
    if (!s_started) return;  // 幂等
    s_started = false;

    // nimble_port_stop 会等 host 任务从 nimble_port_run 里退出来
    const esp_err_t err = nimble_port_stop();
    if (err != ESP_OK) PLOGW(TAG, "nimble_port_stop: %s", esp_err_to_name(err));
    (void)nimble_port_deinit();

    s_conn_handle = BLE_HS_CONN_HANDLE_NONE;
    s_ctrl_val_handle = 0;
    PLOGI(TAG, "BLE 控制面已停止");
}

esp_err_t link_ble_send_text(const char *json, size_t len) {
    if (json == 0 || len == 0) return ESP_ERR_INVALID_ARG;
    if (!s_started) return ESP_ERR_INVALID_STATE;
    if (s_conn_handle == BLE_HS_CONN_HANDLE_NONE || s_ctrl_val_handle == 0) {
        return ESP_ERR_INVALID_STATE;  // 没有已连上的客户端(或还不知道值句柄)
    }
    if (len > 0xFFFFu) return ESP_ERR_INVALID_ARG;

    struct os_mbuf *om = ble_hs_mbuf_from_flat(json, (uint16_t)len);
    if (om == 0) return ESP_ERR_NO_MEM;

    // 成功与否这个 mbuf 都归协议栈:不要自己再释放
    const int rc = ble_gatts_notify_custom(s_conn_handle, s_ctrl_val_handle, om);
    if (rc != 0) {
        PLOGW(TAG, "notify 失败 rc=%d", rc);
        return ESP_FAIL;
    }
    return ESP_OK;
}

bool link_ble_client_connected(void) {
    // "能收通知"才算连上:只有 conn_handle 而没有值句柄时 notify 发不出去
    return s_started && s_conn_handle != BLE_HS_CONN_HANDLE_NONE && s_ctrl_val_handle != 0;
}

#else  // !LINK_BLE_REAL:BT 未启用或 host 不是 NimBLE

esp_err_t link_ble_start(const link_config_t *cfg) {
    (void)cfg;
    PLOGW(TAG, "BT/NimBLE 未启用,BLE 控制面不可用");
    return ESP_ERR_NOT_SUPPORTED;
}

void link_ble_stop(void) {
    // 空实现:没有启动过,不需要清理
}

esp_err_t link_ble_send_text(const char *json, size_t len) {
    (void)json;
    (void)len;
    return ESP_ERR_NOT_SUPPORTED;
}

bool link_ble_client_connected(void) {
    return false;
}

#endif  // LINK_BLE_REAL
