#pragma once

#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#include "esp_partition.h"

/* Host-side flash image and deterministic failure injection for LUT store tests. */
void host_flash_reset(void);
uint8_t *host_flash_image(size_t *size_out);
const esp_partition_t *host_flash_partition(void);

/* Fail operation number `which` (zero based) for this kind; -1 disables. */
void host_flash_fail_read(int which);
void host_flash_fail_write(int which);
void host_flash_fail_erase(int which);
/* Fail every erase from `first` onward, after clearing `partial_bytes` first. */
void host_flash_fail_erase_from(int first, size_t partial_bytes);

/* Shorten the selected operation to this many bytes to model an interrupted write. */
void host_flash_short_write(int which, size_t bytes);
void host_flash_set_short_erase(int which);
void host_flash_clear_counters(void);

size_t host_flash_reads(void);
size_t host_flash_writes(void);
size_t host_flash_erases(void);
