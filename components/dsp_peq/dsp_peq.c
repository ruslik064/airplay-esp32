#include "dsp_peq.h"
#include "dsp_bridge.h"
#include "esp_log.h"
#include "nvs.h"
#include <string.h>
#include <math.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#define TAG "dsp_peq"
#define NVS_NS         "dspcfg"
#define NVS_KEY_BLOCKS "peq_blocks"
#define NVS_KEY_APPLY  "peq_apply"

typedef struct {
    uint8_t         count;
    dsp_peq_block_t blocks[DSP_PEQ_MAX_BLOCKS];
} peq_store_t;

static peq_store_t       s_store;
static bool              s_apply_on_boot = true;
static SemaphoreHandle_t s_lock = NULL;

static bool nvs_load(void) {
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) return false;
    size_t sz = sizeof(s_store);
    esp_err_t r = nvs_get_blob(h, NVS_KEY_BLOCKS, &s_store, &sz);
    uint8_t ap = 1;
    nvs_get_u8(h, NVS_KEY_APPLY, &ap);
    nvs_close(h);
    s_apply_on_boot = (ap != 0);
    return r == ESP_OK && sz == sizeof(s_store);
}

static void nvs_save_blocks(void) {
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_blob(h, NVS_KEY_BLOCKS, &s_store, sizeof(s_store));
    nvs_commit(h);
    nvs_close(h);
}

static void nvs_save_apply(void) {
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_u8(h, NVS_KEY_APPLY, s_apply_on_boot ? 1 : 0);
    nvs_commit(h);
    nvs_close(h);
}

static esp_err_t safeload_band(uint16_t addr, const float c[5]) {
    if (addr == 0xFFFF) return ESP_ERR_NOT_SUPPORTED;
    uint8_t buf[20];
    for (int i = 0; i < 5; i++) {
        int32_t raw = (int32_t)roundf(c[i] * 16777216.0f);
        buf[i*4 + 0] = (uint8_t)(raw >> 24);
        buf[i*4 + 1] = (uint8_t)(raw >> 16);
        buf[i*4 + 2] = (uint8_t)(raw >> 8);
        buf[i*4 + 3] = (uint8_t)(raw);
    }
    return adau1467_safeload(addr, 5, buf);
}

static void apply_all_blocks(void) {
    for (int b = 0; b < s_store.count; b++) {
        const dsp_peq_block_t *blk = &s_store.blocks[b];
        for (int k = 0; k < blk->count && k < DSP_PEQ_MAX_BANDS; k++) {
            const dsp_peq_band_t *band = &blk->bands[k];
            uint16_t addr = blk->base_addr + k * 5;
            if (band->bypass) {
                float flat[5] = {0, 0, 1.0f, 0, 0};
                safeload_band(addr, flat);
            } else {
                safeload_band(addr, band->coeffs);
            }
        }
    }
}

esp_err_t dsp_peq_init(void) {
    if (s_lock) return ESP_OK;
    s_lock = xSemaphoreCreateMutex();
    if (!s_lock) return ESP_ERR_NO_MEM;

    if (!nvs_load()) {
        memset(&s_store, 0, sizeof(s_store));
        s_apply_on_boot = true;
        nvs_save_blocks();
        nvs_save_apply();
        ESP_LOGI(TAG, "no PEQ blocks in NVS (empty)");
    }

    ESP_LOGI(TAG, "loaded %u PEQ block(s), apply_on_boot=%d",
             s_store.count, s_apply_on_boot ? 1 : 0);

    if (s_apply_on_boot) {
        apply_all_blocks();
        ESP_LOGI(TAG, "applied all bands on boot");
    } else {
        ESP_LOGI(TAG, "apply_on_boot=false — DSP left flat");
    }
    return ESP_OK;
}

esp_err_t dsp_peq_band(uint16_t addr, const float c[5]) {
    return safeload_band(addr, c);
}

bool dsp_peq_apply_on_boot(void) { return s_apply_on_boot; }

esp_err_t dsp_peq_set_apply_on_boot(bool on) {
    if (!s_lock) return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_apply_on_boot = on;
    nvs_save_apply();
    xSemaphoreGive(s_lock);
    ESP_LOGI(TAG, "apply_on_boot set to %d", on ? 1 : 0);
    return ESP_OK;
}

int dsp_peq_block_count(void) {
    return s_lock ? s_store.count : 0;
}

bool dsp_peq_get_block(uint8_t idx, dsp_peq_block_t *out) {
    if (!s_lock || !out) return false;
    if (idx >= s_store.count) return false;
    *out = s_store.blocks[idx];
    return true;
}

esp_err_t dsp_peq_set_all(const dsp_peq_block_t *blocks, uint8_t count) {
    if (!s_lock) return ESP_ERR_INVALID_STATE;
    if (count > DSP_PEQ_MAX_BLOCKS) return ESP_ERR_INVALID_ARG;

    xSemaphoreTake(s_lock, portMAX_DELAY);
    memset(&s_store, 0, sizeof(s_store));
    s_store.count = count;
    for (int i = 0; i < count; i++) {
        s_store.blocks[i] = blocks[i];
        if (s_store.blocks[i].count > DSP_PEQ_MAX_BANDS)
            s_store.blocks[i].count = DSP_PEQ_MAX_BANDS;
    }
    nvs_save_blocks();
    xSemaphoreGive(s_lock);
    return ESP_OK;
}