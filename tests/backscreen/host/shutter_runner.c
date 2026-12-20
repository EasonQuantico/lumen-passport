// Host fixture for the pure shutter waveform in app_shutter_sound.h.
// It never touches an audio codec, NVS, FreeRTOS or a device.
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "app_shutter_sound.h"

int main(int argc, char **argv) {
    if (argc != 2) return 2;
    if (strcmp(argv[1], "range") == 0) {
        printf("%u %u\n", (unsigned)APP_SHUTTER_SAMPLE_RATE,
               (unsigned)APP_SHUTTER_SAMPLE_COUNT);
        return 0;
    }
    if (strcmp(argv[1], "stats") != 0) return 2;

    uint32_t hash = 2166136261u;
    uint32_t nonzero = 0, positive = 0, negative = 0;
    int32_t min = 0, max = 0;
    uint32_t first_energy = 0, advance_energy = 0, close_energy = 0, after_energy = 0;
    for (uint32_t n = 0; n < APP_SHUTTER_SAMPLE_COUNT; n++) {
        const int32_t sample = app_shutter_sample_at(n);
        if (sample < -32768 || sample > 32767) return 3;
        if (sample != 0) nonzero++;
        if (sample > 0) positive++;
        if (sample < 0) negative++;
        if (sample < min) min = sample;
        if (sample > max) max = sample;
        const uint32_t square = (uint32_t)(sample * sample);
        if (n < 560u) first_energy += square;
        else if (n >= 5040u && n < 5600u) close_energy += square;
        else if (n >= 5600u) after_energy += square;
        else advance_energy += square;
        const uint32_t bits = (uint32_t)sample;
        for (unsigned byte = 0; byte < 4; byte++) {
            hash ^= (bits >> (byte * 8u)) & 0xffu;
            hash *= 16777619u;
        }
        if (app_shutter_sample_at(n) != sample) return 4;
    }
    printf("hash=%" PRIu32 " nonzero=%" PRIu32 " positive=%" PRIu32 " negative=%" PRIu32
           " min=%" PRId32 " max=%" PRId32 " first=%" PRIu32 " advance=%" PRIu32
           " tail=%" PRIu32 " silent=%" PRIu32 " after=%" PRId32 "\n",
           hash, nonzero, positive, negative, min, max, first_energy, advance_energy,
           close_energy, after_energy, app_shutter_sample_at(APP_SHUTTER_SAMPLE_COUNT));
    return 0;
}
