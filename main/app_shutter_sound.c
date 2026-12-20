// main/app_shutter_sound.c
// 本地快门音：点击取景器的 OK 只投递一个通知，真正 PCM 写入在独立 worker 中。
// 合成数据只在启动时生成一次；不允许从 ISR 调用。
#include "app_shutter_sound.h"

#include <stdint.h>
#include <string.h>

#include "bsp_audio.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs.h"
#include "nvs_flash.h"

static const char *TAG = "shutter";
static int16_t s_pcm[APP_SHUTTER_SAMPLE_COUNT];
static TaskHandle_t s_task;
static SemaphoreHandle_t s_idle;
static nvs_handle_t s_nvs;
static bool s_nvs_ok;
static bool s_inited;
static volatile bool s_enabled = true;
static volatile bool s_suspended;
static bool s_audio_tried;
static bool s_audio_ok;
static const char *s_last_error = "";

static void audio_worker(void *arg) {
    (void)arg;
    for (;;) {
        (void)ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        if (!s_suspended && s_enabled) {
            if (!s_audio_tried) {
                s_audio_tried = true;
                esp_err_t err = bsp_audio_init();
                if (err == ESP_OK) err = bsp_audio_set_format(APP_SHUTTER_SAMPLE_RATE, 16, 1);
                if (err == ESP_OK) {
                    bsp_audio_set_volume(78);
                    s_audio_ok = true;
                } else {
                    ESP_LOGW(TAG, "audio unavailable: %s", esp_err_to_name(err));
                }
            }
            if (s_audio_ok) {
                // 20 ms chunks let deep-sleep teardown preempt the clip promptly.
                for (uint32_t off = 0; off < APP_SHUTTER_SAMPLE_COUNT; off += 320u) {
                    if (s_suspended || !s_enabled) break;
                    uint32_t n = APP_SHUTTER_SAMPLE_COUNT - off;
                    if (n > 320u) n = 320u;
                    esp_err_t err = bsp_audio_write(&s_pcm[off], n * sizeof(int16_t));
                    if (err != ESP_OK) {
                        ESP_LOGW(TAG, "audio write failed: %s", esp_err_to_name(err));
                        s_audio_ok = false;
                        break;
                    }
                }
            }
        }
        // s_idle is a park acknowledgement for deep-sleep teardown, not a
        // per-playback completion signal. Giving it after ordinary playback
        // leaves a stale token that makes prepare_deep_sleep return too soon.
        if (s_suspended) {
            if (s_idle != NULL) (void)xSemaphoreGive(s_idle);
            // A play request may have arrived while we were in the clip loop.
            // Discard it before blocking again; sleep preparation is one-way.
            (void)ulTaskNotifyTake(pdTRUE, 0);
        }
    }
}

bool app_shutter_sound_init(void) {
    if (s_inited) return true;
    for (uint32_t i = 0; i < APP_SHUTTER_SAMPLE_COUNT; i++) s_pcm[i] = (int16_t)app_shutter_sample_at(i);
    esp_err_t err = nvs_flash_init();
    if (err == ESP_OK) {
        if (nvs_open("shutter", NVS_READWRITE, &s_nvs) == ESP_OK) {
            s_nvs_ok = true;
            uint8_t value = 1;
            esp_err_t get = nvs_get_u8(s_nvs, "enabled", &value);
            if (get == ESP_OK) s_enabled = value != 0;
            else if (get != ESP_ERR_NVS_NOT_FOUND) {
                s_last_error = esp_err_to_name(get);
                s_nvs_ok = false; // 不把读失败当成默认值后覆盖用户偏好
            }
        } else {
            s_last_error = "nvs_open";
        }
    } else {
        s_last_error = esp_err_to_name(err);
    }
    s_idle = xSemaphoreCreateBinary();
    if (s_idle != NULL &&
        xTaskCreate(audio_worker, "shutter", 3072, NULL, 2, &s_task) != pdPASS) {
        s_task = NULL;
    }
    if (s_task == NULL) {
        if (s_idle != NULL) {
            vSemaphoreDelete(s_idle);
            s_idle = NULL;
        }
        ESP_LOGW(TAG, "audio worker unavailable");
        return false;
    }
    s_inited = true;
    ESP_LOGI(TAG, "shutter sound %s (audio worker %s)", s_enabled ? "ON" : "OFF",
             s_task != NULL ? "ready" : "unavailable");
    return true;
}

void app_shutter_sound_play(void) {
    if (!s_enabled || s_suspended || s_task == NULL) return;
    (void)xTaskNotify(s_task, 1u, eSetValueWithOverwrite);
}

bool app_shutter_sound_enabled(void) { return s_enabled; }
const char *app_shutter_sound_last_error(void) { return s_last_error; }

bool app_shutter_sound_set_enabled(bool enabled) {
    if (!s_inited) return false;
    if (enabled == s_enabled) return true;
    if (!s_nvs_ok) {
        s_last_error = "nvs unavailable";
        return false;
    }
    esp_err_t err = nvs_set_u8(s_nvs, "enabled", enabled ? 1u : 0u);
    if (err == ESP_OK) err = nvs_commit(s_nvs);
    if (err != ESP_OK) {
        s_last_error = esp_err_to_name(err);
        return false;
    }
    s_enabled = enabled;
    if (!enabled && s_task != NULL) (void)xTaskNotify(s_task, 1u, eSetValueWithOverwrite);
    return true;
}

void app_shutter_sound_prepare_deep_sleep(void) {
    s_suspended = true;
    if (s_task != NULL && s_idle != NULL) {
        // Defensive drain (older playback completions are gone in this
        // implementation). The acknowledgement below is only given once the
        // worker observes suspension, including after an in-flight clip.
        (void)xSemaphoreTake(s_idle, 0);
        (void)xTaskNotify(s_task, 1u, eSetValueWithOverwrite);
        if (xSemaphoreTake(s_idle, pdMS_TO_TICKS(1500)) != pdTRUE) {
            ESP_LOGW(TAG, "audio worker did not park before sleep");
        }
    }
    if (s_audio_tried) (void)bsp_audio_prepare_deep_sleep();
}
