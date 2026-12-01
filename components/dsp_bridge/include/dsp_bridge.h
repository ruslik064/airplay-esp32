#pragma once
#include <stdint.h>
#include <stddef.h>
#include "esp_err.h"

esp_err_t dsp_bridge_start(void);
esp_err_t adau1467_write(uint16_t addr, size_t len, const uint8_t *data);
esp_err_t adau1467_read(uint16_t addr, size_t len, uint8_t *data);
esp_err_t adau1467_safeload(uint16_t addr, int nwords, const uint8_t *data);