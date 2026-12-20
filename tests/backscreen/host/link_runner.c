// tests/backscreen/host/link_runner.c
// 在 PC 上直接跑 link_proto.c 的命令行夹具。它不链接任何 ESP-IDF 代码,
// 这样协议判定逻辑可以在没有硬件的机器上被验证。
//
// 用法:
//   link_runner decode <file>                    解码一个 fixture,打印 OK|... 或 ERR|<code>
//   link_runner encode <y0> <rows> <fmt> [<out>] 编码一帧;给了 out 就写文件
//   link_runner seq <seq> [<seq> ...]            逐个序号喂进 32 位窗口
//   link_runner hello <file> <token>             校验 hello JSON,打印结果码
//   link_runner roundtrip <y0> <rows>            编码→解码,校验字段是否原样返回
//   link_runner errors                           打印 13 个错误码的名字
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "link_proto.h"

static uint8_t *read_file(const char *path, size_t *out_len) {
    FILE *f = fopen(path, "rb");
    if (f == NULL) return NULL;
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return NULL;
    }
    long n = ftell(f);
    if (n < 0) {
        fclose(f);
        return NULL;
    }
    if (fseek(f, 0, SEEK_SET) != 0) {
        fclose(f);
        return NULL;
    }
    uint8_t *buf = (uint8_t *)malloc((size_t)n + 1);
    if (buf == NULL) {
        fclose(f);
        return NULL;
    }
    size_t got = fread(buf, 1, (size_t)n, f);
    fclose(f);
    buf[got] = 0;
    *out_len = got;
    return buf;
}

static int cmd_decode(const char *path) {
    size_t len = 0;
    uint8_t *buf = read_file(path, &len);
    if (buf == NULL) {
        printf("IOERR\n");
        return 2;
    }
    link_frame_t fr;
    memset(&fr, 0, sizeof(fr));
    passport_err_t rc = link_decode_frame(buf, len, &fr);
    if (rc != OK) {
        printf("ERR|%s\n", link_err_name(rc));
        free(buf);
        return 0;
    }
    printf("OK|ver=%u w=%u h=%u y0=%u rows=%u fmt=%u type=%u flags=%u seq=%u ts_ms=%u payload_len=%u total=%u\n",
           (unsigned)fr.hdr.ver, (unsigned)fr.hdr.w, (unsigned)fr.hdr.h, (unsigned)fr.hdr.y0, (unsigned)fr.hdr.rows,
           (unsigned)fr.hdr.fmt, (unsigned)fr.hdr.type, (unsigned)fr.hdr.flags, (unsigned)fr.hdr.seq,
           (unsigned)fr.hdr.ts_ms, (unsigned)fr.hdr.payload_len, (unsigned)len);
    free(buf);
    return 0;
}

static int cmd_encode(int argc, char **argv) {
    if (argc < 5) return 2;
    link_frame_hdr_t hdr;
    memset(&hdr, 0, sizeof(hdr));
    hdr.ver = (uint8_t)PASSPORT_PROTO_VERSION;
    hdr.type = (uint8_t)PASSPORT_TYPE_FRAME;
    hdr.flags = 0;
    hdr.fmt = (uint8_t)atoi(argv[4]);
    hdr.w = (uint16_t)PASSPORT_PROTO_PANEL_W;
    hdr.h = (uint16_t)PASSPORT_PROTO_PANEL_H;
    hdr.y0 = (uint16_t)atoi(argv[2]);
    hdr.rows = (uint16_t)atoi(argv[3]);
    hdr.seq = 7;
    hdr.ts_ms = 1234;

    uint16_t plen = (uint16_t)(hdr.w * hdr.rows * 2);
    if (hdr.fmt == (uint8_t)PASSPORT_FMT_RLE565) plen = 32;
    hdr.payload_len = plen;

    uint8_t *payload = (uint8_t *)calloc(1, plen ? plen : 1);
    uint8_t *out = (uint8_t *)calloc(1, (size_t)plen + 64);
    if (payload == NULL || out == NULL) return 3;
    // 双轴渐变:抓字节序(低字节在前)。rle565 的负载只有 plen 字节,所以这里
    // 只按 fmt 填,不能一律按 w*rows*2 填(否则会把堆写穿)。
    if (hdr.fmt == (uint8_t)PASSPORT_FMT_RGB565) {
        for (uint16_t r = 0; r < hdr.rows; r++) {
            for (uint16_t c = 0; c < hdr.w; c++) {
                uint16_t v = (uint16_t)(((c * 31u) & 0x1F) | (((r * 63u) & 0x3F) << 5) |
                                        ((((c + r) * 15u) & 0x1F) << 11));
                size_t off = ((size_t)r * hdr.w + c) * 2;
                payload[off] = (uint8_t)(v & 0xFF);
                payload[off + 1] = (uint8_t)(v >> 8);
            }
        }
    } else {
        // 造一段"看起来像 RLE"的字节:每 7 个字节一个带 0x80 标记的长度字节。
        for (uint16_t i = 0; i < plen; i++) {
            payload[i] = (uint8_t)((i % 7 == 0) ? ((i & 0x3F) | 0x80) : (i & 0x3F));
        }
    }
    size_t n = link_encode_frame(&hdr, payload, out, (size_t)plen + 64);
    if (n == 0) {
        printf("ENCFAIL\n");
        return 0;
    }
    printf("LEN=%u\n", (unsigned)n);
    // 可选的输出文件:让 PC 侧测试用 Python 参考实现再解一遍这些字节。
    if (argc >= 6) {
        FILE *f = fopen(argv[5], "wb");
        if (f == NULL) {
            printf("IOERR\n");
            return 2;
        }
        fwrite(out, 1, n, f);
        fclose(f);
        printf("WROTE=%s\n", argv[5]);
    }
    free(payload);
    free(out);
    return 0;
}

static int cmd_seq(int argc, char **argv) {
    link_seqwin_t w;
    link_seqwin_reset(&w);
    for (int i = 2; i < argc; i++) {
        uint32_t s = (uint32_t)strtoul(argv[i], NULL, 10);
        passport_err_t rc = link_seqwin_accept(&w, s);
        printf("seq %u -> %s (highest=%u accepted=%u dropped=%u dup=%u)\n", (unsigned)s,
               link_err_name(rc), (unsigned)w.highest, (unsigned)w.accepted, (unsigned)w.dropped,
               (unsigned)w.duplicates);
    }
    return 0;
}

static int cmd_hello(int argc, char **argv) {
    if (argc < 4) return 2;
    size_t len = 0;
    uint8_t *buf = read_file(argv[2], &len);
    if (buf == NULL) {
        printf("IOERR\n");
        return 2;
    }
    passport_err_t rc = link_validate_hello((const char *)buf, len, argv[3]);
    printf("%s\n", link_err_name(rc));
    free(buf);
    return 0;
}

static int cmd_roundtrip(int argc, char **argv) {
    if (argc < 4) return 2;
    link_frame_hdr_t hdr;
    memset(&hdr, 0, sizeof(hdr));
    hdr.ver = (uint8_t)PASSPORT_PROTO_VERSION;
    hdr.type = (uint8_t)PASSPORT_TYPE_FRAME;
    hdr.fmt = (uint8_t)PASSPORT_FMT_RGB565;
    hdr.w = (uint16_t)PASSPORT_PROTO_PANEL_W;
    hdr.h = (uint16_t)PASSPORT_PROTO_PANEL_H;
    hdr.y0 = (uint16_t)atoi(argv[2]);
    hdr.rows = (uint16_t)atoi(argv[3]);
    hdr.seq = 0x01020304u;
    hdr.ts_ms = 0x0A0B0C0Du;
    uint16_t plen = (uint16_t)(hdr.w * hdr.rows * 2);
    hdr.payload_len = plen;

    uint8_t *payload = (uint8_t *)calloc(1, plen ? plen : 1);
    uint8_t *out = (uint8_t *)calloc(1, (size_t)plen + 64);
    if (payload == NULL || out == NULL) return 3;
    for (uint16_t i = 0; i < plen; i++) payload[i] = (uint8_t)(i * 7u);

    size_t n = link_encode_frame(&hdr, payload, out, (size_t)plen + 64);
    if (n == 0) {
        printf("ENCFAIL\n");
        return 0;
    }
    link_frame_t fr;
    memset(&fr, 0, sizeof(fr));
    passport_err_t rc = link_decode_frame(out, n, &fr);
    if (rc != OK) {
        printf("DECODE|%s\n", link_err_name(rc));
        return 0;
    }
    int same = (fr.hdr.y0 == hdr.y0) && (fr.hdr.rows == hdr.rows) && (fr.hdr.seq == hdr.seq) &&
               (fr.hdr.ts_ms == hdr.ts_ms) && (fr.hdr.payload_len == hdr.payload_len) &&
               (fr.hdr.fmt == hdr.fmt) && (fr.hdr.w == hdr.w) && (fr.hdr.h == hdr.h) &&
               (memcmp(fr.payload, payload, plen) == 0);
    printf("ROUNDTRIP|%s y0=%u rows=%u seq=%u ts=%u plen=%u\n", same ? "SAME" : "DIFF",
           (unsigned)fr.hdr.y0, (unsigned)fr.hdr.rows, (unsigned)fr.hdr.seq, (unsigned)fr.hdr.ts_ms,
           (unsigned)fr.hdr.payload_len);
    free(payload);
    free(out);
    return 0;
}

static int cmd_errors(void) {
    for (int i = 0; i <= (int)ERR_INTERNAL; i++) printf("%d %s\n", i, link_err_name((passport_err_t)i));
    return 0;
}

// 条带闸门夹具:模拟手机一条带一条带地推,看每一带是被收下还是被丢掉。
// 每个参数是 "<y0>:<距上一条带的毫秒数>"。输出每带两个字符:
//   第 1 个 A=收下 R=丢弃,第 2 个 N=这一带开启了新的一张图,-=同一张图的后续带。
// 这样就能在主机上验证"限速按张算":一张图被限速时,它的每一条带都必须是 R。
static int cmd_bands(int argc, char **argv) {
    if (argc < 3) return 2;
    const uint32_t cap = (uint32_t)strtoul(argv[2], 0, 10);

    link_rate_t rate;
    link_picture_t pic;
    memset(&rate, 0, sizeof(rate));
    memset(&pic, 0, sizeof(pic));
    link_rate_init(&rate, cap);
    link_picture_reset(&pic);

    uint64_t now = 0;
    for (int i = 3; i < argc; i++) {
        const char *colon = strchr(argv[i], ':');
        if (colon == 0) return 2;
        const unsigned long y0 = strtoul(argv[i], 0, 10);
        const unsigned long dt = strtoul(colon + 1, 0, 10);
        now += (uint64_t)dt;
        bool new_picture = false;
        const bool admitted = link_picture_gate(&rate, &pic, (uint16_t)y0, now, &new_picture);
        printf("%s%c%c", (i > 3) ? " " : "", admitted ? 'A' : 'R', new_picture ? 'N' : '-');
    }
    printf("\n");
    return 0;
}

int main(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr,
                "usage: link_runner <decode|encode|seq|hello|roundtrip|errors|bands> ...\n");
        return 2;
    }
    const char *cmd = argv[1];
    if (strcmp(cmd, "decode") == 0 && argc >= 3) return cmd_decode(argv[2]);
    if (strcmp(cmd, "encode") == 0) return cmd_encode(argc, argv);
    if (strcmp(cmd, "seq") == 0) return cmd_seq(argc, argv);
    if (strcmp(cmd, "hello") == 0) return cmd_hello(argc, argv);
    if (strcmp(cmd, "roundtrip") == 0) return cmd_roundtrip(argc, argv);
    if (strcmp(cmd, "errors") == 0) return cmd_errors();
    if (strcmp(cmd, "bands") == 0) return cmd_bands(argc, argv);
    fprintf(stderr, "bad command\n");
    return 2;
}
