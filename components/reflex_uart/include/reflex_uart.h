#pragma once
#include <stdint.h>
#include <stdbool.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Кэш состояния Reflex — обновляется фоновым поллером. */
typedef struct {
    char     freq[16];        /* как пришло: "44100" или "44.1" */
    char     res[8];          /* "16" */
    char     name[32];
    bool     sys_ok;          /* последний SYS? вернул OK */
    bool     valid;           /* хоть один успешный опрос был */
    uint32_t last_update_ms;  /* millis() последнего успеха */
    uint32_t cmd_errors;      /* счётчик неудачных команд */
} reflex_state_t;

/* Инициализация: UART, очередь, воркер, поллер. */
esp_err_t reflex_uart_init(void);

/* Non-blocking команды. Возвращают ESP_OK, если команда положена в
 * очередь; ESP_ERR_TIMEOUT — если очередь полна (редко). */
esp_err_t reflex_vol_up(void);        /* AUDIO+VOL=+ */
esp_err_t reflex_vol_down(void);      /* AUDIO+VOL=- */
esp_err_t reflex_mute(void);          /* AUDIO+MUTE=1 (если поддерживается) */
esp_err_t reflex_play_pause(void);    /* AUDIO+PLAY=PAUSE */
esp_err_t reflex_next(void);          /* AUDIO+PLAY=NEXT */
esp_err_t reflex_prev(void);          /* AUDIO+PLAY=PREV */

/* Копия кэша состояния. Thread-safe. */
reflex_state_t reflex_get_state(void);

/* Прямая отправка произвольной команды (для отладки / будущих нужд).
 * Блокирующая: ждёт ответ до CONFIG_REFLEX_UART_CMD_TIMEOUT_MS.
 * Возвращает длину ответа или -1 при ошибке. */
int reflex_raw_command(const char *cmd, char *resp, size_t resp_sz);

#ifdef __cplusplus
}
#endif