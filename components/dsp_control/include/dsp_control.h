#pragma once
#include <stdint.h>
#include <stdbool.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define DSP_ADDR_UNSET      0xFFFF
#define DSP_ENUM_MAX_VALUES 8
#define DSP_ENUM_LABEL_LEN  16

/* Range-параметр: bass, treble, boost, loudness, mute */
typedef struct {
    uint16_t addr;
    uint8_t  count;
    int8_t   min;
    int8_t   label_min;
    uint8_t  invert;      /* 1 = инвертировать значение при записи в DSP (0↔1).
                           * Имеет смысл только для toggle-параметров
                           * (count==2 && min==0). Для range игнорируется. */
} dsp_param_t;

/* Enum-параметр: source — список (label, dsp_value) с произвольными индексами */
typedef struct {
    uint16_t addr;                                 /* 0xFFFF = unconfigured */
    uint8_t  count;                                /* 0..8 */
    int32_t  values[DSP_ENUM_MAX_VALUES];          /* что писать в DSP */
    char     labels[DSP_ENUM_MAX_VALUES][DSP_ENUM_LABEL_LEN];
    int8_t   airplay_index;                        /* -1 = не назначен; 0..count-1 */
} dsp_enum_param_t;

typedef struct {
    dsp_enum_param_t source;                       /* было dsp_param_t */
    dsp_param_t      bass;
    dsp_param_t      treble;
    dsp_param_t      boost;
    dsp_param_t      loudness;
    dsp_param_t      mute;
} dsp_map_t;

typedef struct {
    int32_t source;    /* ИНДЕКС в source.values[], не DSP-значение */
    int32_t bass;
    int32_t treble;
    int32_t boost;
    int32_t loudness;
    int32_t mute;
} dsp_values_t;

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

static inline bool dsp_enum_configured(const dsp_enum_param_t *p) {
    return p->addr != DSP_ADDR_UNSET && p->count > 0 &&
           p->count <= DSP_ENUM_MAX_VALUES;
}

esp_err_t    dsp_control_init(void);
dsp_map_t    dsp_control_get_map(void);
dsp_values_t dsp_control_get_values(void);
esp_err_t    dsp_control_set_map(const dsp_map_t *map);
esp_err_t    dsp_control_reset_map(void);

esp_err_t dsp_control_set_source(int32_t idx);      /* ручной выбор (persist=true) */

/* Установить source с явным управлением NVS-персистентностью.
 *   persist=false — auto-switch (AirPlay): DSP-значение меняется, NVS не трогается.
 *   persist=true  — ручной выбор: пишется в NVS. */
esp_err_t dsp_control_set_source_ex(int32_t idx, bool persist);

/* Вернуть и сбросить флаг «source был изменён вручную с прошлого вызова».
 * Используется ui_manager, чтобы понять, что пользователь переключил
 * source во время AirPlay-сессии — тогда auto-restore не делаем. */
bool dsp_control_consume_manual_source_change(void);
esp_err_t dsp_control_set_bass(int32_t value);
esp_err_t dsp_control_set_treble(int32_t value);
esp_err_t dsp_control_set_boost(int32_t value);
esp_err_t dsp_control_set_loudness(int32_t value);
esp_err_t dsp_control_set_mute(int32_t value);

#ifdef __cplusplus
}
#endif