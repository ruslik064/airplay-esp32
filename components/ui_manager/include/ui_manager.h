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

/* Транспортные операции: реализуются в main.c, потому что playback_control.h
 * и playback_events.h лежат в main/, а не в отдельном компоненте. */
typedef struct {
    void (*play_pause)(void);
    void (*next)(void);
    void (*prev)(void);
    void (*volume_up)(void);
    void (*volume_down)(void);
    bool (*is_airplay_active)(void);
} ui_transport_ops_t;

/* Колбэк «забыть Wi-Fi и перезагрузиться». Реализуется в main.c,
 * потому что settings.h лежит в main/. */
typedef void (*ui_forget_wifi_fn_t)(void);

esp_err_t ui_manager_init(ui_wifi_state_fn_t wifi_fn,
                          const ui_transport_ops_t *ops,
                          ui_forget_wifi_fn_t forget_wifi_fn);
/* Вызывается из IR-колбэка */
void ui_on_ir(uint32_t code, bool is_repeat);

#ifdef __cplusplus
}
#endif