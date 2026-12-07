#pragma once
#include <stdint.h>
#include <stddef.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ===== One-time init (вызывать из app_main, до всего остального) ===== */
esp_err_t adau1467_spi_init(void);

/* ===== Bridge mode (SigmaStudio TCP) ===== */
esp_err_t sigma_tcp_start(void);
void      sigma_tcp_stop(void);

/* ===== Selfboot mode (запись EEPROM через DSP) ===== */
esp_err_t dsp_selfboot_start(void);
esp_err_t dsp_selfboot_stop(void);
esp_err_t dsp_selfboot_init(void);
bool      dsp_selfboot_is_active(void);

/* ===== Safeload (в любом режиме после spi_init) ===== */
esp_err_t adau1467_safeload(uint16_t addr, int nwords, const uint8_t *data);

/* ===== Low-level (для отладки и burst-операций) ===== */
esp_err_t adau1467_write(uint16_t addr, size_t len, const uint8_t *data);
esp_err_t adau1467_read (uint16_t addr, size_t len, uint8_t *data);

/* Burst: несколько чанков под одним op_lock (для SigmaStudio) */
esp_err_t adau1467_write_burst(uint16_t addr, size_t len, const uint8_t *data);
esp_err_t adau1467_read_burst (uint16_t addr, size_t len, uint8_t *data);

/* ===== Backward compat (не использовать в новом коде) ===== */
esp_err_t dsp_bridge_start(void);

#ifdef __cplusplus
}
#endif