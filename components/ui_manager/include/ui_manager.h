#pragma once
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Callback для получения Wi-Fi статуса.
 * Возвращает true, если Wi-Fi подключён; в ip_out пишет IP или "---".
 * Реализуется в main.c, потому что wifi.h живёт в main. */
typedef bool (*ui_wifi_state_fn_t)(char *ip_out, size_t ip_sz);

esp_err_t ui_manager_init(ui_wifi_state_fn_t wifi_fn);

/* Вызывается из IR-колбэка */
void ui_on_ir(uint32_t code, bool is_repeat);

#ifdef __cplusplus
}
#endif