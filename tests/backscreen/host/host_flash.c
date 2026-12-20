#include "host_flash.h"

#include <stdlib.h>
#include <string.h>

#include "esp_partition.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#define FLASH_BYTES (0xe000u)

static uint8_t image[FLASH_BYTES];
static const esp_partition_t partition = {"lutfs", FLASH_BYTES};
static int mutex_storage;
static int fail_read = -1, fail_write = -1, fail_erase = -1;
static int fail_erase_from = -1;
static size_t fail_erase_partial;
static int short_write = -1;
static size_t short_write_bytes;
static int short_erase = -1;
static size_t reads, writes, erases;

void host_flash_reset(void) {
    memset(image, 0xff, sizeof(image));
    fail_read = fail_write = fail_erase = -1;
    fail_erase_from = -1;
    fail_erase_partial = 0;
    short_write = short_erase = -1;
    short_write_bytes = 0;
    reads = writes = erases = 0;
}

uint8_t *host_flash_image(size_t *size_out) {
    if (size_out != NULL) *size_out = sizeof(image);
    return image;
}

const esp_partition_t *host_flash_partition(void) { return &partition; }
void host_flash_fail_read(int which) { fail_read = which; }
void host_flash_fail_write(int which) { fail_write = which; }
void host_flash_fail_erase(int which) { fail_erase = which; }
void host_flash_fail_erase_from(int first, size_t partial_bytes) {
    fail_erase_from = first;
    fail_erase_partial = partial_bytes;
}
void host_flash_short_write(int which, size_t bytes) {
    short_write = which;
    short_write_bytes = bytes;
}
void host_flash_set_short_erase(int which) { short_erase = which; }
void host_flash_clear_counters(void) { reads = writes = erases = 0; }
size_t host_flash_reads(void) { return reads; }
size_t host_flash_writes(void) { return writes; }
size_t host_flash_erases(void) { return erases; }

const char *esp_err_to_name(esp_err_t err) {
    switch (err) {
        case ESP_OK: return "ESP_OK";
        case ESP_ERR_NO_MEM: return "ESP_ERR_NO_MEM";
        case ESP_ERR_INVALID_ARG: return "ESP_ERR_INVALID_ARG";
        case ESP_ERR_INVALID_STATE: return "ESP_ERR_INVALID_STATE";
        case ESP_ERR_NOT_FOUND: return "ESP_ERR_NOT_FOUND";
        default: return "ESP_FAIL";
    }
}

SemaphoreHandle_t xSemaphoreCreateMutex(void) { return &mutex_storage; }
int xSemaphoreTake(SemaphoreHandle_t handle, unsigned timeout) {
    (void)timeout;
    return handle == &mutex_storage;
}
int xSemaphoreGive(SemaphoreHandle_t handle) { return handle == &mutex_storage; }

const esp_partition_t *esp_partition_find_first(int type, int subtype, const char *label) {
    if (type != ESP_PARTITION_TYPE_DATA || subtype != ESP_PARTITION_SUBTYPE_DATA_FAT ||
        label == NULL || strcmp(label, "lutfs") != 0) return NULL;
    return &partition;
}

esp_err_t esp_partition_read(const esp_partition_t *part, size_t offset, void *out, size_t len) {
    const size_t n = reads++;
    if (part != &partition || out == NULL || offset > sizeof(image) || len > sizeof(image) - offset)
        return ESP_ERR_INVALID_ARG;
    if (fail_read >= 0 && n == (size_t)fail_read) return ESP_FAIL;
    memcpy(out, image + offset, len);
    return ESP_OK;
}

esp_err_t esp_partition_write(const esp_partition_t *part, size_t offset, const void *data, size_t len) {
    const size_t n = writes++;
    if (part != &partition || data == NULL || offset > sizeof(image) || len > sizeof(image) - offset)
        return ESP_ERR_INVALID_ARG;
    if (fail_write >= 0 && n == (size_t)fail_write) return ESP_FAIL;
    size_t actual = len;
    if (short_write >= 0 && n == (size_t)short_write && short_write_bytes < actual)
        actual = short_write_bytes;
    memcpy(image + offset, data, actual);
    return ESP_OK;
}

esp_err_t esp_partition_erase_range(const esp_partition_t *part, size_t offset, size_t len) {
    const size_t n = erases++;
    if (part != &partition || offset > sizeof(image) || len > sizeof(image) - offset)
        return ESP_ERR_INVALID_ARG;
    if (fail_erase >= 0 && n == (size_t)fail_erase) return ESP_FAIL;
    if (fail_erase_from >= 0 && n >= (size_t)fail_erase_from) {
        if (fail_erase_partial > 0) {
            memset(image + offset, 0xff, fail_erase_partial < len ? fail_erase_partial : len);
        }
        return ESP_FAIL;
    }
    if (short_erase >= 0 && n == (size_t)short_erase) {
        memset(image + offset, 0xff, len / 2u);
        return ESP_OK;
    }
    memset(image + offset, 0xff, len);
    return ESP_OK;
}
