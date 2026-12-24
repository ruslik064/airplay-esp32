#pragma once
#include <stdint.h>
#include <stdbool.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define DSP_CUSTOM_MAX          12
#define DSP_CUSTOM_LABEL_LEN    20
#define DSP_CUSTOM_MAX_OPTIONS  6

/* === Типы контролов === */
typedef enum {
    DSP_CUSTOM_TYPE_TOGGLE = 0,
    DSP_CUSTOM_TYPE_RANGE  = 1,
    DSP_CUSTOM_TYPE_SELECT = 2,
} dsp_custom_type_t;

/* === Тип блока SigmaStudio (UX-пресет) === */
typedef enum {
    DSP_CUSTOM_BLOCK_DC_INPUT     = 0,
    DSP_CUSTOM_BLOCK_GAIN         = 1,
    DSP_CUSTOM_BLOCK_DELAY        = 2,
    DSP_CUSTOM_BLOCK_LOUDNESS_LH  = 3,
    DSP_CUSTOM_BLOCK_CUSTOM       = 4,
} dsp_custom_block_t;

/* === Формат записи значения в DSP === */
typedef enum {
    DSP_CUSTOM_FMT_BE_INT   = 0,  /* int32 big-endian */
    DSP_CUSTOM_FMT_S8_24    = 1,  /* signed 8.24 (linear × 2^24), BE */
    DSP_CUSTOM_FMT_S8_24_X2 = 2,  /* 2 × 8.24 (пара), safeload */
} dsp_custom_format_t;

/* === Способ записи === */
typedef enum {
    DSP_CUSTOM_WRITE    = 0,  /* adau1467_write */
    DSP_CUSTOM_SAFELOAD = 1,  /* adau1467_safeload */
} dsp_custom_write_mode_t;

/* === UI-единицы (для отображения/ввода в web) === */
typedef enum {
    DSP_CUSTOM_UNIT_INT = 0,
    DSP_CUSTOM_UNIT_DB  = 1,
    DSP_CUSTOM_UNIT_MS  = 2,
    DSP_CUSTOM_UNIT_PCT = 3,
} dsp_custom_ui_unit_t;

typedef struct {
    char     label[DSP_CUSTOM_LABEL_LEN];
    uint8_t  block_type;                     /* dsp_custom_block_t */
    uint8_t  type;                           /* dsp_custom_type_t */
    uint16_t addr;                           /* адрес (BASE для Loudness) */
    uint8_t  format;                         /* dsp_custom_format_t */
    uint8_t  write_mode;                     /* dsp_custom_write_mode_t */
    uint8_t  ui_unit;                        /* dsp_custom_ui_unit_t */
    uint8_t  count;                          /* 1 = single, 2 = dual */
    uint8_t  invert;                         /* 1 = для Toggle писать в DSP 1-value (0↔1) */
    
    float    value;                          /* DSP-единицы */
    float    value2;                         /* для dual */
    float    min, max, step;                 /* DSP-единицы */
    float    min2, max2, step2;              /* для dual */

    /* Loudness L&H (5 params, block_type = LOUDNESS_LH) */
    float    bass_pct;                       /* 0..100 */
    float    treble_pct;                     /* 0..100 */
    float    lp_freq;                        /* 0..60 Hz */
    float    hp_freq;                        /* 7000..20000 Hz */
    float    slew_rate;                      /* 1..23 */

    /* Select */
    float    sel_vals[DSP_CUSTOM_MAX_OPTIONS];
    char     sel_labels[DSP_CUSTOM_MAX_OPTIONS][DSP_CUSTOM_LABEL_LEN];
} dsp_custom_ctrl_t;

esp_err_t dsp_custom_init(void);
uint8_t   dsp_custom_count(void);
bool      dsp_custom_get(uint8_t idx, dsp_custom_ctrl_t *out);
esp_err_t dsp_custom_add(const dsp_custom_ctrl_t *ctrl, uint8_t *out_idx);
esp_err_t dsp_custom_update(uint8_t idx, const dsp_custom_ctrl_t *ctrl);
esp_err_t dsp_custom_remove(uint8_t idx);

/* Single-значение (Toggle / Range / Select / Gain / Delay / Custom-single) */
esp_err_t dsp_custom_set_value(uint8_t idx, float value);

/* Dual (Custom-dual) */
esp_err_t dsp_custom_set_dual(uint8_t idx, float v1, float v2);

/* Loudness L&H — 5 параметров, пересчёт 9 слов + 2 safeload */
esp_err_t dsp_custom_set_loudness(uint8_t idx,
                                  float bass_pct, float treble_pct,
                                  float lp_freq, float hp_freq,
                                  float slew_rate);

/* Sample rate — глобально для проекта (нужно для Loudness и ms↔samples) */
int32_t   dsp_custom_get_sample_rate(void);
esp_err_t dsp_custom_set_sample_rate(int32_t rate);

#ifdef __cplusplus
}
#endif