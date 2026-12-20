// components/link/src/link_proto.c
#include "link_proto.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// ---------------------------------------------------------------------------
// 小工具
// ---------------------------------------------------------------------------

static uint16_t rd_u16(const uint8_t *p) {
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t rd_u32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void wr_u16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xFF);
    p[1] = (uint8_t)(v >> 8);
}

static void wr_u32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFF);
    p[1] = (uint8_t)((v >> 8) & 0xFF);
    p[2] = (uint8_t)((v >> 16) & 0xFF);
    p[3] = (uint8_t)((v >> 24) & 0xFF);
}

// type 的合法取值与 wire.json 的 enum 完全一致(frame/ctrl/ack/hello),
// 不做"只接受 frame"的额外收紧:二进制通道上收到的任何合法 type 都要能被解出来,
// 由上层(inlink_ingest_frame)按 type 分派。
static bool type_valid(uint8_t type) {
    return type == (uint8_t)PASSPORT_TYPE_FRAME || type == (uint8_t)PASSPORT_TYPE_CTRL ||
           type == (uint8_t)PASSPORT_TYPE_ACK || type == (uint8_t)PASSPORT_TYPE_HELLO;
}

static bool fmt_valid(uint8_t fmt) {
    return fmt == (uint8_t)PASSPORT_FMT_RGB565 || fmt == (uint8_t)PASSPORT_FMT_RLE565;
}

// ---------------------------------------------------------------------------
// 帧
// ---------------------------------------------------------------------------

passport_err_t link_decode_frame(const uint8_t *buf, size_t len, link_frame_t *out) {
    if (buf == 0 || out == 0) return ERR_INTERNAL;
    if (len < (size_t)PASSPORT_PROTO_HEADER_SIZE) return ERR_LEN;

    // 1) magic
    if (buf[PASSPORT_PROTO_MAGIC_OFFSET] != (uint8_t)PASSPORT_PROTO_MAGIC0 ||
        buf[PASSPORT_PROTO_MAGIC_OFFSET + 1] != (uint8_t)PASSPORT_PROTO_MAGIC1) {
        return ERR_MAGIC;
    }

    link_frame_hdr_t hdr;
    hdr.ver = buf[PASSPORT_PROTO_VER_OFFSET];
    hdr.type = buf[PASSPORT_PROTO_TYPE_OFFSET];
    hdr.flags = buf[PASSPORT_PROTO_FLAGS_OFFSET];
    hdr.fmt = buf[PASSPORT_PROTO_FMT_OFFSET];
    hdr.w = rd_u16(&buf[PASSPORT_PROTO_W_OFFSET]);
    hdr.h = rd_u16(&buf[PASSPORT_PROTO_H_OFFSET]);
    hdr.y0 = rd_u16(&buf[PASSPORT_PROTO_Y0_OFFSET]);
    hdr.rows = rd_u16(&buf[PASSPORT_PROTO_ROWS_OFFSET]);
    hdr.payload_len = rd_u16(&buf[PASSPORT_PROTO_PAYLOAD_LEN_OFFSET]);
    hdr.seq = rd_u32(&buf[PASSPORT_PROTO_SEQ_OFFSET]);
    hdr.ts_ms = rd_u32(&buf[PASSPORT_PROTO_TS_MS_OFFSET]);

    // 2) ver
    if (hdr.ver != (uint8_t)PASSPORT_PROTO_VERSION) return ERR_VER;
    // 3) type
    if (!type_valid(hdr.type)) return ERR_TYPE;
    // 4) payload_len:先看硬上限,再要求声明长度与实际字节数一致
    if (hdr.payload_len > (uint16_t)PASSPORT_PROTO_MAX_PAYLOAD) return ERR_LEN;
    if (len - (size_t)PASSPORT_PROTO_HEADER_SIZE != (size_t)hdr.payload_len) return ERR_LEN;
    // 5) fmt
    if (!fmt_valid(hdr.fmt)) return ERR_FMT;
    // 6) bounds
    if (hdr.w < 1 || hdr.w > (uint16_t)PASSPORT_PROTO_PANEL_W) return ERR_BOUNDS;
    if (hdr.h < 1 || hdr.h > (uint16_t)PASSPORT_PROTO_PANEL_H) return ERR_BOUNDS;
    if (hdr.rows < 1 || hdr.rows > (uint16_t)PASSPORT_PROTO_PANEL_H) return ERR_BOUNDS;
    if (hdr.y0 > (uint16_t)(PASSPORT_PROTO_PANEL_H - 1)) return ERR_BOUNDS;
    if ((uint32_t)hdr.y0 + hdr.rows > hdr.h) return ERR_BOUNDS;
    // 7) oversize 与 flags 一致性:原始 RGB565 条带必须正好 w*rows*bpp 字节
    if (hdr.fmt == (uint8_t)PASSPORT_FMT_RGB565) {
        if (hdr.flags & 0x01) return ERR_FMT;
        const uint32_t expected = (uint32_t)hdr.w * hdr.rows * PASSPORT_PROTO_BPP;
        if ((uint32_t)hdr.payload_len != expected) return ERR_OVERSIZE;
    }

    out->hdr = hdr;
    out->payload = &buf[PASSPORT_PROTO_HEADER_SIZE];
    return OK;
}

size_t link_encode_frame(const link_frame_hdr_t *hdr, const uint8_t *payload, uint8_t *out, size_t cap) {
    if (hdr == 0 || out == 0) return 0;
    if (hdr->payload_len > (uint16_t)PASSPORT_PROTO_MAX_PAYLOAD) return 0;
    const size_t total = (size_t)PASSPORT_PROTO_HEADER_SIZE + hdr->payload_len;
    if (total > cap) return 0;
    if (payload == 0 && hdr->payload_len != 0) return 0;

    memset(out, 0, PASSPORT_PROTO_HEADER_SIZE);
    out[PASSPORT_PROTO_MAGIC_OFFSET] = (uint8_t)PASSPORT_PROTO_MAGIC0;
    out[PASSPORT_PROTO_MAGIC_OFFSET + 1] = (uint8_t)PASSPORT_PROTO_MAGIC1;
    out[PASSPORT_PROTO_VER_OFFSET] = hdr->ver;
    out[PASSPORT_PROTO_TYPE_OFFSET] = hdr->type;
    out[PASSPORT_PROTO_FLAGS_OFFSET] = hdr->flags;
    out[PASSPORT_PROTO_FMT_OFFSET] = hdr->fmt;
    wr_u16(&out[PASSPORT_PROTO_W_OFFSET], hdr->w);
    wr_u16(&out[PASSPORT_PROTO_H_OFFSET], hdr->h);
    wr_u16(&out[PASSPORT_PROTO_Y0_OFFSET], hdr->y0);
    wr_u16(&out[PASSPORT_PROTO_ROWS_OFFSET], hdr->rows);
    wr_u16(&out[PASSPORT_PROTO_PAYLOAD_LEN_OFFSET], hdr->payload_len);
    wr_u32(&out[PASSPORT_PROTO_SEQ_OFFSET], hdr->seq);
    wr_u32(&out[PASSPORT_PROTO_TS_MS_OFFSET], hdr->ts_ms);
    if (hdr->payload_len) memcpy(&out[PASSPORT_PROTO_HEADER_SIZE], payload, hdr->payload_len);
    return total;
}

// ---------------------------------------------------------------------------
// 序号窗口
// ---------------------------------------------------------------------------

void link_seqwin_reset(link_seqwin_t *w) {
    if (w == 0) return;
    memset(w, 0, sizeof(*w));
}

passport_err_t link_seqwin_accept(link_seqwin_t *w, uint32_t seq) {
    if (w == 0) return ERR_INTERNAL;
    if (!w->valid) {
        w->valid = true;
        w->highest = seq;
        w->bitmap = 1u;
        w->accepted++;
        return OK;
    }

    if (seq > w->highest) {
        const uint32_t shift = seq - w->highest;
        w->bitmap = (shift >= PASSPORT_PROTO_SEQ_WINDOW) ? 1u : ((w->bitmap << shift) | 1u);
        w->highest = seq;
        w->accepted++;
        return OK;
    }

    const uint32_t age = w->highest - seq;
    if (age >= PASSPORT_PROTO_SEQ_WINDOW) {
        w->dropped++;  // 太旧,窗口外
        return ERR_SEQ;
    }
    const uint32_t bit = 1u << age;
    if (w->bitmap & bit) {
        w->dropped++;
        w->duplicates++;
        return ERR_SEQ;
    }
    w->bitmap |= bit;
    w->accepted++;
    return OK;
}

// ---------------------------------------------------------------------------
// 限速
// ---------------------------------------------------------------------------

void link_rate_init(link_rate_t *r, uint32_t fps_cap) {
    if (r == 0) return;
    r->min_interval_ms = 0;
    r->next_ms = 0;
    r->primed = false;
    link_rate_set_cap(r, fps_cap);
}

void link_rate_set_cap(link_rate_t *r, uint32_t fps_cap) {
    if (r == 0) return;
    r->min_interval_ms = (fps_cap == 0) ? 0u : (1000u / fps_cap);
}

bool link_rate_allow(link_rate_t *r, uint64_t now_ms) {
    if (r == 0) return false;
    if (r->min_interval_ms == 0) return false;  // 上限为 0 表示暂停接收
    if (!r->primed) {
        r->primed = true;
        r->next_ms = now_ms + r->min_interval_ms;
        return true;
    }
    if (now_ms < r->next_ms) return false;
    // 落后超过一个间隔时重新对齐,避免长时间暂停后连发补帧把面板打满
    r->next_ms = (now_ms > r->next_ms + r->min_interval_ms) ? now_ms + r->min_interval_ms
                                                           : r->next_ms + r->min_interval_ms;
    return true;
}

void link_picture_reset(link_picture_t *p) {
    if (p == 0) return;
    p->have_prev = false;
    p->admitted = false;
    p->last_y0 = 0;
}

bool link_picture_gate(link_rate_t *r, link_picture_t *p, uint16_t y0, uint64_t now_ms,
                       bool *out_new_picture) {
    if (p == 0) {
        if (out_new_picture) *out_new_picture = false;
        return false;
    }
    // 条带自顶向下递增;y0 不再变大说明又回到了图顶,即新的一张图开始。
    const bool new_picture = !p->have_prev || y0 <= p->last_y0;
    p->have_prev = true;
    p->last_y0 = y0;
    if (new_picture) p->admitted = link_rate_allow(r, now_ms);
    if (out_new_picture) *out_new_picture = new_picture;
    return p->admitted;
}

// ---------------------------------------------------------------------------
// 控制面:构造
// ---------------------------------------------------------------------------

static size_t finish(size_t cap, int written) {
    if (written < 0 || (size_t)written >= cap) return 0;
    return (size_t)written;
}

size_t link_ctrl_state(char *buf, size_t cap, const link_state_t *st) {
    if (buf == 0 || st == 0 || cap == 0) return 0;
    // 注意:`id` 是设备标识串(和 hello 的 device_id 同值),不是消息序号 —— 这一点
    // 以 protocol/fixtures/ctrl/state_ok.json 为准。递增消息号单独放在 `n`,
    // 手机端可以拿它确认心跳没有丢。
    const char *dev = st->device_id ? st->device_id : "";
    const int n = st->last_error
                      ? snprintf(buf, cap,
                                 "{\"t\":\"state\",\"id\":\"%s\",\"n\":%lu,\"fw_ver\":\"%s\","
                                 "\"online\":%s,\"battery_pct\":%d,\"fps\":%lu,\"dropped\":%lu,"
                                 "\"seq_last\":%lu,\"uptime_ms\":%llu,\"rssi_dbm\":%d,"
                                 "\"last_error\":\"%s\"}",
                                 dev, (unsigned long)st->id, st->fw_ver ? st->fw_ver : "",
                                 st->online ? "true" : "false", st->battery_pct,
                                 (unsigned long)st->fps, (unsigned long)st->dropped,
                                 (unsigned long)st->seq_last, (unsigned long long)st->uptime_ms,
                                 st->rssi_dbm, st->last_error)
                      : snprintf(buf, cap,
                                 "{\"t\":\"state\",\"id\":\"%s\",\"n\":%lu,\"fw_ver\":\"%s\","
                                 "\"online\":%s,\"battery_pct\":%d,\"fps\":%lu,\"dropped\":%lu,"
                                 "\"seq_last\":%lu,\"uptime_ms\":%llu,\"rssi_dbm\":%d}",
                                 dev, (unsigned long)st->id, st->fw_ver ? st->fw_ver : "",
                                 st->online ? "true" : "false", st->battery_pct,
                                 (unsigned long)st->fps, (unsigned long)st->dropped,
                                 (unsigned long)st->seq_last, (unsigned long long)st->uptime_ms,
                                 st->rssi_dbm);
    return finish(cap, n);
}

size_t link_ctrl_ack(char *buf, size_t cap, uint32_t seq, passport_err_t code) {
    if (buf == 0 || cap == 0) return 0;
    const int n = snprintf(buf, cap, "{\"t\":\"ack\",\"seq\":%lu,\"code\":%d}", (unsigned long)seq,
                           (int)code);
    return finish(cap, n);
}

size_t link_ctrl_bye(char *buf, size_t cap, const char *reason) {
    if (buf == 0 || cap == 0) return 0;
    if (!link_reason_valid(reason)) return 0;
    const int n = snprintf(buf, cap, "{\"t\":\"bye\",\"reason\":\"%s\"}", reason);
    return finish(cap, n);
}

bool link_reason_valid(const char *reason) {
    if (reason == 0) return false;
    return strcmp(reason, "shutdown") == 0 || strcmp(reason, "reboot") == 0 ||
           strcmp(reason, "fatal") == 0 || strcmp(reason, "user") == 0;
}

// ---------------------------------------------------------------------------
// 控制面:解析(够用就好的子集解析器)
// ---------------------------------------------------------------------------

typedef struct {
    const char *p;
    const char *end;
} scan_t;

static void skip_ws(scan_t *s) {
    while (s->p < s->end &&
           (*s->p == ' ' || *s->p == '\t' || *s->p == '\n' || *s->p == '\r')) {
        s->p++;
    }
}

// 跳过一段值(对象/数组按括号配对跳过)。调用前 s->p 指向值首字符。
static bool skip_value(scan_t *s);

static bool skip_string(scan_t *s) {
    if (s->p >= s->end || *s->p != '"') return false;
    s->p++;
    while (s->p < s->end) {
        if (*s->p == '\\') {
            s->p += 2;
            continue;
        }
        if (*s->p == '"') {
            s->p++;
            return true;
        }
        s->p++;
    }
    return false;
}

static bool skip_container(scan_t *s, char open, char close) {
    if (s->p >= s->end || *s->p != open) return false;
    int depth = 0;
    while (s->p < s->end) {
        const char c = *s->p;
        if (c == '"') {
            if (!skip_string(s)) return false;
            continue;
        }
        if (c == open) depth++;
        if (c == close) {
            depth--;
            s->p++;
            if (depth == 0) return true;
            continue;
        }
        s->p++;
    }
    return false;
}

static bool skip_value(scan_t *s) {
    skip_ws(s);
    if (s->p >= s->end) return false;
    switch (*s->p) {
        case '"':
            return skip_string(s);
        case '{':
            return skip_container(s, '{', '}');
        case '[':
            return skip_container(s, '[', ']');
        default:
            while (s->p < s->end && *s->p != ',' && *s->p != '}' && *s->p != ']' && *s->p != ' ' &&
                   *s->p != '\t' && *s->p != '\n' && *s->p != '\r') {
                s->p++;
            }
            return true;
    }
}

// 在顶层对象里找 key。找到则 *value_start 指向值首字符。只匹配深度 1 的键。
static bool find_key(const char *json, size_t len, const char *key, const char **value_start,
                     const char **value_end) {
    if (json == 0 || key == 0) return false;
    scan_t s = {json, json + len};
    skip_ws(&s);
    if (s.p >= s.end || *s.p != '{') return false;
    s.p++;
    const size_t key_len = strlen(key);

    for (;;) {
        skip_ws(&s);
        if (s.p >= s.end) return false;
        if (*s.p == '}') return false;
        if (*s.p == ',') {
            s.p++;
            continue;
        }
        const char *key_start = s.p;
        if (!skip_string(&s)) return false;
        const char *key_stop = s.p;
        skip_ws(&s);
        if (s.p >= s.end || *s.p != ':') return false;
        s.p++;
        skip_ws(&s);
        const char *v_start = s.p;
        if (!skip_value(&s)) return false;
        const char *v_stop = s.p;

        const size_t raw = (size_t)(key_stop - key_start) - 2;  // 去掉引号
        if (raw == key_len && memcmp(key_start + 1, key, key_len) == 0) {
            if (value_start) *value_start = v_start;
            if (value_end) *value_end = v_stop;
            return true;
        }
    }
}

bool link_json_has(const char *json, size_t len, const char *key) {
    return find_key(json, len, key, 0, 0);
}

bool link_json_get_string(const char *json, size_t len, const char *key, char *out, size_t cap) {
    const char *v_start = 0;
    const char *v_stop = 0;
    if (!find_key(json, len, key, &v_start, &v_stop)) return false;
    if (v_start >= v_stop || *v_start != '"') return false;
    if (cap == 0 || out == 0) return false;

    size_t written = 0;
    const char *p = v_start + 1;
    while (p < v_stop && *p != '"') {
        char c = *p;
        if (c == '\\' && p + 1 < v_stop) {
            p++;
            switch (*p) {
                case 'n': c = '\n'; break;
                case 't': c = '\t'; break;
                case 'r': c = '\r'; break;
                case '"': c = '"'; break;
                case '\\': c = '\\'; break;
                case '/': c = '/'; break;
                default: c = *p; break;
            }
        }
        if (written + 1 >= cap) return false;  // 放不下就整体失败,不返回半截
        out[written++] = c;
        p++;
    }
    out[written] = '\0';
    return true;
}

bool link_json_get_int(const char *json, size_t len, const char *key, long *out) {
    const char *v_start = 0;
    const char *v_stop = 0;
    if (!find_key(json, len, key, &v_start, &v_stop)) return false;
    if (v_start >= v_stop) return false;
    if (*v_start == '"') return false;  // 数字不接受字符串形式,避免签名歧义
    char tmp[24];
    const size_t n = (size_t)(v_stop - v_start);
    if (n == 0 || n >= sizeof(tmp)) return false;
    memcpy(tmp, v_start, n);
    tmp[n] = '\0';
    char *endp = 0;
    const long value = strtol(tmp, &endp, 10);
    if (endp == tmp || (endp && *endp != '\0')) return false;
    if (out) *out = value;
    return true;
}

bool link_token_match(const char *given, const char *expected) {
    if (given == 0 || expected == 0) return false;
    const size_t a = strlen(given);
    const size_t b = strlen(expected);
    if (a == 0 || a != b) return false;
    unsigned char diff = 0;
    for (size_t i = 0; i < a; i++) {
        diff |= (unsigned char)(given[i] ^ expected[i]);
    }
    return diff == 0;
}

passport_err_t link_validate_hello(const char *json, size_t len, const char *expected_token) {
    char proto[32];
    if (!link_json_get_string(json, len, "proto", proto, sizeof(proto))) return ERR_FMT;
    if (strcmp(proto, PASSPORT_PROTO_PROTO_VERSION) != 0) return ERR_VER;

    // Hello 不再要求 token。旧客户端带 token 时仍须与设备配置一致；一旦带了这个
    // 字段，空值/非字符串/错值都不能被当作「没带」而绕过。
    if (link_json_has(json, len, "token")) {
        char token[40];
        if (!link_json_get_string(json, len, "token", token, sizeof(token))) return ERR_FMT;
        if (!link_token_match(token, expected_token)) return ERR_NO_SESSION;
    }

    long v = 0;
    if (!link_json_get_int(json, len, "v", &v) || v != PASSPORT_PROTO_VERSION) return ERR_VER;

    if (!link_json_has(json, len, "device_id") || !link_json_has(json, len, "caps")) return ERR_FMT;
    return OK;
}

// ---------------------------------------------------------------------------
// 错误码名字
// ---------------------------------------------------------------------------

const char *link_err_name(passport_err_t code) {
    switch (code) {
        case OK: return "OK";
        case ERR_MAGIC: return "ERR_MAGIC";
        case ERR_VER: return "ERR_VER";
        case ERR_TYPE: return "ERR_TYPE";
        case ERR_FMT: return "ERR_FMT";
        case ERR_LEN: return "ERR_LEN";
        case ERR_BOUNDS: return "ERR_BOUNDS";
        case ERR_SEQ: return "ERR_SEQ";
        case ERR_BUSY: return "ERR_BUSY";
        case ERR_NO_SESSION: return "ERR_NO_SESSION";
        case ERR_LOW_BATTERY: return "ERR_LOW_BATTERY";
        case ERR_OVERSIZE: return "ERR_OVERSIZE";
        case ERR_INTERNAL: return "ERR_INTERNAL";
        default: return "ERR_UNKNOWN";
    }
}
