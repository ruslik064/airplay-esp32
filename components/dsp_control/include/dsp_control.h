#pragma once
#include <stdint.h>
#include <stdbool.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* «Не сконфигурирован». Используется в dsp_param_t.addr. */
#define DSP_ADDR_UNSET  0xFFFF

/* Один DSP-параметр = DC-вход в SigmaStudio.
 *   addr       — адрес параметра (0xFFFF = не сконфигурирован)
 *   count      — количество вариантов (0 = не сконфигурирован)
 *   min        — минимальное значение, которое получает DSP
 *   label_min  — минимальное значение, которое видит пользователь
 *
 * Примеры:
 *   source:  addr=0x422D, count=4, min=0, label_min=0   → UI 0..3, DSP 0..3
 *   bass:    addr=0x4227, count=5, min=1, label_min=-2  → UI -2..+2, DSP 1..5
 *   boost:   addr=0x____, count=2, min=0, label_min=0   → UI 0..1, DSP 0..1
 */
typedef struct {
    uint16_t addr;
    uint8_t  count;
    int8_t   min;
    int8_t   label_min;
} dsp_param_t;

typedef struct {
    dsp_param_t source;
    dsp_param_t bass;
    dsp_param_t treble;
    dsp_param_t boost;
    dsp_param_t loudness;
    dsp_param_t mute;
} dsp_map_t;

typedef struct {
    int32_t source;
    int32_t bass;
    int32_t treble;
    int32_t boost;
    int32_t loudness;
    int32_t mute;
} dsp_values_t;

/* === Inline helpers === */
static inline bool dsp_param_configured(const dsp_param_t *p) {
    return p->addr != DSP_ADDR_UNSET && p->count > 0;
}
static inline int32_t dsp_param_label_max(const dsp_param_t *p) {
    return (int32_t)p->label_min + (int32_t)p->count - 1;
}
static inline int32_t dsp_param_label_to_dsp(const dsp_param_t *p, int32_t label) {
    return label - p->label_min + p->min;
}
static inline int32_t dsp_param_dsp_to_label(const dsp_param_t *p, int32_t dsp) {
    return dsp - p->min + p->label_min;
}

/* === API === */
esp_err_t    dsp_control_init(void);
dsp_map_t    dsp_control_get_map(void);
dsp_values_t dsp_control_get_values(void);
esp_err_t    dsp_control_set_map(const dsp_map_t *map);
esp_err_t    dsp_control_reset_map(void);

/* Сеттеры принимают DSP-значение (то, что реально пойдёт в DSP).
 * Возвращают ESP_ERR_NOT_SUPPORTED, если параметр не сконфигурирован. */
esp_err_t dsp_control_set_source(int32_t value);
esp_err_t dsp_control_set_bass(int32_t value);
esp_err_t dsp_control_set_treble(int32_t value);
esp_err_t dsp_control_set_boost(int32_t value);
esp_err_t dsp_control_set_loudness(int32_t value);
esp_err_t dsp_control_set_mute(int32_t value);

#ifdef __cplusplus
}
#endif