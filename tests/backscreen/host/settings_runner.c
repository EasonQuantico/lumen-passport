// Host fixture for pure hardware-settings list and marquee helpers in app_screen.h.
// No LVGL, ESP-IDF or flash access: only integer UI calculations are exercised.
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "app_screen.h"

static int integer(const char *text) {
    char *end = NULL;
    const long value = strtol(text, &end, 10);
    if (text == NULL || *text == '\0' || end == NULL || *end != '\0' || value < -100000000L ||
        value > 100000000L) {
        return -1;
    }
    return (int)value;
}

int main(int argc, char **argv) {
    if (argc < 2) return 2;
    if (strcmp(argv[1], "config") == 0) {
        printf("fps=%d hold=%u speed=%u gap=%u rows=%d\n",
               APP_SETTINGS_MARQUEE_FPS, (unsigned)APP_SETTINGS_MARQUEE_HOLD_MS,
               (unsigned)APP_SETTINGS_MARQUEE_SPEED_PX_S, (unsigned)APP_SETTINGS_MARQUEE_GAP_PX,
               APP_SETTINGS_LUT_ROWS);
        return 0;
    }
    if (strcmp(argv[1], "marquee") == 0 && argc == 5) {
        const int text = integer(argv[2]), avail = integer(argv[3]);
        char *end = NULL;
        const unsigned long long elapsed = strtoull(argv[4], &end, 10);
        if (argv[4] == end || *end != '\0') return 2;
        printf("%u\n", (unsigned)app_settings_marquee_offset(text, avail, (uint32_t)elapsed));
        return 0;
    }
    if (strcmp(argv[1], "move") == 0 && argc == 5) {
        const int selected = integer(argv[2]), delta = integer(argv[3]), count = integer(argv[4]);
        if (count < 0) return 2;
        printf("%d\n", app_settings_move_index(selected, delta, count));
        return 0;
    }
    if (strcmp(argv[1], "first") == 0 && argc == 5) {
        const int selected = integer(argv[2]), first = integer(argv[3]), count = integer(argv[4]);
        if (count < 0) return 2;
        printf("%d\n", app_settings_scroll_first(selected, first, count));
        return 0;
    }
    if (strcmp(argv[1], "guide-value") == 0 && argc == 3) {
        char *end = NULL;
        const double value = strtod(argv[2], &end);
        int out = -1;
        if (argv[2] == end || *end != '\0' ||
            !app_prefs_decode_int(value, 0, (int)APP_GUIDE_MASK, &out)) {
            puts("invalid");
        } else {
            printf("%d\n", out);
        }
        return 0;
    }
    if (strcmp(argv[1], "guide-alpha") == 0 && argc == 5) {
        printf("%u\n", (unsigned)app_guides_pixel_alpha((uint8_t)integer(argv[2]),
                                                        integer(argv[3]), integer(argv[4])));
        return 0;
    }
    if (strcmp(argv[1], "guide-blend") == 0 && argc == 5) {
        char *e1 = NULL, *e2 = NULL;
        const unsigned long under = strtoul(argv[2], &e1, 16);
        const unsigned long over = strtoul(argv[3], &e2, 16);
        const int alpha = integer(argv[4]);
        if (*argv[2] == '\0' || *e1 != '\0' || *argv[3] == '\0' || *e2 != '\0' ||
            under > 0xFFFFul || over > 0xFFFFul || alpha < 0 || alpha > 255) return 3;
        printf("%u\n", (unsigned)app_guides_blend_rgb565((uint16_t)under, (uint16_t)over,
                                                         (uint8_t)alpha));
        return 0;
    }
    if (strcmp(argv[1], "page-rows") == 0 && argc == 4) {
        printf("%d\n", app_settings_page_rows(integer(argv[2]), integer(argv[3])));
        return 0;
    }
    if (strcmp(argv[1], "toggle-guide") == 0 && argc == 4) {
        printf("%u\n", (unsigned)app_settings_toggle_guide((uint8_t)integer(argv[2]),
                                                           integer(argv[3])));
        return 0;
    }
    if (strcmp(argv[1], "is-stored") == 0 && argc == 4) {
        puts(app_settings_row_is_stored(integer(argv[2]), integer(argv[3])) ? "yes" : "no");
        return 0;
    }
    return 2;
}
