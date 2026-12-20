// components/link/include/link_proto.h
// 协议 v1 的纯逻辑层:解帧、序号窗口、限速、控制面 JSON 的构造与解析。
//
// 这里【不 include 任何 ESP-IDF 头文件】,目的只有一个:让整套判定逻辑能在 PC 上
// 用 gcc 直接跑测试(firmware/tests)。固件里真正碰网络的代码在 link_net/link_ws。
//
// 所有常量都来自生成的 passport_protocol.h(由 protocol/tools/gen_code.py 从
// protocol/schema/wire.json 生成),因此这里没有第二个事实来源。
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "passport_protocol.h"

// ---------------------------------------------------------------------------
// 帧
// ---------------------------------------------------------------------------

typedef struct {
    uint8_t ver;
    uint8_t type;
    uint8_t flags;
    uint8_t fmt;
    uint16_t w;
    uint16_t h;
    uint16_t y0;
    uint16_t rows;
    uint16_t payload_len;
    uint32_t seq;
    uint32_t ts_ms;
} link_frame_hdr_t;

typedef struct {
    link_frame_hdr_t hdr;
    const uint8_t *payload;  // 指向调用者提供的缓冲,生命周期由调用者保证
} link_frame_t;

// 按 wire.json 的 validation_order 校验并解出一帧。成功返回 OK 且 *out 有效。
// 失败时 *out 内容未定义;返回的错误码就是该帧应回的 ack.code。
passport_err_t link_decode_frame(const uint8_t *buf, size_t len, link_frame_t *out);

// 编码一帧(固件侧不发帧,这里给测试与 PC 侧工具复用)。
// 返回写入字节数,cap 不足返回 0。
size_t link_encode_frame(const link_frame_hdr_t *hdr, const uint8_t *payload, uint8_t *out, size_t cap);

// ---------------------------------------------------------------------------
// 序号窗口:32 位滑窗,接受在途乱序,拒绝重复与超窗
// ---------------------------------------------------------------------------

typedef struct {
    bool valid;             // 尚未收到任何序号时为 false
    uint32_t highest;       // 已接受的最高序号
    uint32_t bitmap;        // bit i = (highest - i) 已见过,bit0 恒为 1
    uint32_t accepted;
    uint32_t dropped;       // ERR_SEQ 次数(重复 + 超窗)
    uint32_t duplicates;    // 其中属于"重复"的部分,便于区分网络重发与真丢包
} link_seqwin_t;

void link_seqwin_reset(link_seqwin_t *w);
passport_err_t link_seqwin_accept(link_seqwin_t *w, uint32_t seq);

// ---------------------------------------------------------------------------
// 限速闸门:按 fps 上限算出最小帧间隔
// ---------------------------------------------------------------------------

typedef struct {
    uint32_t min_interval_ms;
    uint64_t next_ms;
    bool primed;
} link_rate_t;

// fps_cap = 0 表示暂停接收(低电或未就绪)。
void link_rate_init(link_rate_t *r, uint32_t fps_cap);
void link_rate_set_cap(link_rate_t *r, uint32_t fps_cap);
bool link_rate_allow(link_rate_t *r, uint64_t now_ms);

// ---------------------------------------------------------------------------
// 图像边界闸门:限速按"张"算,一张图里的所有条带整体放行、整体丢弃
// ---------------------------------------------------------------------------
// 手机端一张图分 6 条带推送(180x40 一条),而 caps.fps_max 说的是"张/秒"。
// 若按条带逐条限速,一张图里只有第一条能满足最小间隔,其余全被丢,
// 屏幕上就只剩顶部 20 行在动。
// 这里用 y0 回绕识别新的一张图:y0 不大于上一条带的 y0 即视为新图开始。

typedef struct {
    bool have_prev;   // 是否已经见过条带
    bool admitted;    // 当前这张图是否已放行
    uint16_t last_y0; // 上一条带的 y0
} link_picture_t;

void link_picture_reset(link_picture_t *p);

// 返回 true 表示这一条带应当收下。
// 新图的第一条带按 fps 上限判定一次,整张图其余条带沿用这次判定;
// 被限速丢掉的那张图,其后续条带也一律丢弃,不会渲染出半张旧半张新的画面。
// out_new_picture 非空时写入"这一条带是否开启了新图"(fps 统计用)。
bool link_picture_gate(link_rate_t *r, link_picture_t *p, uint16_t y0, uint64_t now_ms,
                       bool *out_new_picture);

// ---------------------------------------------------------------------------
// 控制面 JSON(构造)
// ---------------------------------------------------------------------------

typedef struct {
    const char *device_id;
    const char *fw_ver;
    bool online;
    int battery_pct;      // -1 = 未知
    uint32_t fps;
    uint32_t dropped;
    uint32_t seq_last;
    uint64_t uptime_ms;
    int rssi_dbm;         // 0 = 未知,负数为 dBm
    const char *last_error;  // NULL 时不输出该字段
    uint32_t id;          // 递增消息号
} link_state_t;

// 返回写入的字节数;cap 不足返回 0(调用者应视为内部错误,不发半截 JSON)。
size_t link_ctrl_state(char *buf, size_t cap, const link_state_t *st);
size_t link_ctrl_ack(char *buf, size_t cap, uint32_t seq, passport_err_t code);
size_t link_ctrl_bye(char *buf, size_t cap, const char *reason);

// ---------------------------------------------------------------------------
// 控制面 JSON(解析):只够读 hello 用,深度感知,不依赖 cJSON
// ---------------------------------------------------------------------------

bool link_json_get_string(const char *json, size_t len, const char *key, char *out, size_t cap);
bool link_json_get_int(const char *json, size_t len, const char *key, long *out);
bool link_json_has(const char *json, size_t len, const char *key);

// hello 的语义校验:proto/版本/device_id/caps 必须存在。新页面无需 token;
// 兼容旧页面:只有 JSON 带了 token 字段时才要求它与设备配置匹配,空值/错值不放行。
// 返回 OK / ERR_VER(版本不符) / ERR_NO_SESSION(token 不符) / ERR_FMT(缺字段或类型不符)。
passport_err_t link_validate_hello(const char *json, size_t len, const char *expected_token);

// 防时序侧信道:等长比较,长度不同直接 false。
bool link_token_match(const char *given, const char *expected);

// 错误码 -> 名字(日志与 state.last_error 用)。未知码返回 "ERR_UNKNOWN"。
const char *link_err_name(passport_err_t code);

// bye 的 reason 只允许这四个,与 ctrl.schema.json 的枚举一致。
bool link_reason_valid(const char *reason);
