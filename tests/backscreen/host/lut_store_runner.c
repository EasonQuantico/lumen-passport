#include "app_lut_store.h"
#include "host_flash.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define FLASH_BYTES (0xe000u)
#define CHECK(x) do { if (!(x)) { \
    fprintf(stderr, "check failed at line %d: %s\n", __LINE__, #x); return false; \
} } while (0)

static uint8_t lut_data[LUT_DATA_MAX];
static uint8_t snapshot[FLASH_BYTES];
static uint8_t snapshot2[FLASH_BYTES];

static uint32_t crc_feed(uint32_t crc, const uint8_t *p, size_t len) {
    for (size_t i = 0; i < len; i++) {
        crc ^= p[i];
        for (int b = 0; b < 8; b++) crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
    }
    return crc;
}

static uint32_t fill_data(uint16_t grid, unsigned seed) {
    const size_t len = (size_t)grid * grid * grid * 3u;
    for (size_t i = 0; i < len; i++) lut_data[i] = (uint8_t)((i * 31u + seed * 17u) % 251u);
    return crc_feed(0xffffffffu, lut_data, len) ^ 0xffffffffu;
}

static bool put_lut(const char *name, uint16_t grid, unsigned seed) {
    const size_t len = (size_t)grid * grid * grid * 3u;
    (void)fill_data(grid, seed);
    lut_write_t w;
    esp_err_t err = app_lut_store_begin(&w, name, grid);
    if (err != ESP_OK) { fprintf(stderr, "begin %s: %d\n", name, err); return false; }
    size_t off = 0;
    while (off < len) {
        const size_t n = len - off < 332u ? len - off : 332u;
        err = app_lut_store_write(&w, lut_data + off, n);
        if (err != ESP_OK) { fprintf(stderr, "write %s at %u: %d\n", name, (unsigned)off, err); app_lut_store_abort(&w); return false; }
        off += n;
    }
    err = app_lut_store_finish(&w);
    if (err != ESP_OK) fprintf(stderr, "finish %s: %d, written %u/%u\n", name, err,
                               (unsigned)w.written, (unsigned)w.data_len);
    return err == ESP_OK;
}

static int raw_slot_for(const char *name) {
    const size_t want = strlen(name);
    for (int slot = 0; slot < 14; slot++) {
        const uint8_t *p = host_flash_image(NULL) + slot * LUT_SLOT_BYTES;
        uint32_t magic;
        uint16_t data_len;
        memcpy(&magic, p, 4);
        memcpy(&data_len, p + 8, 2);
        if (magic == 0x4C555431u && p[6] == want && memcmp(p + 16, name, want) == 0 &&
            data_len == (uint16_t)((unsigned)p[7] * p[7] * p[7] * 3u)) return slot;
    }
    return -1;
}

static uint32_t stored_crc_at(int slot) {
    uint32_t crc = 0;
    memcpy(&crc, host_flash_image(NULL) + slot * LUT_SLOT_BYTES + 12, 4);
    return crc;
}

static uint16_t stored_generation_at(int slot) {
    uint16_t gen;
    memcpy(&gen, host_flash_image(NULL) + slot * LUT_SLOT_BYTES + 10, 2);
    return gen;
}

/* Compare the stored payload against lut_data (the pattern used by the last fill). */
static bool data_matches(const char *name, uint16_t grid, uint32_t expected_crc) {
    const size_t len = (size_t)grid * grid * grid * 3u;
    uint8_t got[257];
    uint32_t crc = 0xffffffffu;
    esp_err_t r;
    for (size_t off = 0; off < len;) {
        const size_t n = (len - off < sizeof(got)) ? len - off : sizeof(got);
        r = app_lut_store_read_range(name, (uint32_t)off, got, (uint32_t)n);
        if (r != ESP_OK) { fprintf(stderr, "data_matches read %s off %u: %d\n", name, (unsigned)off, r); return false; }
        if (memcmp(got, lut_data + off, n) != 0) { fprintf(stderr, "data_matches mismatch %s off %u\n", name, (unsigned)off); return false; }
        crc = crc_feed(crc, got, n);
        off += n;
    }
    crc ^= 0xffffffffu;
    if (crc != expected_crc) { fprintf(stderr, "data_matches crc %08x vs %08x\n", (unsigned)crc, (unsigned)expected_crc); return false; }
    r = app_lut_store_verify(name);
    if (r != ESP_OK) fprintf(stderr, "data_matches verify %s: %d\n", name, r);
    return r == ESP_OK;
}

static bool test_rename(void) {
    CHECK(app_lut_store_count() == 0);
    CHECK(put_lut("old-short", 10, 1));
    const uint32_t old_crc = stored_crc_at(raw_slot_for("old-short"));
    CHECK(put_lut("keep", 17, 2));
    CHECK(put_lut("last", 5, 3));
    CHECK(app_lut_store_count() == 3);
    memcpy(snapshot, host_flash_image(NULL), FLASH_BYTES);
    char longname[41];
    memset(longname, 'n', 40);
    longname[40] = '\0';
    CHECK(app_lut_store_rename("old-short", longname) == ESP_OK);
    CHECK(app_lut_store_count() == 3);
    CHECK(!app_lut_store_find("old-short", NULL));
    lut_meta_t m;
    CHECK(app_lut_store_find(longname, &m));
    CHECK(m.grid == 10 && m.data_len == 3000 && m.version == 2 && m.slots == 1 && m.generation == 4);
    CHECK(stored_crc_at(raw_slot_for(longname)) == old_crc);
    CHECK(raw_slot_for("old-short") == -1);
    CHECK(stored_generation_at(raw_slot_for("keep")) == 2);
    CHECK(stored_generation_at(raw_slot_for("last")) == 3);
    (void)fill_data(10, 1);
    CHECK(data_matches(longname, 10, old_crc));
    /* Only the erased source page and the newly allocated page may differ. */
    memcpy(snapshot2, host_flash_image(NULL), FLASH_BYTES);
    const int old_slot = 0;
    const int new_slot = raw_slot_for(longname);
    CHECK(new_slot == 6);
    for (int s = 0; s < 14; s++) {
        if (s == old_slot || s == new_slot) continue;
        CHECK(memcmp(snapshot + s * LUT_SLOT_BYTES, snapshot2 + s * LUT_SLOT_BYTES, LUT_SLOT_BYTES) == 0);
    }
    CHECK(memcmp(snapshot + old_slot * LUT_SLOT_BYTES, snapshot2 + old_slot * LUT_SLOT_BYTES, LUT_SLOT_BYTES) != 0);
    /* Rename back: first-fit may reuse the old hole only after the new copy is committed. */
    CHECK(app_lut_store_rename(longname, "old-short") == ESP_OK);
    CHECK(app_lut_store_count() == 3);
    CHECK(raw_slot_for(longname) == -1 && raw_slot_for("old-short") == 0);
    CHECK(stored_crc_at(0) == old_crc);
    (void)fill_data(10, 1);
    CHECK(data_matches("old-short", 10, old_crc));
    CHECK(app_lut_store_find("keep", NULL) && app_lut_store_find("last", NULL));
    return true;
}

static bool test_collision(void) {
    CHECK(put_lut("Alpha", 5, 1));
    CHECK(put_lut("Beta", 5, 2));
    CHECK(app_lut_store_count() == 2);
    memcpy(snapshot, host_flash_image(NULL), FLASH_BYTES);
    CHECK(app_lut_store_rename("Alpha", "Beta") == ESP_ERR_INVALID_STATE);
    CHECK(app_lut_store_rename("Alpha", "beta") == ESP_ERR_INVALID_STATE);
    CHECK(app_lut_store_rename("Alpha", "Alpha") == ESP_ERR_INVALID_ARG);
    CHECK(app_lut_store_rename("Alpha", "alpha") == ESP_ERR_INVALID_ARG);
    CHECK(app_lut_store_rename("missing", "New") == ESP_ERR_NOT_FOUND);
    CHECK(memcmp(snapshot, host_flash_image(NULL), FLASH_BYTES) == 0);
    CHECK(app_lut_store_count() == 2);
    CHECK(app_lut_store_rename("Alpha", "Alpha2") == ESP_OK);
    CHECK(app_lut_store_rename("Alpha2", "Beta2") == ESP_OK);
    CHECK(app_lut_store_find("Alpha2", NULL) == false && app_lut_store_find("Beta2", NULL));
    CHECK(app_lut_store_count() == 2);
    return true;
}

static bool test_invalid(void) {
    CHECK(put_lut("Valid", 5, 1));
    const int slot = raw_slot_for("Valid");
    const uint32_t crc = stored_crc_at(slot);
    memcpy(snapshot, host_flash_image(NULL), FLASH_BYTES);
    char too_long[42];
    memset(too_long, 'x', 41);
    too_long[41] = '\0';
    const char *bad[] = {"", too_long, "\xc3", "\x80", "\xc0\xaf", "a\nb", "a\x7f" "b",
                         "a|b", "a\"b", "a\\b", "\xed\xa0\x80"};
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++)
        CHECK(app_lut_store_rename("Valid", bad[i]) == ESP_ERR_INVALID_ARG);
    CHECK(app_lut_store_rename(NULL, "x") == ESP_ERR_INVALID_ARG);
    CHECK(app_lut_store_rename("Valid", NULL) == ESP_ERR_INVALID_ARG);
    CHECK(app_lut_store_rename("", "x") == ESP_ERR_INVALID_ARG);
    CHECK(memcmp(snapshot, host_flash_image(NULL), FLASH_BYTES) == 0);
    CHECK(app_lut_store_count() == 1 && app_lut_store_find("Valid", NULL));
    /* 13 three-byte scalars plus ASCII: exactly the 40-byte boundary. */
    char unicode[41];
    memset(unicode, 0, sizeof(unicode));
    for (int i = 0; i < 13; i++) memcpy(unicode + i * 3, "\xe9\x95\x9c", 3);
    unicode[39] = 'a';
    CHECK(strlen(unicode) == 40);
    CHECK(app_lut_store_rename("Valid", unicode) == ESP_OK);
    CHECK(app_lut_store_count() == 1 && raw_slot_for("Valid") == -1);
    (void)fill_data(5, 1);
    CHECK(data_matches(unicode, 5, crc));
    CHECK(app_lut_store_rename(unicode, "短名") == ESP_OK);
    (void)fill_data(5, 1);
    CHECK(data_matches("短名", 5, crc));
    return true;
}

static void seed_legacy_image(void) {
    uint8_t *p = host_flash_image(NULL);
    const uint8_t *name = (const uint8_t *)"v1";
    const uint16_t grid = 10;
    const uint16_t len = 3000;
    const uint32_t magic = 0x4C555431u;
    const uint16_t ver = 1, gen = 0;
    (void)fill_data(grid, 7);
    const uint32_t crc = crc_feed(0xffffffffu, lut_data, len) ^ 0xffffffffu;
    memcpy(p + 0, &magic, 4);
    memcpy(p + 4, &ver, 2);
    p[6] = 2;
    p[7] = 10;
    memcpy(p + 8, &len, 2);
    memcpy(p + 10, &gen, 2);
    memcpy(p + 12, &crc, 4);
    memcpy(p + 16, name, 2);
    memcpy(p + 18, lut_data, len);
}

static bool test_legacy(void) {
    const uint32_t crc = crc_feed(0xffffffffu, lut_data, 3000) ^ 0xffffffffu;
    lut_meta_t m;
    CHECK(app_lut_store_count() == 1 && app_lut_store_find("v1", &m));
    CHECK(m.version == 1 && m.generation == 0 && m.slots == 1);
    CHECK(app_lut_store_rename("v1", "renamed-legacy-long") == ESP_OK);
    CHECK(app_lut_store_count() == 1 && !app_lut_store_find("v1", NULL));
    CHECK(raw_slot_for("v1") == -1);
    CHECK(app_lut_store_find("renamed-legacy-long", &m));
    CHECK(m.version == 2 && m.generation == 1 && m.grid == 10 && m.data_len == 3000);
    CHECK(stored_crc_at(raw_slot_for("renamed-legacy-long")) == crc);
    CHECK(data_matches("renamed-legacy-long", 10, crc));
    return true;
}

static bool test_fault(const char *kind, int which) {
    CHECK(put_lut("Old", 10, 11));
    const int old_slot = raw_slot_for("Old");
    CHECK(old_slot >= 0);
    const uint32_t old_crc = stored_crc_at(old_slot);
    const uint32_t payload_crc = crc_feed(0xffffffffu, lut_data, 3000) ^ 0xffffffffu;
    memcpy(snapshot, host_flash_image(NULL), FLASH_BYTES);
    host_flash_clear_counters();
    if (strcmp(kind, "read") == 0) host_flash_fail_read(which);
    else if (strcmp(kind, "write") == 0) host_flash_fail_write(which);
    else if (strcmp(kind, "erase") == 0) host_flash_fail_erase(which);
    else if (strcmp(kind, "shortwrite") == 0) host_flash_short_write(which, 5);
    else if (strcmp(kind, "shorterase") == 0) host_flash_set_short_erase(which);
    else return false;
    const esp_err_t err = app_lut_store_rename("Old", "New");
    host_flash_fail_read(-1);
    host_flash_fail_write(-1);
    host_flash_fail_erase(-1);
    host_flash_short_write(-1, 0);
    host_flash_set_short_erase(-1);
    const int new_slot = raw_slot_for("New");
    if (err == ESP_OK) {
        CHECK(new_slot >= 0 && raw_slot_for("Old") == -1);
        CHECK(stored_crc_at(new_slot) == old_crc);
        CHECK(app_lut_store_count() == 1);
        CHECK(data_matches("New", 10, payload_crc));
    } else {
        CHECK(raw_slot_for("Old") == old_slot);
        CHECK(app_lut_store_count() == 1);
        CHECK(app_lut_store_find("Old", NULL) && !app_lut_store_find("New", NULL));
        CHECK(new_slot == -1);
        CHECK(stored_crc_at(old_slot) == old_crc);
        CHECK(data_matches("Old", 10, payload_crc));
        /* Source page must be untouched on every failed rename. */
        CHECK(memcmp(snapshot + old_slot * LUT_SLOT_BYTES,
                     host_flash_image(NULL) + old_slot * LUT_SLOT_BYTES, LUT_SLOT_BYTES) == 0);
    }
    return true;
}

static bool test_corrupt_source(void) {
    CHECK(put_lut("Old", 10, 11));
    const int old_slot = raw_slot_for("Old");
    const uint32_t old_crc = stored_crc_at(old_slot);
    host_flash_image(NULL)[old_slot * LUT_SLOT_BYTES + 20] ^= 0x01u; /* v2, 3-byte name */
    memcpy(snapshot, host_flash_image(NULL), FLASH_BYTES);
    CHECK(app_lut_store_rename("Old", "New") != ESP_OK);
    CHECK(memcmp(snapshot, host_flash_image(NULL), FLASH_BYTES) == 0);
    CHECK(raw_slot_for("Old") == old_slot && raw_slot_for("New") == -1);
    CHECK(app_lut_store_count() == 1);
    (void)old_crc;
    return true;
}

static bool test_cleanup_fault(size_t partial_bytes) {
    CHECK(put_lut("Old", 10, 11));
    const int old_slot = raw_slot_for("Old");
    const uint32_t old_crc = stored_crc_at(old_slot);
    const uint32_t old_payload_crc = fill_data(10, 11);
    CHECK(put_lut("Keep", 10, 22));
    const int keep_slot = raw_slot_for("Keep");
    const uint32_t keep_crc = stored_crc_at(keep_slot);
    const uint32_t keep_payload_crc = fill_data(10, 22);
    CHECK(app_lut_store_count() == 2);

    host_flash_clear_counters();
    // Erase #0 clears the temporary span. Cleanup attempts #1 and #2 both fail;
    // the failure may have destroyed the old header before reporting the error.
    host_flash_fail_erase_from(1, partial_bytes);
    const esp_err_t err = app_lut_store_rename("Old", "New");
    host_flash_fail_erase_from(-1, 0);

    // Once New was committed, a cleanup failure must not roll it back and erase
    // the only surviving copy. No unrelated record may be harmed either.
    CHECK(err == ESP_OK);
    const int new_slot = raw_slot_for("New");
    CHECK(new_slot >= 0 && new_slot != old_slot && new_slot != keep_slot);
    CHECK(stored_crc_at(new_slot) == old_crc);
    const bool old_survives = partial_bytes == 0;
    CHECK(raw_slot_for("Old") == (old_survives ? old_slot : -1));
    CHECK(app_lut_store_count() == (old_survives ? 3 : 2));
    CHECK(raw_slot_for("Keep") == keep_slot && stored_crc_at(keep_slot) == keep_crc);
    CHECK(fill_data(10, 11) == old_payload_crc);
    CHECK(data_matches("New", 10, old_payload_crc));
    if (old_survives) CHECK(data_matches("Old", 10, old_payload_crc));
    CHECK(fill_data(10, 22) == keep_payload_crc);
    CHECK(data_matches("Keep", 10, keep_payload_crc));
    return true;
}

int main(int argc, char **argv) {
    if (argc < 2) return 64;
    host_flash_reset();
    if (strcmp(argv[1], "legacy") == 0) seed_legacy_image();
    if (app_lut_store_init() != ESP_OK) return 65;
    bool ok = false;
    if (strcmp(argv[1], "rename") == 0) ok = test_rename();
    else if (strcmp(argv[1], "collision") == 0) ok = test_collision();
    else if (strcmp(argv[1], "invalid") == 0) ok = test_invalid();
    else if (strcmp(argv[1], "legacy") == 0) ok = test_legacy();
    else if (strcmp(argv[1], "fault") == 0 && argc == 4)
        ok = test_fault(argv[2], atoi(argv[3]));
    else if (strcmp(argv[1], "corrupt") == 0) ok = test_corrupt_source();
    else if (strcmp(argv[1], "cleanup") == 0) ok = test_cleanup_fault(0);
    else if (strcmp(argv[1], "cleanup-partial") == 0) {
        ok = test_cleanup_fault(LUT_SLOT_BYTES);
    }
    if (!ok) {
        fprintf(stderr, "scenario failed: %s%s%s\n", argv[1], argc > 2 ? " " : "", argc > 2 ? argv[2] : "");
        return 1;
    }
    if (argc > 3) printf("%s %s %s PASS\n", argv[1], argv[2], argv[3]);
    else printf("%s PASS\n", argv[1]);
    return 0;
}
