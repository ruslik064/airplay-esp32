#include "dsp_control.h"
#include "dsp_bridge.h"
#include "esp_log.h"
#include "nvs.h"
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#define TAG "dsp_ctl"
#define NVS_NS        "dspcfg"
#define NVS_KEY_MAP   "map"
#define NVS_KEY_VALS  "vals"

static dsp_map_t    s_map;
static dsp_values_t s_vals;
static SemaphoreHandle_t s_lock;

/* Флаг: source был изменён вручную (persist=true) с прошлого consume.
 * Сбрасывается dsp_control_consume_manual_source_change(). */
static bool s_manual_source_change = false;

/* ---------- defaults: всё unconfigured ---------- */
static void map_defaults(dsp_map_t *m) {
    memset(m, 0, sizeof(*m));
    m->source.addr          = DSP_ADDR_UNSET;
    m->source.count         = 0;
    m->source.airplay_index = -1;
    m->bass.addr            = DSP_ADDR_UNSET;
    m->treble.addr       = DSP_ADDR_UNSET;
    m->boost.addr        = DSP_ADDR_UNSET;
    m->loudness.addr     = DSP_ADDR_UNSET;
    m->mute.addr         = DSP_ADDR_UNSET;
}


static void vals_defaults(dsp_values_t *v) {
    memset(v, 0, sizeof(*v));
}

/* ---------- NVS ---------- */
static bool nvs_load_blob(const char *key, void *out, size_t sz) {
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) return false;
    size_t actual = sz;
    esp_err_t r = nvs_get_blob(h, key, out, &actual);
    nvs_close(h);
    return r == ESP_OK && actual == sz;
}
static void nvs_save_blob(const char *key, const void *in, size_t sz) {
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_blob(h, key, in, sz);
    nvs_commit(h);
    nvs_close(h);
}
/* ---------- Инверсия для toggle ---------- */
/* Применяется только если count==2 && min==0 (toggle). Для range (bass,
 * treble) invert игнорируется — там значение 0..4 может случайно совпасть
 * с 0/1, и инверсия испортит звук. */
static inline int32_t toggle_apply_invert(const dsp_param_t *p, int32_t v) {
    if (p->invert && p->count == 2 && p->min == 0) {
        if (v == 0) return 1;
        if (v == 1) return 0;
    }
    return v;
}


/* ---------- SPI ---------- */
static esp_err_t write_param(uint16_t addr, int32_t value) {
    if (addr == DSP_ADDR_UNSET) return ESP_ERR_NOT_SUPPORTED;
    uint8_t buf[4] = {
        (uint8_t)(value >> 24), (uint8_t)(value >> 16),
        (uint8_t)(value >> 8),  (uint8_t)(value),
    };
        esp_err_t r = adau1467_write(addr, 4, buf);
    if (r == ESP_OK) {
        ESP_LOGI(TAG, "write 0x%04X = %ld  OK", addr, (long)value);
    } else {
        ESP_LOGE(TAG, "write 0x%04X = %ld FAILED: %s",
                 addr, (long)value, esp_err_to_name(r));
    }
    return r;
}

static void apply_all(void) {
    if (dsp_enum_configured(&s_map.source) &&
        s_vals.source >= 0 && s_vals.source < s_map.source.count) {
        write_param(s_map.source.addr, s_map.source.values[s_vals.source]);
    }
    write_param(s_map.bass.addr,     s_vals.bass);
    write_param(s_map.treble.addr,   s_vals.treble);
    write_param(s_map.boost.addr,    toggle_apply_invert(&s_map.boost,    s_vals.boost));
    write_param(s_map.loudness.addr, toggle_apply_invert(&s_map.loudness, s_vals.loudness));
    write_param(s_map.mute.addr,     toggle_apply_invert(&s_map.mute,     s_vals.mute));
}

static void clamp_to_map(dsp_values_t *v, const dsp_map_t *m) {
    if (!dsp_enum_configured(&m->source)) {
        v->source = 0;
    } else if (v->source < 0 || v->source >= (int32_t)m->source.count) {
        v->source = 0;
    }
    #define CLAMP(field) do { \
        const dsp_param_t *_p = &m->field; \
        if (!dsp_param_configured(_p)) v->field = 0; \
        else if (v->field < _p->min || v->field > _p->min + _p->count - 1) \
            v->field = _p->min; \
    } while (0)
    CLAMP(bass); CLAMP(treble); CLAMP(boost); CLAMP(loudness); CLAMP(mute);
    #undef CLAMP
}

/* ---------- API ---------- */
esp_err_t dsp_control_init(void) {
    if (s_lock) return ESP_OK;
    s_lock = xSemaphoreCreateMutex();
    if (!s_lock) return ESP_ERR_NO_MEM;

    if (!nvs_load_blob(NVS_KEY_MAP, &s_map, sizeof(s_map))) {
        ESP_LOGI(TAG, "no map in NVS — all params unconfigured");
        map_defaults(&s_map);
        nvs_save_blob(NVS_KEY_MAP, &s_map, sizeof(s_map));
    }
    if (!nvs_load_blob(NVS_KEY_VALS, &s_vals, sizeof(s_vals))) {
        vals_defaults(&s_vals);
        nvs_save_blob(NVS_KEY_VALS, &s_vals, sizeof(s_vals));
    }
    clamp_to_map(&s_vals, &s_map);

        /* Валидация airplay_index: если вне диапазона — сбрасываем */
    if (s_map.source.airplay_index >= (int8_t)s_map.source.count) {
        s_map.source.airplay_index = -1;
    }

    /* Invert имеет смысл только для toggle (count==2 && min==0).
     * Для bass/treble — принудительно 0 (если кто-то записал через API). */
    if (s_map.bass.count != 2 || s_map.bass.min != 0) {
        s_map.bass.invert = 0;
    }
    if (s_map.treble.count != 2 || s_map.treble.min != 0) {
        s_map.treble.invert = 0;
    }

    if (dsp_enum_configured(&s_map.source)) {
        ESP_LOGI(TAG, "source addr=0x%04X count=%u cur=%ld",
                 s_map.source.addr, s_map.source.count, (long)s_vals.source);
        for (int i = 0; i < s_map.source.count; i++) {
            ESP_LOGI(TAG, "  [%d] %-16s -> %ld",
                     i, s_map.source.labels[i], (long)s_map.source.values[i]);
        }
    } else {
        ESP_LOGI(TAG, "source addr=0xFFFF (not configured)");
    }

    #define LOGP(name, p) \
        ESP_LOGI(TAG, "%-8s addr=0x%04X count=%u min=%d label=[%d..%d]%s", \
            name, (p)->addr, (p)->count, (p)->min, \
            (p)->label_min, (int)dsp_param_label_max(p), \
            dsp_param_configured(p) ? "" : "  (not configured)")
    LOGP("bass",     &s_map.bass);
    LOGP("treble",   &s_map.treble);
    LOGP("boost",    &s_map.boost);
    LOGP("loudness", &s_map.loudness);
    LOGP("mute",     &s_map.mute);
    #undef LOGP

    apply_all();
    return ESP_OK;
}

dsp_map_t dsp_control_get_map(void) {
    dsp_map_t m;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    m = s_map;
    xSemaphoreGive(s_lock);
    return m;
}

dsp_values_t dsp_control_get_values(void) {
    dsp_values_t v;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    v = s_vals;
    xSemaphoreGive(s_lock);
    return v;
}

esp_err_t dsp_control_set_map(const dsp_map_t *map) {
    if (!map) return ESP_ERR_INVALID_ARG;
    if (!s_lock) return ESP_ERR_INVALID_STATE;

            xSemaphoreTake(s_lock, portMAX_DELAY);
    s_map = *map;
    if (s_map.source.airplay_index >= (int8_t)s_map.source.count) {
        s_map.source.airplay_index = -1;
    }
    if (s_map.bass.count != 2 || s_map.bass.min != 0) {
        s_map.bass.invert = 0;
    }
    if (s_map.treble.count != 2 || s_map.treble.min != 0) {
        s_map.treble.invert = 0;
    }
    clamp_to_map(&s_vals, &s_map);
    nvs_save_blob(NVS_KEY_MAP,  &s_map,  sizeof(s_map));
    nvs_save_blob(NVS_KEY_VALS, &s_vals, sizeof(s_vals));
    xSemaphoreGive(s_lock);

    apply_all();
    return ESP_OK;
}

esp_err_t dsp_control_reset_map(void) {
    if (!s_lock) return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    map_defaults(&s_map);
    vals_defaults(&s_vals);
    nvs_save_blob(NVS_KEY_MAP,  &s_map,  sizeof(s_map));
    nvs_save_blob(NVS_KEY_VALS, &s_vals, sizeof(s_vals));
    xSemaphoreGive(s_lock);
    return ESP_OK;
}

/* Универсальный сеттер (DSP-значение) */
static esp_err_t set_one(int32_t *dst, int32_t value, const dsp_param_t *p) {
    if (!s_lock) return ESP_ERR_INVALID_STATE;
    if (!dsp_param_configured(p)) return ESP_ERR_NOT_SUPPORTED;
    if (value < p->min || value > p->min + p->count - 1) {
        return ESP_ERR_INVALID_ARG;
    }

    /* В NVS/state храним логическое значение, в DSP — инвертированное
     * (если p->invert). */
    int32_t dsp_val = toggle_apply_invert(p, value);

    esp_err_t r = write_param(p->addr, dsp_val);
    if (r != ESP_OK) {
        return r;
    }

    xSemaphoreTake(s_lock, portMAX_DELAY);
    *dst = value;                     /* логическое — для UI */
    nvs_save_blob(NVS_KEY_VALS, &s_vals, sizeof(s_vals));
    xSemaphoreGive(s_lock);
    return ESP_OK;
}

esp_err_t dsp_control_set_source_ex(int32_t idx, bool persist) {
    if (!s_lock) return ESP_ERR_INVALID_STATE;
    if (!dsp_enum_configured(&s_map.source)) return ESP_ERR_NOT_SUPPORTED;
    if (idx < 0 || idx >= (int32_t)s_map.source.count) return ESP_ERR_INVALID_ARG;

    int32_t dsp_val = s_map.source.values[idx];
    esp_err_t r = write_param(s_map.source.addr, dsp_val);
    if (r != ESP_OK) return r;

    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_vals.source = idx;
    if (persist) {
        nvs_save_blob(NVS_KEY_VALS, &s_vals, sizeof(s_vals));
        s_manual_source_change = true;
    }
    xSemaphoreGive(s_lock);
    return ESP_OK;
}

esp_err_t dsp_control_set_source(int32_t idx) {
    return dsp_control_set_source_ex(idx, true);
}

bool dsp_control_consume_manual_source_change(void) {
    if (!s_lock) return false;
    bool v;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    v = s_manual_source_change;
    s_manual_source_change = false;
    xSemaphoreGive(s_lock);
    return v;
}


esp_err_t dsp_control_set_bass(int32_t v)     { return set_one(&s_vals.bass,     v, &s_map.bass);     }
esp_err_t dsp_control_set_treble(int32_t v)   { return set_one(&s_vals.treble,   v, &s_map.treble);   }
esp_err_t dsp_control_set_boost(int32_t v)    { return set_one(&s_vals.boost,    v, &s_map.boost);    }
esp_err_t dsp_control_set_loudness(int32_t v) { return set_one(&s_vals.loudness, v, &s_map.loudness); }
esp_err_t dsp_control_set_mute(int32_t v)     { return set_one(&s_vals.mute,     v, &s_map.mute);     }