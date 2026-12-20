// 滤镜仓：把手机端"提取/导入"的 LUT 存在设备本地，掉电不丢。
//
// 为什么单独开一个分区而不是塞 NVS：NVS 只有 24 KB，一张 17³ LUT 就要 14,739 B
// 原始数据(存成 blob 还要加 NVS 自己的头)。`lutfs` 给 896 KB，按 4 KB 扇区管理；
// 17³ 记录跨 4 个连续扇区，旧的 10³ 记录仍占 1 个扇区、保持只读兼容。
//
// 槽位格式(小端，全部 4 字节对齐)：
//   0  u32 magic 'LUT1'
//   4  u16 版本（2=17³ 流式写入；1=旧 10³ 格式，只读兼容）
//   6  u8  名字长度(<= LUT_NAME_MAX)
//   7  u8  网格边长(2..LUT_GRID_MAX)
//   8  u16 数据长度(data_len = grid³ × 3)
//  10  u16 保留 0
//  12  u32 数据 CRC32
//  16  char 名字(不以 '\0' 结尾，长度看名字长度)
//  ..  0..3 字节填充，使数据起点按 4 字节对齐（版本 2 起）
//  ..  u8  数据 grid³ × RGB 三字节(小端无关，按 R,G,B 顺序)
//
// 一条记录占 ceil((数据起点 + data_len) / 4096) 个连续槽位；槽位编号即"删掉的槽位
// 可以被后续写覆盖"。擦除后 magic 变 0xFFFFFFFF，扫描当作空。
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define LUT_NAME_MAX 40
#define LUT_SLOT_BYTES 4096
#define LUT_GRID_MAX 17
#define LUT_DATA_MAX (LUT_GRID_MAX * LUT_GRID_MAX * LUT_GRID_MAX * 3)
// 17³ 网格 + 头部 + 最长名字装进 4 个 4 KB 槽位；写入前会做静态/运行时校验。
#define LUT_MAX_SLOTS 4

typedef struct {
    char name[LUT_NAME_MAX + 1];
    uint16_t grid;      // 网格边长，17 表示 17³
    uint16_t data_len;  // grid³ × 3
    uint8_t version;    // 记录格式版本；读取旧滤镜时用于定位数据起点
    uint8_t slots;      // 该记录占用的连续槽位数
    uint16_t generation;  // 同名的较新记录优先；用于“新头已写、旧头未擦”时断电恢复
} lut_meta_t;

// 流式写入上下文。上传时逐片写 flash，不在 RAM 里攒 14.7 KB 的整张 LUT。
typedef struct {
    bool active;
    uint8_t slots;
    uint16_t grid;
    uint16_t data_len;
    uint16_t written;
    uint32_t crc;       // 运行中的 CRC32 状态
    uint16_t generation;
    int slot;
    int old_slot;       // 覆盖保存时旧记录的位置；写完新头后再擦，避免中途断电丢旧图
    uint8_t old_slots;
    bool old_pending;
    char name[LUT_NAME_MAX + 1];
} lut_write_t;

// 找分区、扫槽位。没有分区时返回 ESP_ERR_NOT_FOUND，其它功能全部退化成"不支持"。
esp_err_t app_lut_store_init(void);

// 已保存的滤镜张数。
int app_lut_store_count(void);

// 按 17³ 最大记录估算能装多少张(槽位总数 / 4)，用于回答"能存多少"。
int app_lut_store_capacity(void);

// 从第 offset 条记录起列出最多 max 张，返回实际写入 out 的张数。
int app_lut_store_list_range(lut_meta_t *out, int max, int offset);

// 按名字查元信息（不读整张网格）。
bool app_lut_store_find(const char *name, lut_meta_t *out);

// 读取一条记录的一段数据（offset 相对数据起点）。调用者用小缓冲逐片取即可。
esp_err_t app_lut_store_read_range(const char *name, uint32_t offset, uint8_t *out, uint32_t len);

// 校验一条记录的整张 CRC（内部按小块读 flash，不需要大缓冲）。
esp_err_t app_lut_store_verify(const char *name);

// 开始写一张新 LUT：选择/擦除目标连续槽位，之后用 write 逐片提交数据。
// name 必须非空且 <= LUT_NAME_MAX；grid 必须在 2..LUT_GRID_MAX。
esp_err_t app_lut_store_begin(lut_write_t *w, const char *name, uint16_t grid);
// 顺序追加数据；每次长度由调用者保证 <= 单片大小，数据可以跨槽位。
esp_err_t app_lut_store_write(lut_write_t *w, const uint8_t *data, size_t len);
// 数据写满后写头部并提交记录。失败时记录头尚未写入，槽位仍视为空。
esp_err_t app_lut_store_finish(lut_write_t *w);
// 放弃未完成的写入。已擦除的槽位没有有效头，下次扫描会当空槽处理。
void app_lut_store_abort(lut_write_t *w);

// 删除；不存在返回 ESP_ERR_NOT_FOUND。
esp_err_t app_lut_store_remove(const char *name);

// Rename a stored LUT without changing its RGB data or stored CRC. The replacement
// is written to a free span and committed before the old record is erased.
// Invalid/empty/overlong UTF-8 names and same/absent source are rejected;
// ESP_ERR_INVALID_STATE means the destination name already exists.
esp_err_t app_lut_store_rename(const char *from, const char *to);

#ifdef __cplusplus
}
#endif
