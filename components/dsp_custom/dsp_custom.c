#include "dsp_custom.h"
#include "dsp_bridge.h"
#include "esp_log.h"
#include "nvs.h"
#include <string.h>
#include <math.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#ifndef M_PI
#define M_PI 3.14159265358979323846f
#endif

#define TAG "dsp_custom"
#define NVS_NS           "dspcfg"
#define NVS_KEY_CUSTOM   "custom"
#define NVS_KEY_SRATE    "sample_rate"
#define DEFAULT_SRATE    48000

typedef struct {
    uint8_t           count;
    dsp_custom_ctrl_t ctrls[DSP_CUSTOM_MAX];
} custom_store_t;

static custom_store_t    s_store;
static SemaphoreHandle_t s_lock = NULL;
static int32_t           s_sample_rate = DEFAULT_SRATE;

/* ---------- NVS ---------- */
static bool nvs_load_custom(void) {
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) return false;
    size_t sz = sizeof(s_store);
    esp_err_t r = nvs_get_blob(h, NVS_KEY_CUSTOM, &s_store, &sz);
    nvs_close(h);
    return r == ESP_OK && sz == sizeof(s_store);
}
static void nvs_save_custom(void) {
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_blob(h, NVS_KEY_CUSTOM, &s_store, sizeof(s_store));
    nvs_commit(h);
    nvs_close(h);
}
static void nvs_load_srate(void) {
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) return;
    int32_t r = 0;
    if (nvs_get_i32(h, NVS_KEY_SRATE, &r) == ESP_OK && r >= 8000 && r <= 192000) {
        s_sample_rate = r;
    }
    nvs_close(h);
}
static void nvs_save_srate(void) {
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_i32(h, NVS_KEY_SRATE, s_sample_rate);
    nvs_commit(h);
    nvs_close(h);
}

/* ---------- упаковка 8.24 ---------- */
static int32_t to_s8_24(float v) {
    return (int32_t)roundf(v * 16777216.0f);
}
static void put_be32(uint8_t *p, int32_t v) {
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

/* ---------- низкоуровневая запись одного значения ---------- */
static esp_err_t write_value(uint16_t addr, float value,
                             uint8_t format, uint8_t write_mode) {
    if (addr == 0xFFFF) return ESP_ERR_NOT_SUPPORTED;

    int32_t raw = (format == DSP_CUSTOM_FMT_S8_24)
                  ? to_s8_24(value)
                  : (int32_t)roundf(value);

    uint8_t buf[4];
    put_be32(buf, raw);

    esp_err_t r;
    if (write_mode == DSP_CUSTOM_SAFELOAD) {
        r = adau1467_safeload(addr, 1, buf);
    } else {
        r = adau1467_write(addr, 4, buf);
    }
    if (r == ESP_OK) {
        ESP_LOGI(TAG, "write 0x%04X = %ld (%s%s) OK",
                 addr, (long)raw,
                 format == DSP_CUSTOM_FMT_S8_24 ? "8.24" : "BE",
                 write_mode == DSP_CUSTOM_SAFELOAD ? ",safeload" : "");
    } else {
        ESP_LOGE(TAG, "write 0x%04X = %ld FAILED: %s",
                 addr, (long)raw, esp_err_to_name(r));
    }
    return r;
}

/* ---------- запись двух значений (пара 8.24 через safeload) ---------- */
static esp_err_t write_dual(uint16_t addr, float v1, float v2) {
    if (addr == 0xFFFF) return ESP_ERR_NOT_SUPPORTED;
    uint8_t buf[8];
    put_be32(buf + 0, to_s8_24(v1));
    put_be32(buf + 4, to_s8_24(v2));
    esp_err_t r = adau1467_safeload(addr, 2, buf);
    if (r == ESP_OK) {
        ESP_LOGI(TAG, "write 0x%04X = [%.4f, %.4f] (8.24×2, safeload) OK",
                 addr, (double)v1, (double)v2);
    } else {
        ESP_LOGE(TAG, "write dual 0x%04X FAILED: %s",
                 addr, esp_err_to_name(r));
    }
    return r;
}

/* ---------- Loudness L&H: 9 слов, 2 safeload ---------- */
static esp_err_t write_loudness(const dsp_custom_ctrl_t *c) {
    if (c->addr == 0xFFFF) return ESP_ERR_NOT_SUPPORTED;

    float fs = (float)s_sample_rate;
    float x_hi  = expf(-2.0f * M_PI * c->hp_freq / fs);
    float x_low = expf(-2.0f * M_PI * c->lp_freq / fs);

    float a1_hi = x_hi,  b1_hi = -x_hi, b0_hi = x_hi;
    float a1_low = x_low, b1_low = 0.0f, b0_low = 1.0f - x_low;

    float level_low = 0.5f + 2.0f * (c->bass_pct   / 100.0f);
    float level_hi  = 0.5f + 2.0f * (c->treble_pct / 100.0f);

    int slew = (int)roundf(c->slew_rate);
    if (slew < 1) slew = 1;
    if (slew > 23) slew = 23;
    uint32_t step_raw = 1u << (24 - slew);

    uint8_t buf1[20];  /* BASE+0..4: a1_hi, b1_hi, b0_hi, a1_low, b1_low */
    uint8_t buf2[16];  /* BASE+5..8: b0_low, level_low, level_hi, step */

    put_be32(buf1 +  0, to_s8_24(a1_hi));
    put_be32(buf1 +  4, to_s8_24(b1_hi));
    put_be32(buf1 +  8, to_s8_24(b0_hi));
    put_be32(buf1 + 12, to_s8_24(a1_low));
    put_be32(buf1 + 16, to_s8_24(b1_low));

    put_be32(buf2 +  0, to_s8_24(b0_low));
    put_be32(buf2 +  4, to_s8_24(level_low));
    put_be32(buf2 +  8, to_s8_24(level_hi));
    put_be32(buf2 + 12, (int32_t)step_raw);

    esp_err_t r1 = adau1467_safeload(c->addr,     5, buf1);
    esp_err_t r2 = adau1467_safeload(c->addr + 5, 4, buf2);
    if (r1 == ESP_OK && r2 == ESP_OK) {
        ESP_LOGI(TAG, "Loudness 0x%04X: Bass=%.0f%% Treb=%.0f%% LP=%.0fHz HP=%.0fHz Slew=%d",
                 c->addr, (double)c->bass_pct, (double)c->treble_pct,
                 (double)c->lp_freq, (double)c->hp_freq, slew);
    } else {
        ESP_LOGE(TAG, "Loudness write FAILED: r1=%s r2=%s",
                 esp_err_to_name(r1), esp_err_to_name(r2));
    }
    return (r1 != ESP_OK) ? r1 : r2;
}

/* ---------- валидация ---------- */
static void clamp_loudness(dsp_custom_ctrl_t *c) {
    if (c->bass_pct   < 0)    c->bass_pct   = 0;
    if (c->bass_pct   > 100)  c->bass_pct   = 100;
    if (c->treble_pct < 0)    c->treble_pct = 0;
    if (c->treble_pct > 100)  c->treble_pct = 100;
    if (c->lp_freq    < 0)    c->lp_freq    = 0;
    if (c->lp_freq    > 60)   c->lp_freq    = 60;
    if (c->hp_freq    < 7000) c->hp_freq    = 7000;
    if (c->hp_freq    > 20000) c->hp_freq   = 20000;
    if (c->slew_rate  < 1)    c->slew_rate  = 1;
    if (c->slew_rate  > 23)   c->slew_rate  = 23;
}

static void reset_value_to_default(dsp_custom_ctrl_t *c) {
    if (c->block_type == DSP_CUSTOM_BLOCK_LOUDNESS_LH) {
        c->bass_pct   = 0;
        c->treble_pct = 0;
        c->lp_freq    = 0;
        c->hp_freq    = 7000;
        c->slew_rate  = 1;
        return;
    }
    switch (c->type) {
    case DSP_CUSTOM_TYPE_TOGGLE:
        c->value = 0.0f;
        c->min = 0.0f; c->max = 1.0f; c->step = 1.0f;
        break;
    case DSP_CUSTOM_TYPE_RANGE:
        c->value = c->min;
        if (c->step <= 0.0f) c->step = 1.0f;
        break;
    case DSP_CUSTOM_TYPE_SELECT:
        c->value  = (c->count > 0) ? c->sel_vals[0] : 0.0f;
        c->value2 = (c->count > 1) ? c->sel_vals[1] : 0.0f;
        break;
    }
}

static float clamp_value(const dsp_custom_ctrl_t *c, float v) {
    if (c->type == DSP_CUSTOM_TYPE_TOGGLE) return (v != 0.0f) ? 1.0f : 0.0f;
    if (c->type == DSP_CUSTOM_TYPE_RANGE) {
        if (v < c->min) v = c->min;
        if (v > c->max) v = c->max;
        return v;
    }
    for (int i = 0; i < c->count; i++) {
        if (c->sel_vals[i] == v) return v;
    }
    return (c->count > 0) ? c->sel_vals[0] : 0.0f;
}

/* ---------- запись всего контрола (для init / add / update) ---------- */
static esp_err_t write_ctrl(const dsp_custom_ctrl_t *c) {
    if (c->block_type == DSP_CUSTOM_BLOCK_LOUDNESS_LH) {
        return write_loudness(c);
    }
    if (c->format == DSP_CUSTOM_FMT_S8_24_X2) {
        return write_dual(c->addr, c->value, c->value2);
    }

    /* Invert для Toggle: в NVS храним логическое (0=OFF, 1=ON),
     * в DSP пишем инвертированное. Применяем только к Toggle (type 0);
     * для Range/Select поле invert игнорируется. */
    float val = c->value;
    if (c->invert && c->type == DSP_CUSTOM_TYPE_TOGGLE) {
        val = (val != 0.0f) ? 0.0f : 1.0f;
    }
    return write_value(c->addr, val, c->format, c->write_mode);
}

/* ---------- API ---------- */
esp_err_t dsp_custom_init(void) {
    if (s_lock) return ESP_OK;
    s_lock = xSemaphoreCreateMutex();
    if (!s_lock) return ESP_ERR_NO_MEM;

    nvs_load_srate();
    ESP_LOGI(TAG, "sample_rate = %ld Hz", (long)s_sample_rate);

    if (!nvs_load_custom()) {
        memset(&s_store, 0, sizeof(s_store));
        nvs_save_custom();
        ESP_LOGI(TAG, "no custom controls in NVS (empty)");
    }

    ESP_LOGI(TAG, "loaded %u custom control(s)", s_store.count);
    for (int i = 0; i < s_store.count; i++) {
        const dsp_custom_ctrl_t *c = &s_store.ctrls[i];
        ESP_LOGI(TAG, "  [%d] %-12s blk=%d addr=0x%04X",
                 i, c->label, c->block_type, c->addr);
        write_ctrl(c);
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
    if (!ctrl || ctrl->label[0] == 0) return ESP_ERR_INVALID_ARG;

    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_store.count >= DSP_CUSTOM_MAX) {
        xSemaphoreGive(s_lock);
        return ESP_ERR_NO_MEM;
    }
    uint8_t idx = s_store.count;
        s_store.ctrls[idx] = *ctrl;
    if (s_store.ctrls[idx].block_type == DSP_CUSTOM_BLOCK_LOUDNESS_LH) {
        clamp_loudness(&s_store.ctrls[idx]);
    }
    if (s_store.ctrls[idx].type != DSP_CUSTOM_TYPE_TOGGLE) {
        s_store.ctrls[idx].invert = 0;    /* invert только для Toggle */
    }
    reset_value_to_default(&s_store.ctrls[idx]);
    s_store.count++;
    nvs_save_custom();
    xSemaphoreGive(s_lock);

    if (out_idx) *out_idx = idx;
    write_ctrl(&s_store.ctrls[idx]);
    return ESP_OK;
}

esp_err_t dsp_custom_update(uint8_t idx, const dsp_custom_ctrl_t *ctrl) {
    if (!s_lock) return ESP_ERR_INVALID_STATE;
    if (!ctrl || ctrl->label[0] == 0) return ESP_ERR_INVALID_ARG;

    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (idx >= s_store.count) {
        xSemaphoreGive(s_lock);
        return ESP_ERR_INVALID_ARG;
    }
        s_store.ctrls[idx] = *ctrl;
    if (s_store.ctrls[idx].block_type == DSP_CUSTOM_BLOCK_LOUDNESS_LH) {
        clamp_loudness(&s_store.ctrls[idx]);
    }
    if (s_store.ctrls[idx].type != DSP_CUSTOM_TYPE_TOGGLE) {
        s_store.ctrls[idx].invert = 0;
    }
    reset_value_to_default(&s_store.ctrls[idx]);
    nvs_save_custom();
    xSemaphoreGive(s_lock);

    write_ctrl(&s_store.ctrls[idx]);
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
    nvs_save_custom();
    xSemaphoreGive(s_lock);
    return ESP_OK;
}

esp_err_t dsp_custom_set_value(uint8_t idx, float value) {
    if (!s_lock) return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (idx >= s_store.count) { xSemaphoreGive(s_lock); return ESP_ERR_INVALID_ARG; }
    dsp_custom_ctrl_t *c = &s_store.ctrls[idx];

    if (c->block_type == DSP_CUSTOM_BLOCK_LOUDNESS_LH) {
        xSemaphoreGive(s_lock);
        return ESP_ERR_INVALID_ARG;   /* используйте set_loudness */
    }
    float clamped = clamp_value(c, value);
    c->value = clamped;
    dsp_custom_ctrl_t snap = *c;
    nvs_save_custom();
    xSemaphoreGive(s_lock);

    return write_ctrl(&snap);
}

esp_err_t dsp_custom_set_dual(uint8_t idx, float v1, float v2) {
    if (!s_lock) return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (idx >= s_store.count) { xSemaphoreGive(s_lock); return ESP_ERR_INVALID_ARG; }
    dsp_custom_ctrl_t *c = &s_store.ctrls[idx];
    c->value  = v1;
    c->value2 = v2;
    dsp_custom_ctrl_t snap = *c;
    nvs_save_custom();
    xSemaphoreGive(s_lock);

    return write_ctrl(&snap);
}

esp_err_t dsp_custom_set_loudness(uint8_t idx,
                                  float bass_pct, float treble_pct,
                                  float lp_freq, float hp_freq,
                                  float slew_rate) {
    if (!s_lock) return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (idx >= s_store.count) { xSemaphoreGive(s_lock); return ESP_ERR_INVALID_ARG; }
    dsp_custom_ctrl_t *c = &s_store.ctrls[idx];
    if (c->block_type != DSP_CUSTOM_BLOCK_LOUDNESS_LH) {
        xSemaphoreGive(s_lock);
        return ESP_ERR_INVALID_ARG;
    }
    c->bass_pct   = bass_pct;
    c->treble_pct = treble_pct;
    c->lp_freq    = lp_freq;
    c->hp_freq    = hp_freq;
    c->slew_rate  = slew_rate;
    clamp_loudness(c);
    dsp_custom_ctrl_t snap = *c;
    nvs_save_custom();
    xSemaphoreGive(s_lock);

    return write_loudness(&snap);
}

int32_t dsp_custom_get_sample_rate(void) {
    return s_sample_rate;
}

esp_err_t dsp_custom_set_sample_rate(int32_t rate) {
    if (rate < 8000 || rate > 192000) return ESP_ERR_INVALID_ARG;
    s_sample_rate = rate;
    nvs_save_srate();
    ESP_LOGI(TAG, "sample_rate set to %ld Hz", (long)rate);

    /* Перезаписать все Loudness-контролы с новым sample rate */
    if (s_lock) {
        for (int i = 0; i < s_store.count; i++) {
            if (s_store.ctrls[i].block_type == DSP_CUSTOM_BLOCK_LOUDNESS_LH) {
                write_loudness(&s_store.ctrls[i]);
            }
        }
    }
    return ESP_OK;
}