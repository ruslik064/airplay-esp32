#pragma once
#include <stdint.h>
#include <stdbool.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define DSP_PEQ_MAX_BLOCKS   10
#define DSP_PEQ_MAX_BANDS    15
#define DSP_PEQ_NAME_LEN     24

typedef struct {
    uint8_t type;      /* 0=peaking 1=lowshelf 2=highshelf 3=lpf 4=hpf 5=notch */
    uint8_t bypass;
    float   freq;
    float   q;
    float   gain;
    float   coeffs[5]; /* B2, B1, B0, A2, A1 — готовые для safeload */
} dsp_peq_band_t;

typedef struct {
    char     name[DSP_PEQ_NAME_LEN];
    uint16_t base_addr;
    uint8_t  count;    /* 1..DSP_PEQ_MAX_BANDS */
    dsp_peq_band_t bands[DSP_PEQ_MAX_BANDS];
} dsp_peq_block_t;

esp_err_t dsp_peq_init(void);
esp_err_t dsp_peq_band(uint16_t addr, const float c[5]);
bool      dsp_peq_apply_on_boot(void);
esp_err_t dsp_peq_set_apply_on_boot(bool on);

int       dsp_peq_block_count(void);
bool      dsp_peq_get_block(uint8_t idx, dsp_peq_block_t *out);
esp_err_t dsp_peq_set_all(const dsp_peq_block_t *blocks, uint8_t count);

#ifdef __cplusplus
}
#endif