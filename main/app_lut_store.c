#include "app_lut_store.h"

#include <string.h>

#include "esp_partition.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "plog.h"

#define TAG "lutstore"

#define LUT_MAGIC 0x4C555431u  // 'LUT1'
#define LUT_VER_CURRENT 2u
#define LUT_VER_LEGACY 1u
#define LUT_HDR_BYTES 16u
#define LUT_READ_CHUNK 256u

_Static_assert(LUT_HDR_BYTES + LUT_NAME_MAX + 3u + LUT_DATA_MAX <=
                   LUT_SLOT_BYTES * LUT_MAX_SLOTS,
               "17³ LUT must fit in the reserved contiguous slots");

static const esp_partition_t *s_part;
static bool s_inited;
static int s_slots;
static int s_capacity;
static int s_count;
static uint16_t s_generation;  // 单调递增；崩溃后同名记录按 generation 取最新
static SemaphoreHandle_t s_lock;  // 主任务读目录 / httpd 写 LUT 之间的互斥

static void store_unlock(void) {
    if (s_lock != NULL) (void)xSemaphoreGive(s_lock);
}

static bool store_lock(void) {
    return (s_lock == NULL) || (xSemaphoreTake(s_lock, portMAX_DELAY) == pdTRUE);
}

static uint32_t crc32_feed(uint32_t crc, const uint8_t *p, uint32_t len) {
    for (uint32_t i = 0; i < len; i++) {
        crc ^= p[i];
        for (int b = 0; b < 8; b++) {
            crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
        }
    }
    return crc;
}

static int slot_offset(int slot) { return slot * LUT_SLOT_BYTES; }

// 版本 1 的数据紧接名字；版本 2 把起点按 4 字节对齐，才能逐片写 flash。
static size_t data_offset_for(uint8_t version, size_t name_len) {
    size_t off = LUT_HDR_BYTES + name_len;
    if (version >= LUT_VER_CURRENT) off = (off + 3u) & ~(size_t)3u;
    return off;
}

static bool name_eq(const char *a, const char *b) {
    if (a == NULL || b == NULL) return false;
    while (*a != '\0' && *b != '\0') {
        char ca = (*a >= 'A' && *a <= 'Z') ? (char)(*a - 'A' + 'a') : *a;
        char cb = (*b >= 'A' && *b <= 'Z') ? (char)(*b - 'A' + 'a') : *b;
        if (ca != cb) return false;
        a++;
        b++;
    }
    return *a == '\0' && *b == '\0';
}

// 读槽头。返回 true 表示这个槽位是一个有效记录；meta->slots 指出它跨了几个槽。
// 1 = valid record, 0 = erased/invalid, -1 = I/O error (never treat as free).
static int read_slot(int slot, lut_meta_t *meta, uint32_t *crc_out) {
    if (s_part == NULL || slot < 0 || slot >= s_slots) return 0;

    uint8_t hdr[LUT_HDR_BYTES + LUT_NAME_MAX + 1];
    memset(hdr, 0, sizeof(hdr));
    if (esp_partition_read(s_part, slot_offset(slot), hdr, sizeof(hdr)) != ESP_OK) return -1;

    uint32_t magic = 0;
    uint16_t ver = 0;
    uint16_t data_len = 0;
    uint32_t crc = 0;
    uint16_t generation = 0;
    memcpy(&magic, hdr + 0, sizeof(magic));
    memcpy(&ver, hdr + 4, sizeof(ver));
    memcpy(&data_len, hdr + 8, sizeof(data_len));
    memcpy(&generation, hdr + 10, sizeof(generation));
    memcpy(&crc, hdr + 12, sizeof(crc));
    const uint8_t name_len = hdr[6];
    const uint8_t grid = hdr[7];

    if (magic != LUT_MAGIC) return 0;
    if (ver != LUT_VER_CURRENT && ver != LUT_VER_LEGACY) return 0;
    if (name_len == 0u || name_len > LUT_NAME_MAX) return 0;
    if (grid < 2u || grid > LUT_GRID_MAX) return 0;
    // 旧 10³ 记录只存在于版本 1；版本 2 是本次 17³ 方案的新格式。
    if (ver == LUT_VER_LEGACY && grid > 10u) return 0;

    const uint32_t want = (uint32_t)grid * grid * grid * 3u;
    if (want > LUT_DATA_MAX || want != data_len) return 0;

    const size_t data_off = data_offset_for((uint8_t)ver, name_len);
    const uint32_t span = (uint32_t)((data_off + data_len + LUT_SLOT_BYTES - 1u) / LUT_SLOT_BYTES);
    if (span == 0u || span > LUT_MAX_SLOTS || slot + (int)span > s_slots) return 0;

    if (meta != NULL) {
        memcpy(meta->name, hdr + LUT_HDR_BYTES, name_len);
        meta->name[name_len] = '\0';
        meta->grid = grid;
        meta->data_len = data_len;
        meta->version = (uint8_t)ver;
        meta->slots = (uint8_t)span;
        meta->generation = (ver == LUT_VER_LEGACY) ? 0u : generation;
    }
    if (crc_out != NULL) *crc_out = crc;
    return 1;
}

static bool find_record(const char *name, int *slot_out, lut_meta_t *meta, uint32_t *crc_out) {
    if (name == NULL || s_part == NULL) return false;
    bool found = false;
    int best_slot = -1;
    lut_meta_t best;
    uint32_t best_crc = 0;
    for (int i = 0; i < s_slots;) {
        lut_meta_t m;
        uint32_t crc = 0;
        if (read_slot(i, &m, &crc) != 1) {
            i++;
            continue;
        }
        if (name_eq(m.name, name)) {
            // 同名旧记录可能因“新头已写、旧头未擦”断电而残留：generation 大者胜出。
            if (!found || m.generation >= best.generation) {
                found = true;
                best_slot = i;
                best = m;
                best_crc = crc;
            }
        }
        i += m.slots;
    }
    if (!found) return false;
    if (slot_out != NULL) *slot_out = best_slot;
    if (meta != NULL) *meta = best;
    if (crc_out != NULL) *crc_out = best_crc;
    return true;
}

static esp_err_t erase_slots(int slot, int slots) {
    if (slot < 0 || slots <= 0 || slot + slots > s_slots) return ESP_ERR_INVALID_ARG;
    return esp_partition_erase_range(s_part, slot_offset(slot), (size_t)slots * LUT_SLOT_BYTES);
}

// 找一段连续的"没有有效记录头"的槽位。先扫出每条记录占用的完整范围（含跨槽的
// 17³ 记录），再找空段，避免把记录的中间扇区误认成空槽。
static int find_free_span(int need) {
    if (need <= 0 || need > s_slots) return -1;
    if (s_slots > 256) return -1;  // 896 KB / 4 KB = 224；更大的自定义布局不猜容量
    uint8_t occupied[256];
    memset(occupied, 0, (size_t)s_slots);
    for (int i = 0; i < s_slots;) {
        lut_meta_t m;
        const int sr = read_slot(i, &m, NULL);
        if (sr < 0) return -2;
        if (sr == 1) {
            for (int k = 0; k < m.slots && i + k < s_slots; k++) occupied[i + k] = 1;
            i += m.slots;
        } else {
            i++;
        }
    }
    for (int i = 0; i + need <= s_slots;) {
        int run = 0;
        while (run < need && !occupied[i + run]) run++;
        if (run == need) return i;
        i += run + (run < need ? 1 : 0);
    }
    return -1;
}

static int count_records(void) {
    int count = 0;
    for (int i = 0; i < s_slots;) {
        lut_meta_t m;
        const int sr = read_slot(i, &m, NULL);
        if (sr < 0) return -1;
        if (sr == 1) {
            count++;
            i += m.slots;
        } else {
            i++;
        }
    }
    return count;
}

esp_err_t app_lut_store_init(void) {
    if (s_inited) return (s_part != NULL) ? ESP_OK : ESP_ERR_NOT_FOUND;

    if (s_lock == NULL) {
        s_lock = xSemaphoreCreateMutex();
        if (s_lock == NULL) {
            PLOGE(TAG, "滤镜仓互斥锁创建失败");
            return ESP_ERR_NO_MEM;
        }
    }
    s_inited = true;
    s_part = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_FAT, "lutfs");
    if (s_part == NULL) {
        PLOGW(TAG, "没有 lutfs 分区，滤镜只能存在手机侧");
        return ESP_ERR_NOT_FOUND;
    }

    s_slots = (int)(s_part->size / LUT_SLOT_BYTES);
    s_capacity = s_slots / LUT_MAX_SLOTS;
    s_count = 0;
    s_generation = 0;
    for (int i = 0; i < s_slots;) {
        lut_meta_t m;
        if (read_slot(i, &m, NULL) == 1) {
            s_count++;
            if (m.generation > s_generation) s_generation = m.generation;
            i += m.slots;
        } else {
            i++;
        }
    }
    PLOGI(TAG, "滤镜仓就绪：%d 槽位，最多 %d 张 17³，已存 %d 张",
          s_slots, s_capacity, s_count);
    return ESP_OK;
}

int app_lut_store_count(void) { return s_count; }

int app_lut_store_capacity(void) { return s_capacity; }

int app_lut_store_list_range(lut_meta_t *out, int max, int offset) {
    if (out == NULL || max <= 0 || offset < 0) return 0;
    if (!s_inited) (void)app_lut_store_init();
    if (s_part == NULL || !store_lock()) return 0;
    int n = 0;
    int seen = 0;
    for (int i = 0; i < s_slots && n < max;) {
        lut_meta_t m;
        if (read_slot(i, &m, NULL) != 1) {
            i++;
            continue;
        }
        if (seen >= offset) out[n++] = m;
        seen++;
        i += m.slots;
    }
    store_unlock();
    return n;
}

bool app_lut_store_find(const char *name, lut_meta_t *out) {
    if (name == NULL) return false;
    if (!s_inited) (void)app_lut_store_init();
    if (s_part == NULL || !store_lock()) return false;
    const bool found = find_record(name, NULL, out, NULL);
    store_unlock();
    return found;
}

esp_err_t app_lut_store_read_range(const char *name, uint32_t offset, uint8_t *out, uint32_t len) {
    if (name == NULL || out == NULL || len == 0u) return ESP_ERR_INVALID_ARG;
    if (!s_inited) (void)app_lut_store_init();
    if (s_part == NULL) return ESP_ERR_NOT_FOUND;
    if (!store_lock()) return ESP_ERR_TIMEOUT;

    esp_err_t result = ESP_OK;
    int slot = -1;
    lut_meta_t m;
    if (!find_record(name, &slot, &m, NULL)) {
        result = ESP_ERR_NOT_FOUND;
        goto done;
    }
    if (offset > m.data_len || len > (uint32_t)m.data_len - offset) {
        result = ESP_ERR_INVALID_SIZE;
        goto done;
    }

    const size_t data_off = data_offset_for(m.version, strlen(m.name));
    result = esp_partition_read(s_part, slot_offset(slot) + (int)data_off + (int)offset, out, len);
done:
    store_unlock();
    return result;
}

esp_err_t app_lut_store_verify(const char *name) {
    if (name == NULL) return ESP_ERR_INVALID_ARG;
    if (!s_inited) (void)app_lut_store_init();
    if (s_part == NULL) return ESP_ERR_NOT_FOUND;
    if (!store_lock()) return ESP_ERR_TIMEOUT;

    esp_err_t result = ESP_OK;
    int slot = -1;
    lut_meta_t m;
    uint32_t crc = 0;
    if (!find_record(name, &slot, &m, &crc)) {
        result = ESP_ERR_NOT_FOUND;
        goto done;
    }

    const size_t data_off = data_offset_for(m.version, strlen(m.name));
    uint8_t buf[LUT_READ_CHUNK];
    uint32_t state = 0xFFFFFFFFu;
    for (uint32_t off = 0; off < m.data_len;) {
        uint32_t n = (uint32_t)m.data_len - off;
        if (n > sizeof(buf)) n = sizeof(buf);
        const esp_err_t err = esp_partition_read(
            s_part, slot_offset(slot) + (int)data_off + (int)off, buf, n);
        if (err != ESP_OK) {
            result = err;
            goto done;
        }
        state = crc32_feed(state, buf, n);
        off += n;
    }
    if ((~state) != crc) {
        PLOGW(TAG, "记录 \"%s\" 的 CRC 不符", m.name);
        result = ESP_ERR_INVALID_CRC;
    }
done:
    store_unlock();
    return result;
}

static esp_err_t begin_locked(lut_write_t *w, const char *name, uint16_t grid) {
    if (w == NULL || name == NULL) return ESP_ERR_INVALID_ARG;
    memset(w, 0, sizeof(*w));
    if (s_part == NULL) return ESP_ERR_NOT_FOUND;

    const size_t name_len = strlen(name);
    if (name_len == 0u || name_len > LUT_NAME_MAX) return ESP_ERR_INVALID_ARG;
    if (grid < 2u || grid > LUT_GRID_MAX) return ESP_ERR_INVALID_ARG;
    const uint32_t data_len = (uint32_t)grid * grid * grid * 3u;
    if (data_len > LUT_DATA_MAX) return ESP_ERR_INVALID_SIZE;

    const size_t data_off = data_offset_for(LUT_VER_CURRENT, name_len);
    const uint32_t span = (uint32_t)((data_off + data_len + LUT_SLOT_BYTES - 1u) / LUT_SLOT_BYTES);
    if (span == 0u || span > LUT_MAX_SLOTS || (int)span > s_slots) return ESP_ERR_INVALID_SIZE;

    int existing_slot = -1;
    lut_meta_t existing;
    memset(&existing, 0, sizeof(existing));
    const bool has_existing = find_record(name, &existing_slot, &existing, NULL);

    int target = -1;
    int old_slot = -1;
    int old_slots = 0;
    bool old_pending = false;
    if (has_existing) {
        // 只有找到另一段独立空槽才允许替换：旧记录一直保留到新头部提交成功。
        // 仓满/碎片化时宁可报 NO_MEM，也不能先擦旧图再等一个可能失败的 26 片上传。
        target = find_free_span((int)span);
        if (target >= 0) {
            old_slot = existing_slot;
            old_slots = existing.slots;
            old_pending = true;
        } else {
            PLOGW(TAG, "滤镜仓没有独立的 %u 槽空段，保留旧 \"%s\"", (unsigned)span, name);
            return (target == -2) ? ESP_FAIL : ESP_ERR_NO_MEM;
        }
    } else {
        target = find_free_span((int)span);
        if (target < 0) {
            PLOGW(TAG, "滤镜仓已满（%d 张，每张最多 %d 槽）", s_count, LUT_MAX_SLOTS);
            return (target == -2) ? ESP_FAIL : ESP_ERR_NO_MEM;
        }
    }

    // 目标空段从干净的 0xFF 扇区开始写。
    const esp_err_t err = erase_slots(target, (int)span);
    if (err != ESP_OK) return err;

    w->active = true;
    w->slots = (uint8_t)span;
    w->grid = grid;
    w->data_len = (uint16_t)data_len;
    w->written = 0;
    w->crc = 0xFFFFFFFFu;
    w->slot = target;
    w->old_slot = old_slot;
    w->old_slots = (uint8_t)old_slots;
    w->old_pending = old_pending;
    if (s_generation == 0xFFFFu) s_generation = 0;  // 16 位代号，65535 次保存后才回绕
    w->generation = ++s_generation;
    memcpy(w->name, name, name_len + 1u);
    return ESP_OK;
}

esp_err_t app_lut_store_begin(lut_write_t *w, const char *name, uint16_t grid) {
    if (w == NULL || name == NULL) return ESP_ERR_INVALID_ARG;
    if (!s_inited) (void)app_lut_store_init();
    if (s_part == NULL) return ESP_ERR_NOT_FOUND;
    if (!store_lock()) return ESP_ERR_TIMEOUT;
    const esp_err_t err = begin_locked(w, name, grid);
    store_unlock();
    return err;
}

static esp_err_t write_locked(lut_write_t *w, const uint8_t *data, size_t len) {
    if (w == NULL || !w->active || data == NULL || len == 0u) return ESP_ERR_INVALID_ARG;
    if (len > (size_t)w->data_len - w->written) return ESP_ERR_INVALID_SIZE;

    const size_t data_off = data_offset_for(LUT_VER_CURRENT, strlen(w->name));
    const size_t addr = (size_t)slot_offset(w->slot) + data_off + w->written;
    if ((addr & 3u) != 0u) return ESP_ERR_INVALID_ARG;  // 调用者必须按 4 字节边界顺序写入
    const size_t aligned = len & ~(size_t)3u;
    esp_err_t err = ESP_OK;
    if (aligned > 0u) {
        err = esp_partition_write(s_part, addr, data, aligned);
        if (err != ESP_OK) return err;
    }
    const size_t tail = len - aligned;
    if (tail > 0u) {
        uint8_t last[4] = {0, 0, 0, 0};
        memcpy(last, data + aligned, tail);
        err = esp_partition_write(s_part, addr + aligned, last, sizeof(last));
        if (err != ESP_OK) return err;
    }
    w->crc = crc32_feed(w->crc, data, (uint32_t)len);
    w->written = (uint16_t)(w->written + len);
    return ESP_OK;
}

esp_err_t app_lut_store_write(lut_write_t *w, const uint8_t *data, size_t len) {
    if (w == NULL || data == NULL || len == 0u) return ESP_ERR_INVALID_ARG;
    if (!store_lock()) return ESP_ERR_TIMEOUT;
    const esp_err_t err = write_locked(w, data, len);
    store_unlock();
    return err;
}

static esp_err_t finish_locked(lut_write_t *w) {
    if (w == NULL || !w->active) return ESP_ERR_INVALID_ARG;
    if (w->written != w->data_len) return ESP_ERR_INVALID_SIZE;
    if (s_part == NULL) return ESP_ERR_NOT_FOUND;

    const size_t name_len = strlen(w->name);
    uint8_t hdr[LUT_HDR_BYTES + LUT_NAME_MAX + 1];
    memset(hdr, 0, sizeof(hdr));
    const uint32_t magic = LUT_MAGIC;
    const uint16_t ver = LUT_VER_CURRENT;
    const uint32_t crc = ~w->crc;
    memcpy(hdr + 0, &magic, sizeof(magic));
    memcpy(hdr + 4, &ver, sizeof(ver));
    hdr[6] = (uint8_t)name_len;
    hdr[7] = (uint8_t)w->grid;
    memcpy(hdr + 8, &w->data_len, sizeof(w->data_len));
    memcpy(hdr + 10, &w->generation, sizeof(w->generation));
    memcpy(hdr + 12, &crc, sizeof(crc));
    memcpy(hdr + LUT_HDR_BYTES, w->name, name_len);
    const size_t hdr_len = data_offset_for(LUT_VER_CURRENT, name_len);

    const esp_err_t err = esp_partition_write(s_part, slot_offset(w->slot), hdr, hdr_len);
    if (err != ESP_OK) {
        PLOGE(TAG, "写滤镜头失败: %s", esp_err_to_name(err));
        return err;
    }
    if (w->old_pending) {
        // 新头已生效，再擦旧记录。极端情况下擦除失败则两条并存，张数按实际增加。
        const esp_err_t oerr = erase_slots(w->old_slot, w->old_slots);
        if (oerr != ESP_OK) {
            s_count++;
            PLOGW(TAG, "旧记录 \"%s\" 擦除失败(%s)，新记录已提交", w->name, esp_err_to_name(oerr));
        }
    } else {
        s_count++;
    }
    PLOGI(TAG, "已保存滤镜 \"%s\"(%u³, %u B)→ 槽位 %d×%u，现共 %d 张",
          w->name, (unsigned)w->grid, (unsigned)w->data_len, w->slot, (unsigned)w->slots,
          s_count);
    w->active = false;
    return ESP_OK;
}

esp_err_t app_lut_store_finish(lut_write_t *w) {
    if (w == NULL) return ESP_ERR_INVALID_ARG;
    if (!store_lock()) return ESP_ERR_TIMEOUT;
    const esp_err_t err = finish_locked(w);
    store_unlock();
    return err;
}

void app_lut_store_abort(lut_write_t *w) {
    if (w == NULL) return;
    if (!store_lock()) return;
    w->active = false;
    store_unlock();
}

static esp_err_t remove_locked(const char *name) {
    if (name == NULL) return ESP_ERR_INVALID_ARG;
    if (s_part == NULL) return ESP_ERR_NOT_FOUND;

    int slot = -1;
    lut_meta_t m;
    if (!find_record(name, &slot, &m, NULL)) return ESP_ERR_NOT_FOUND;
    const esp_err_t err = erase_slots(slot, m.slots);
    if (err != ESP_OK) return err;
    s_count--;
        PLOGI(TAG, "deleted LUT \"%s\" (slot %d x %u), count %d", m.name, slot, (unsigned)m.slots, s_count);
    return ESP_OK;
}

esp_err_t app_lut_store_remove(const char *name) {
    if (name == NULL) return ESP_ERR_INVALID_ARG;
    if (!s_inited) (void)app_lut_store_init();
    if (s_part == NULL) return ESP_ERR_NOT_FOUND;
    if (!store_lock()) return ESP_ERR_TIMEOUT;
    const esp_err_t err = remove_locked(name);
    store_unlock();
    return err;
}

// Strict, allocation-free UTF-8 check.  The list protocol uses '|' as its
// separator and line-oriented UI cannot draw control characters, so those are
// excluded too.  Keeping this in the store makes HW- and Web-side names agree.
static bool name_valid(const char *name, size_t *len_out) {
    if (name == NULL) return false;
    const unsigned char *p = (const unsigned char *)name;
    size_t n = 0;
    while (p[n] != 0u) {
        const unsigned char c = p[n];
        if (c < 0x20u || c == 0x7Fu || c == '|' || c == '"' || c == '\\') return false;
        size_t extra = 0;
        if (c < 0x80u) {
            extra = 0;
        } else if (c >= 0xC2u && c <= 0xDFu) {
            extra = 1;
        } else if (c >= 0xE0u && c <= 0xEFu) {
            extra = 2;
        } else if (c >= 0xF0u && c <= 0xF4u) {
            extra = 3;
        } else {
            return false;
        }
        if (n + extra > LUT_NAME_MAX) return false;
        for (size_t k = 1; k <= extra; k++) {
            if ((p[n + k] & 0xC0u) != 0x80u) return false;
        }
        if (extra == 1 && (c == 0xC0u || c == 0xC1u)) return false;
        if (extra == 2) {
            if (c == 0xE0u && p[n + 1] < 0xA0u) return false;
            if (c == 0xEDu && p[n + 1] >= 0xA0u) return false;
        }
        if (extra == 3) {
            if (c == 0xF0u && p[n + 1] < 0x90u) return false;
            if (c == 0xF4u && p[n + 1] >= 0x90u) return false;
        }
        n += extra + 1u;
        if (n > LUT_NAME_MAX) return false;
    }
    if (n == 0u || n > LUT_NAME_MAX) return false;
    if (len_out != NULL) *len_out = n;
    return true;
}

static esp_err_t copy_record_data(int from_slot, const lut_meta_t *from, uint8_t version,
                                  size_t src_off, int to_slot, size_t dst_off, uint32_t expected_crc) {
    uint8_t buf[LUT_READ_CHUNK];
    uint32_t state = 0xFFFFFFFFu;
    uint32_t copied = 0;
    while (copied < from->data_len) {
        uint32_t n = from->data_len - copied;
        if (n > sizeof(buf)) n = (uint32_t)sizeof(buf);
        esp_err_t err = esp_partition_read(s_part, (size_t)slot_offset(from_slot) + src_off + copied,
                                           buf, n);
        if (err != ESP_OK) return err;
        state = crc32_feed(state, buf, n);
        const size_t dst = (size_t)slot_offset(to_slot) + dst_off + copied;
        const size_t aligned = n & ~(size_t)3u;
        if (aligned > 0u) {
            err = esp_partition_write(s_part, dst, buf, aligned);
            if (err != ESP_OK) return err;
        }
        const size_t tail = n - aligned;
        if (tail > 0u) {
            uint8_t last[4] = {0, 0, 0, 0};
            memcpy(last, buf + aligned, tail);
            err = esp_partition_write(s_part, dst + aligned, last, sizeof(last));
            if (err != ESP_OK) return err;
        }
        copied += n;
    }
    (void)version;
    return ((~state) == expected_crc) ? ESP_OK : ESP_FAIL;
}

static esp_err_t verify_slots_data(int slot, uint8_t version, const char *name, uint16_t data_len,
                                   uint32_t expected_crc) {
    uint8_t buf[LUT_READ_CHUNK];
    uint32_t state = 0xFFFFFFFFu;
    uint32_t off = 0;
    const size_t data_off = data_offset_for(version, strlen(name));
    while (off < data_len) {
        uint32_t n = data_len - off;
        if (n > sizeof(buf)) n = (uint32_t)sizeof(buf);
        const esp_err_t err = esp_partition_read(s_part, (size_t)slot_offset(slot) + data_off + off,
                                                 buf, n);
        if (err != ESP_OK) return err;
        state = crc32_feed(state, buf, n);
        off += n;
    }
    return ((~state) == expected_crc) ? ESP_OK : ESP_FAIL;
}

static esp_err_t rename_locked(const char *from, const char *to) {
    size_t to_len = 0;
    if (!name_valid(to, &to_len)) return ESP_ERR_INVALID_ARG;
    if (from == NULL || from[0] == '\0' || strlen(from) > LUT_NAME_MAX) return ESP_ERR_INVALID_ARG;
    if (strcmp(from, to) == 0 || name_eq(from, to)) return ESP_ERR_INVALID_ARG;
    if (s_part == NULL) return ESP_ERR_NOT_FOUND;

    int src_slot = -1;
    lut_meta_t src;
    uint32_t expected_crc = 0;
    if (!find_record(from, &src_slot, &src, &expected_crc)) return ESP_ERR_NOT_FOUND;
    // The store treats names case-insensitively.  Check the destination before
    // allocating so an unrelated record can never be selected as "old_pending".
    lut_meta_t existing;
    if (find_record(to, NULL, &existing, NULL)) return ESP_ERR_INVALID_STATE;

    const size_t new_data_off = data_offset_for(LUT_VER_CURRENT, to_len);
    const size_t src_data_off = data_offset_for(src.version, strlen(src.name));
    const uint32_t span32 = (uint32_t)((new_data_off + src.data_len + LUT_SLOT_BYTES - 1u) /
                                       LUT_SLOT_BYTES);
    if (span32 == 0u || span32 > LUT_MAX_SLOTS) return ESP_ERR_INVALID_SIZE;
    const int new_slots = (int)span32;
    const int new_slot = find_free_span(new_slots);
    if (new_slot < 0) {
        PLOGW(TAG, "rename \"%s\" -> \"%s\": no free span", from, to);
        return (new_slot == -2) ? ESP_FAIL : ESP_ERR_NO_MEM;
    }

    // Validate the source before touching flash.  A corrupt source is not
    // turned into a freshly-valid-looking renamed record.
    esp_err_t err = verify_slots_data(src_slot, src.version, src.name, src.data_len, expected_crc);
    if (err != ESP_OK) return err;
    err = erase_slots(new_slot, new_slots);
    if (err != ESP_OK) return err;
    err = copy_record_data(src_slot, &src, src.version, src_data_off, new_slot, new_data_off,
                           expected_crc);
    if (err != ESP_OK) {
        (void)erase_slots(new_slot, new_slots);
        return err;
    }
    // Verify what actually reached flash before making the new header visible.
    err = verify_slots_data(new_slot, LUT_VER_CURRENT, to, src.data_len, expected_crc);
    if (err != ESP_OK) {
        (void)erase_slots(new_slot, new_slots);
        return err;
    }

    uint8_t hdr[LUT_HDR_BYTES + LUT_NAME_MAX + 1];
    memset(hdr, 0, sizeof(hdr));
    const uint32_t magic = LUT_MAGIC;
    const uint16_t ver = LUT_VER_CURRENT;
    if (s_generation == 0xFFFFu) s_generation = 0;
    const uint16_t generation = ++s_generation;
    memcpy(hdr + 0, &magic, sizeof(magic));
    memcpy(hdr + 4, &ver, sizeof(ver));
    hdr[6] = (uint8_t)to_len;
    hdr[7] = (uint8_t)src.grid;
    memcpy(hdr + 8, &src.data_len, sizeof(src.data_len));
    memcpy(hdr + 10, &generation, sizeof(generation));
    memcpy(hdr + 12, &expected_crc, sizeof(expected_crc));
    memcpy(hdr + LUT_HDR_BYTES, to, to_len);
    err = esp_partition_write(s_part, slot_offset(new_slot), hdr, new_data_off);
    if (err != ESP_OK) {
        (void)erase_slots(new_slot, new_slots);
        return err;
    }
    // A short write can report success without committing every header field.
    // Do not erase the source until the newly written header itself reads back.
    lut_meta_t committed;
    uint32_t committed_crc = 0;
    if (read_slot(new_slot, &committed, &committed_crc) != 1 ||
        committed.version != LUT_VER_CURRENT || committed.grid != src.grid ||
        committed.data_len != src.data_len || committed.generation != generation ||
        committed_crc != expected_crc || strcmp(committed.name, to) != 0) {
        (void)erase_slots(new_slot, new_slots);
        return ESP_FAIL;
    }

    // The new record is now committed and verified.  Only now may the source
    // be erased.  The commit point has passed: never roll back the new record
    // after an erase error here, since the failing erase may already have
    // destroyed the old header (rolling back would then lose the only copy).
    esp_err_t old_err = erase_slots(src_slot, src.slots);
    if (old_err != ESP_OK) {
        // A transient erase failure is harmless to retry now that "to" is
        // durable.  If cleanup still fails, keep the committed record and
        // report the actual record count; the old record may remain visible
        // alongside it and can be removed explicitly.
        old_err = erase_slots(src_slot, src.slots);
    }
    if (old_err != ESP_OK) {
        const int actual = count_records();
        if (actual >= 0) s_count = actual;
        else s_count++;
        PLOGW(TAG, "rename \"%s\" -> \"%s\": source cleanup failed (%s); new record kept", from, to,
              esp_err_to_name(old_err));
        return ESP_OK;
    }
    PLOGI(TAG, "renamed LUT \"%s\" -> \"%s\" (slot %d x%d)", from, to, new_slot, new_slots);
    return ESP_OK;
}

esp_err_t app_lut_store_rename(const char *from, const char *to) {
    if (from == NULL || to == NULL) return ESP_ERR_INVALID_ARG;
    if (!s_inited) (void)app_lut_store_init();
    if (!store_lock()) return ESP_ERR_TIMEOUT;
    const esp_err_t err = rename_locked(from, to);
    store_unlock();
    return err;
}
