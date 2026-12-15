#include "dsp_custom.h"
#include "dsp_bridge.h"
#include "esp_log.h"
#include "nvs.h"
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#define TAG "dsp_custom"
#define NVS_NS      "dspcfg"
#define NVS_KEY     "custom"

typedef struct {
    uint8_t          count;
    dsp_custom_ctrl_t ctrls[DSP_CUSTOM_MAX];
} custom_store_t;

static custom_store_t    s_store;
static SemaphoreHandle_t s_lock = NULL;

/* ---------- NVS ---------- */
static bool nvs_load(void) {
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) return false;
    size_t sz = sizeof(s_store);
    esp_err_t r = nvs_get_blob(h, NVS_KEY, &s_store, &sz);
    nvs_close(h);
    return r == ESP_OK && sz == sizeof(s_store);
}
static void nvs_save(void) {
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_blob(h, NVS_KEY, &s_store, sizeof(s_store));
    nvs_commit(h);
    nvs_close(h);
}

/* ---------- Запись в DSP ---------- */
static esp_err_t write_dsp(uint16_t addr, int32_t value) {
    if (addr == 0xFFFF) return ESP_ERR_NOT_SUPPORTED;
    uint8_t buf[4] = {
        (uint8_t)(value >> 24), (uint8_t)(value >> 16),
        (uint8_t)(value >> 8),  (uint8_t)(value),
    };
    esp_err_t r = adau1467_write(addr, 4, buf);
    if (r == ESP_OK) {
        ESP_LOGI(TAG, "write 0x%04X = %ld  OK", addr, (long)value);
    } else {
        ESP_LOGE(TAG, "write 0x%04X = %ld  FAILED: %s",
                 addr, (long)value, esp_err_to_name(r));
    }
    return r;
}

/* ---------- Валидация/дефолт ---------- */
static void reset_value_to_default(dsp_custom_ctrl_t *c) {
    switch (c->type) {
    case DSP_CUSTOM_TOGGLE:
        c->value = 0;
        c->min = 0; c->max = 1; c->step = 1;
        break;
    case DSP_CUSTOM_RANGE:
        c->value = c->min;
        if (c->step <= 0) c->step = 1;
        break;
    case DSP_CUSTOM_SELECT:
        c->value = (c->count > 0) ? c->sel_vals[0] : 0;
        break;
    }
}

static bool ctrl_validate(const dsp_custom_ctrl_t *c) {
    if (c->label[0] == 0) return false;
    if (c->addr == 0xFFFF) return false;
    if (c->type > DSP_CUSTOM_SELECT) return false;
    if (c->type == DSP_CUSTOM_RANGE && c->min > c->max) return false;
    if (c->type == DSP_CUSTOM_SELECT) {
        if (c->count == 0 || c->count > DSP_CUSTOM_MAX_OPTIONS) return false;
    }
    return true;
}

static int32_t clamp_value(const dsp_custom_ctrl_t *c, int32_t v) {
    if (c->type == DSP_CUSTOM_TOGGLE) return v ? 1 : 0;
    if (c->type == DSP_CUSTOM_RANGE) {
        if (v < c->min) v = c->min;
        if (v > c->max) v = c->max;
        return v;
    }
    /* SELECT: проверить что v — один из sel_vals */
    for (int i = 0; i < c->count; i++) {
        if (c->sel_vals[i] == v) return v;
    }
    return (c->count > 0) ? c->sel_vals[0] : 0;
}

/* ---------- API ---------- */
esp_err_t dsp_custom_init(void) {
    if (s_lock) return ESP_OK;
    s_lock = xSemaphoreCreateMutex();
    if (!s_lock) return ESP_ERR_NO_MEM;

    if (!nvs_load()) {
        memset(&s_store, 0, sizeof(s_store));
        nvs_save();
        ESP_LOGI(TAG, "no custom controls in NVS (empty)");
    }

    ESP_LOGI(TAG, "loaded %u custom control(s)", s_store.count);
    for (int i = 0; i < s_store.count; i++) {
        const dsp_custom_ctrl_t *c = &s_store.ctrls[i];
        ESP_LOGI(TAG, "  [%d] %-12s type=%d addr=0x%04X value=%ld",
                 i, c->label, c->type, c->addr, (long)c->value);
        write_dsp(c->addr, c->value);
    }
    return ESP_OK;
}

uint8_t dsp_custom_count(void) {
    if (!s_lock) return 0;
    return s_store.count;
}

bool dsp_custom_get(uint8_t idx, dsp_custom_ctrl_t *out) {
    if (!s_lock || !out) return false;
    if (idx >= s_store.count) return false;
    *out = s_store.ctrls[idx];
    return true;
}

esp_err_t dsp_custom_add(const dsp_custom_ctrl_t *ctrl, uint8_t *out_idx) {
    if (!s_lock) return ESP_ERR_INVALID_STATE;
    if (!ctrl || !ctrl_validate(ctrl)) return ESP_ERR_INVALID_ARG;

    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_store.count >= DSP_CUSTOM_MAX) {
        xSemaphoreGive(s_lock);
        return ESP_ERR_NO_MEM;
    }
    uint8_t idx = s_store.count;
    s_store.ctrls[idx] = *ctrl;
    reset_value_to_default(&s_store.ctrls[idx]);
    s_store.count++;
    nvs_save();
    xSemaphoreGive(s_lock);

    if (out_idx) *out_idx = idx;
    write_dsp(s_store.ctrls[idx].addr, s_store.ctrls[idx].value);
    return ESP_OK;
}

esp_err_t dsp_custom_update(uint8_t idx, const dsp_custom_ctrl_t *ctrl) {
    if (!s_lock) return ESP_ERR_INVALID_STATE;
    if (!ctrl || !ctrl_validate(ctrl)) return ESP_ERR_INVALID_ARG;

    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (idx >= s_store.count) {
        xSemaphoreGive(s_lock);
        return ESP_ERR_INVALID_ARG;
    }
    s_store.ctrls[idx] = *ctrl;
    reset_value_to_default(&s_store.ctrls[idx]);
    nvs_save();
    xSemaphoreGive(s_lock);

    write_dsp(s_store.ctrls[idx].addr, s_store.ctrls[idx].value);
    return ESP_OK;
}

esp_err_t dsp_custom_remove(uint8_t idx) {
    if (!s_lock) return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (idx >= s_store.count) {
        xSemaphoreGive(s_lock);
        return ESP_ERR_INVALID_ARG;
    }
    for (int i = idx; i < s_store.count - 1; i++) {
        s_store.ctrls[i] = s_store.ctrls[i + 1];
    }
    s_store.count--;
    nvs_save();
    xSemaphoreGive(s_lock);
    return ESP_OK;
}

esp_err_t dsp_custom_set_value(uint8_t idx, int32_t value) {
    if (!s_lock) return ESP_ERR_INVALID_STATE;

    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (idx >= s_store.count) {
        xSemaphoreGive(s_lock);
        return ESP_ERR_INVALID_ARG;
    }
    int32_t clamped = clamp_value(&s_store.ctrls[idx], value);
    s_store.ctrls[idx].value = clamped;
    uint16_t addr = s_store.ctrls[idx].addr;
    nvs_save();
    xSemaphoreGive(s_lock);

    return write_dsp(addr, clamped);
}