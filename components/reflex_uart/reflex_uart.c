#include "reflex_uart.h"
#include "sdkconfig.h"

#if CONFIG_REFLEX_UART_ENABLE

#include "driver/uart.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include <string.h>
#include <stdio.h>

#define TAG       "reflex_uart"
#define RX_BUF_SZ 1024
#define TX_BUF_SZ 0
#define PORT      ((uart_port_t)CONFIG_REFLEX_UART_PORT)

typedef enum {
    CMD_VOL_UP,
    CMD_VOL_DOWN,
    CMD_PLAY_PAUSE,
    CMD_NEXT,
    CMD_PREV,
} reflex_cmd_t;

static QueueHandle_t     s_cmd_queue  = NULL;
static SemaphoreHandle_t s_uart_lock  = NULL;
static reflex_state_t    s_state      = {0};

/* ================================================================
 *  Низкоуровневый обмен: под s_uart_lock
 * ================================================================ */
static int cli_command_locked(const char *cmd, char *resp, size_t resp_sz)
{
    if (!cmd || !resp || resp_sz < 2) return -1;

    uart_flush_input(PORT);

    int tx = uart_write_bytes(PORT, cmd, strlen(cmd));
    if (tx < 0) {
        ESP_LOGE(TAG, "uart_write_bytes failed: %d", tx);
        return -1;
    }
    uart_wait_tx_done(PORT, pdMS_TO_TICKS(200));

    size_t got = 0;
    TickType_t start = xTaskGetTickCount();
    TickType_t limit = pdMS_TO_TICKS(CONFIG_REFLEX_UART_CMD_TIMEOUT_MS);

    while (got < resp_sz - 1) {
        TickType_t elapsed = xTaskGetTickCount() - start;
        if (elapsed >= limit) break;
        TickType_t remain = limit - elapsed;

        uint8_t ch;
        int n = uart_read_bytes(PORT, &ch, 1, remain);
        if (n <= 0) continue;

        resp[got++] = (char)ch;
        if (got >= 2 && resp[got - 2] == '\r' && resp[got - 1] == '\n') {
            break;
        }
    }
    resp[got] = '\0';

    if (got == 0) {
        //ESP_LOGW(TAG, "timeout on '%s'", cmd);
        return -1;
    }
    /* Уберём хвост \r\n для удобства */
    while (got > 0 && (resp[got-1] == '\n' || resp[got-1] == '\r')) {
        resp[--got] = '\0';
    }
    return (int)got;
}

/* ================================================================
 *  Публичная блокирующая отправка
 * ================================================================ */
int reflex_raw_command(const char *cmd, char *resp, size_t resp_sz)
{
    if (!s_uart_lock) return -1;
    if (xSemaphoreTake(s_uart_lock, pdMS_TO_TICKS(500)) != pdTRUE) {
        ESP_LOGW(TAG, "uart_lock busy");
        return -1;
    }
    int r = cli_command_locked(cmd, resp, resp_sz);
    xSemaphoreGive(s_uart_lock);
    return r;
}

/* ================================================================
 *  Очередь команд
 * ================================================================ */
static esp_err_t enqueue(reflex_cmd_t cmd)
{
    if (!s_cmd_queue) return ESP_ERR_INVALID_STATE;
    return xQueueSend(s_cmd_queue, &cmd, pdMS_TO_TICKS(100)) == pdPASS
           ? ESP_OK : ESP_ERR_TIMEOUT;
}

esp_err_t reflex_vol_up(void)     { return enqueue(CMD_VOL_UP); }
esp_err_t reflex_vol_down(void)   { return enqueue(CMD_VOL_DOWN); }
esp_err_t reflex_play_pause(void) { return enqueue(CMD_PLAY_PAUSE); }
esp_err_t reflex_next(void)       { return enqueue(CMD_NEXT); }
esp_err_t reflex_prev(void)       { return enqueue(CMD_PREV); }

/* ================================================================
 *  Воркер: забирает команды из очереди, шлёт в UART
 * ================================================================ */
static void cmd_worker(void *arg)
{
    (void)arg;
    char resp[128];

    for (;;) {
        reflex_cmd_t cmd;
        if (xQueueReceive(s_cmd_queue, &cmd, portMAX_DELAY) != pdPASS) continue;

        const char *line = NULL;
        switch (cmd) {
            case CMD_VOL_UP:     line = "AUDIO+VOL=+\r\n";       break;
            case CMD_VOL_DOWN:   line = "AUDIO+VOL=-\r\n";       break;
            case CMD_PLAY_PAUSE: line = "AUDIO+PLAY=PAUSE\r\n";  break;
            case CMD_NEXT:       line = "AUDIO+PLAY=NEXT\r\n";   break;
            case CMD_PREV:       line = "AUDIO+PLAY=PREV\r\n";   break;
        }
        if (!line) continue;

        if (xSemaphoreTake(s_uart_lock, pdMS_TO_TICKS(1000)) != pdTRUE) {
            ESP_LOGW(TAG, "worker: uart_lock busy");
            s_state.cmd_errors++;
            continue;
        }
        int n = cli_command_locked(line, resp, sizeof(resp));
        xSemaphoreGive(s_uart_lock);

        if (n < 0) {
            ESP_LOGW(TAG, "cmd '%s' failed", line);
            s_state.cmd_errors++;
        } else {
            ESP_LOGI(TAG, "cmd '%s' -> '%s'", line, resp);
        }
    }
}

/* ================================================================
 *  Поллер: раз в POLL_INTERVAL обновляет freq/res/name/sys_ok
 * ================================================================ */
static void state_poller(void *arg)
{
    (void)arg;
    char buf[64];
    const TickType_t period = pdMS_TO_TICKS(CONFIG_REFLEX_UART_POLL_INTERVAL_MS);

    bool prev_ok = false;
    char prev_freq[16] = {0};
    char prev_res[8] = {0};
    char prev_name[32] = {0};
    bool first = true;

    vTaskDelay(period);   /* первый опрос — через период после старта */

    for (;;) {
        bool ok = false;
        char new_freq[16] = {0};
        char new_res[8] = {0};
        char new_name[32] = {0};

        if (xSemaphoreTake(s_uart_lock, pdMS_TO_TICKS(500)) == pdTRUE) {
            int n = cli_command_locked("SYS?\r\n", buf, sizeof(buf));
            ok = (n >= 2) && (strncmp(buf, "OK", 2) == 0);

            if (ok) {
                if (cli_command_locked("AUDIO+FREQ?\r\n", buf, sizeof(buf)) > 0) {
                    snprintf(new_freq, sizeof(new_freq), "%.15s", buf);
                }
                if (cli_command_locked("AUDIO+RES?\r\n", buf, sizeof(buf)) > 0) {
                    snprintf(new_res, sizeof(new_res), "%.7s", buf);
                }
                if (cli_command_locked("AUDIO+NAME?\r\n", buf, sizeof(buf)) > 0) {
                    snprintf(new_name, sizeof(new_name), "%.31s", buf);
                }
            }
            xSemaphoreGive(s_uart_lock);
        }

        /* Обновляем кэш. При !ok — очищаем, чтобы UI не показывал
         * устаревшие данные. */
        s_state.sys_ok = ok;
        if (ok) {
            snprintf(s_state.freq, sizeof(s_state.freq), "%.15s", new_freq);
            snprintf(s_state.res,  sizeof(s_state.res),  "%.7s",  new_res);
            snprintf(s_state.name, sizeof(s_state.name), "%.31s", new_name);
            s_state.valid = true;
            s_state.last_update_ms = (uint32_t)(xTaskGetTickCount() * portTICK_PERIOD_MS);
        } else {
            s_state.freq[0] = 0;
            s_state.res[0]  = 0;
            s_state.name[0] = 0;
            s_state.valid = false;
        }

        /* Логируем только при изменении состояния или данных */
        bool changed = first || (ok != prev_ok) ||
                       (strcmp(new_freq, prev_freq) != 0) ||
                       (strcmp(new_res,  prev_res)  != 0) ||
                       (strcmp(new_name, prev_name) != 0);

        if (changed) {
            if (ok) {
                ESP_LOGI(TAG, "state: sys=1 freq='%s' res='%s' name='%s'",
                         s_state.freq, s_state.res, s_state.name);
            } else {
                ESP_LOGW(TAG, "state: sys=0 (Reflex not responding)");
            }
            prev_ok = ok;
            snprintf(prev_freq, sizeof(prev_freq), "%.15s", new_freq);
            snprintf(prev_res,  sizeof(prev_res),  "%.7s",  new_res);
            snprintf(prev_name, sizeof(prev_name), "%.31s", new_name);
            first = false;
        }

        vTaskDelay(period);
    }
}

/* ================================================================
 *  Init
 * ================================================================ */
esp_err_t reflex_uart_init(void)
{
    if (s_uart_lock) return ESP_OK;   /* уже инициализирован */

    uart_config_t cfg = {
        .baud_rate  = CONFIG_REFLEX_UART_BAUD,
        .data_bits  = UART_DATA_8_BITS,
        .parity     = UART_PARITY_DISABLE,
        .stop_bits  = UART_STOP_BITS_1,
        .flow_ctrl  = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    };

    esp_err_t err = uart_driver_install(PORT, RX_BUF_SZ, TX_BUF_SZ, 0, NULL, 0);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "uart_driver_install: %s", esp_err_to_name(err));
        return err;
    }
    err = uart_param_config(PORT, &cfg);
    if (err != ESP_OK) return err;
    err = uart_set_pin(PORT,
                       CONFIG_REFLEX_UART_TX_GPIO,
                       CONFIG_REFLEX_UART_RX_GPIO,
                       UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE);
    if (err != ESP_OK) return err;

    s_uart_lock = xSemaphoreCreateMutex();
    s_cmd_queue = xQueueCreate(8, sizeof(reflex_cmd_t));
    if (!s_uart_lock || !s_cmd_queue) return ESP_ERR_NO_MEM;

    xTaskCreate(cmd_worker,   "reflex_cmd",   3072, NULL, 5, NULL);
    xTaskCreate(state_poller, "reflex_poll",  3072, NULL, 3, NULL);

    ESP_LOGI(TAG, "Reflex UART on TX=%d RX=%d, %d baud",
             CONFIG_REFLEX_UART_TX_GPIO, CONFIG_REFLEX_UART_RX_GPIO,
             CONFIG_REFLEX_UART_BAUD);
    return ESP_OK;
}

reflex_state_t reflex_get_state(void)
{
    /* Копия — не атомарна, но поля независимы и обновляются одним
     * поллером. Для UI/логов этого достаточно. */
    return s_state;
}

#else  /* CONFIG_REFLEX_UART_ENABLE */

esp_err_t reflex_uart_init(void) { return ESP_ERR_NOT_SUPPORTED; }
esp_err_t reflex_vol_up(void)     { return ESP_ERR_NOT_SUPPORTED; }
esp_err_t reflex_vol_down(void)   { return ESP_ERR_NOT_SUPPORTED; }
esp_err_t reflex_play_pause(void) { return ESP_ERR_NOT_SUPPORTED; }
esp_err_t reflex_next(void)       { return ESP_ERR_NOT_SUPPORTED; }
esp_err_t reflex_prev(void)       { return ESP_ERR_NOT_SUPPORTED; }
reflex_state_t reflex_get_state(void) { reflex_state_t z = {0}; return z; }
int reflex_raw_command(const char *, char *, size_t) { return -1; }

#endif