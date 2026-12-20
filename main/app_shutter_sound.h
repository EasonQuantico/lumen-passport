// main/app_shutter_sound.h
// 本机快门拟音：不是录音文件，而是用确定性的整数波形合成一小段机械快门 + 过片声。
// 纯合成函数放在头里，主机测试与固件使用同一份实现；播放器在 app_shutter_sound.c。
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define APP_SHUTTER_SAMPLE_RATE 16000u
#define APP_SHUTTER_SAMPLE_COUNT 6080u /* 380 ms，足以听完两次帘幕与过片，不拖住下一张 */

// 32-bit phase accumulator triangle wave in [-32767, 32767].
static inline int32_t app_shutter_triangle(uint32_t phase) {
    const int32_t x = (int32_t)(phase >> 16); /* 0..65535 */
    const int32_t tri = (x < 32768) ? x : 65535 - x; /* 0..32768..0 */
    return (tri - 16384) * 2;
}

static inline uint32_t app_shutter_noise(uint32_t x) {
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    return x;
}

// One mono, signed 16-bit sample.  Deterministic for host tests and cheap enough
// to synthesize the whole short clip once during start-up (no audio malloc).
static inline int32_t app_shutter_sample_at(uint32_t n) {
    if (n >= APP_SHUTTER_SAMPLE_COUNT) return 0;
    int32_t out = 0;
    // First curtain: a bright, swiftly damped metallic click.
    if (n < 720u) {
        const int32_t env = (int32_t)(720u - n);
        const int32_t noise = (int32_t)(app_shutter_noise(n * 2654435761u + 0x51u) >> 16) - 32768;
        const int32_t ring = app_shutter_triangle(n * 168662971u + 0x24000000u);
        out += ((noise * 42) / 100 + (ring * 43) / 100) * env / 720;
    }
    // Film advance: low motor hum with a second harmonic, starting after a short
    // mechanical gap and fading out before the end (no unbounded loop/noise).
    if (n >= 560u && n < 5600u) {
        const uint32_t age = n - 560u;
        int32_t env = 32767;
        if (age < 240u) env = (int32_t)(age * 32767u / 240u);
        if (age > 4300u) env = (int32_t)((4800u - age) * 32767u / 500u);
        if (env < 0) env = 0;
        const int32_t hum = app_shutter_triangle(n * 30896316u);       // ~115 Hz
        const int32_t harm = app_shutter_triangle(n * 61792632u + 0x10000000u); // ~230 Hz
        out += ((hum * 37) / 100) * env / 32767;
        out += ((harm * 19) / 100) * env / 32767;
        // Ratchet teeth every 12 ms: tiny decaying broadband ticks over the motor.
        const uint32_t tooth = age % 192u;
        if (tooth < 64u) {
            const int32_t tick = (int32_t)(app_shutter_noise((age / 192u) * 97u + 0x7u) >> 16) - 32768;
            out += ((tick * 15) / 100) * (int32_t)(64u - tooth) / 64 * env / 32767;
        }
    }
    // Second curtain closes a little later and softer than the first.
    if (n >= 5040u && n < 5600u) {
        const uint32_t age = n - 5040u;
        const int32_t env = (int32_t)(560u - age);
        const int32_t noise = (int32_t)(app_shutter_noise(age * 2246822519u + 0x93u) >> 16) - 32768;
        const int32_t ring = app_shutter_triangle(age * 134539495u + 0x10000000u);
        out += ((noise * 24) / 100 + (ring * 26) / 100) * env / 560;
    }
    if (out > 32767) out = 32767;
    if (out < -32768) out = -32768;
    return out;
}

// Lifetime helpers. init is idempotent; failures degrade to silent operation.
// play is nonblocking and may be called from the main button consumer, never ISR.
bool app_shutter_sound_init(void);
void app_shutter_sound_play(void);
bool app_shutter_sound_enabled(void);
// Persists to NVS. Returns false (state unchanged) when storage is unavailable.
bool app_shutter_sound_set_enabled(bool enabled);
const char *app_shutter_sound_last_error(void);
// Stop current PCM, wait for the worker to park, then park the codec for reset/deep sleep.
void app_shutter_sound_prepare_deep_sleep(void);

#ifdef __cplusplus
}
#endif
