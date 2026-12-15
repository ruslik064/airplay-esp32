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

typedef enum {
    DSP_CUSTOM_TOGGLE = 0,   /* 0 / 1 */
    DSP_CUSTOM_RANGE  = 1,   /* min..max, step */
    DSP_CUSTOM_SELECT = 2,   /* список (label, dsp_value) */
} dsp_custom_type_t;

typedef struct {
    char     label[DSP_CUSTOM_LABEL_LEN];
    uint8_t  type;                           /* dsp_custom_type_t */
    uint16_t addr;                           /* адрес DC-входа в DSP */
    int32_t  value;                          /* текущее значение (как в DSP) */
    int32_t  min;                            /* для RANGE */
    int32_t  max;                            /* для RANGE */
    int32_t  step;                           /* для RANGE */
    uint8_t  count;                          /* для SELECT, 1..6 */
    int32_t  sel_vals[DSP_CUSTOM_MAX_OPTIONS];
    char     sel_labels[DSP_CUSTOM_MAX_OPTIONS][DSP_CUSTOM_LABEL_LEN];
} dsp_custom_ctrl_t;

/* Загружает список из NVS, применяет значения в DSP.
 * Вызывать после adau1467_spi_init() и nvs_flash_init(). */
esp_err_t dsp_custom_init(void);

/* Возвращает количество активных контролов (0..DSP_CUSTOM_MAX). */
uint8_t dsp_custom_count(void);

/* Копия контрола по индексу. */
bool dsp_custom_get(uint8_t idx, dsp_custom_ctrl_t *out);

/* Добавить в конец списка. В out_idx (если не NULL) — новый индекс. */
esp_err_t dsp_custom_add(const dsp_custom_ctrl_t *ctrl, uint8_t *out_idx);

/* Заменить существующий по индексу. Значение сбрасывается к дефолту типа. */
esp_err_t dsp_custom_update(uint8_t idx, const dsp_custom_ctrl_t *ctrl);

/* Удалить (последующие сдвигаются вниз). */
esp_err_t dsp_custom_remove(uint8_t idx);

/* Установить значение (пишет в DSP, сохраняет в NVS). */
esp_err_t dsp_custom_set_value(uint8_t idx, int32_t value);

#ifdef __cplusplus
}
#endif