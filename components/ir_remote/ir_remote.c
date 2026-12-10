#include "ir_remote.h"
#include "sdkconfig.h"
#include "driver/rmt_rx.h"
#include "driver/rmt_common.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"

#define TAG "ir_remote"

#define NEC_AGC_US              9000
#define NEC_SPACE_US            4500
#define NEC_REPEAT_SPACE_US     2250
#define NEC_BIT0_US             560
#define NEC_BIT1_US             1690

#define IR_BUF_SYMBOLS          64

#define IR_REPEAT_TIMEOUT_MS    250
#define IR_REPEAT_INITIAL_SKIP  1

static rmt_channel_handle_t s_rx = NULL;
static QueueHandle_t s_rx_queue = NULL;
static ir_remote_cb_t s_user_cb = NULL;
static rmt_symbol_word_t *s_rx_buf = NULL;

static uint32_t nec_decode(const rmt_symbol_word_t *syms, size_t n, bool *is_repeat)
{
    *is_repeat = false;

    if (n < 2) {
        return 0;
    }

    /* Заголовок: 9 мс mark */
    if (syms[0].level0 != 0 ||
        syms[0].duration0 < NEC_AGC_US - 2000 ||
        syms[0].duration0 > NEC_AGC_US + 2000) {
        return 0;
    }

    uint32_t space = syms[0].duration1;

    /* Repeat-фрейм (2.25 мс space) */
    if (space > NEC_REPEAT_SPACE_US - 600 && space < NEC_REPEAT_SPACE_US + 600) {
        *is_repeat = true;
        return 0;
    }

    /* Обычный фрейм (4.5 мс space) */
    if (space < NEC_SPACE_US - 1500 || space > NEC_SPACE_US + 1500) {
        return 0;
    }

    uint32_t code = 0;
    size_t bit = 0;
    for (size_t i = 1; i < n && bit < 32; i++) {
        if (syms[i].level0 != 0) {
            return 0;
        }
        uint32_t mark = syms[i].duration0;
        uint32_t sp   = syms[i].duration1;

        if (mark < NEC_BIT0_US - 300 || mark > NEC_BIT0_US + 300) {
            return 0;
        }

        if (sp > NEC_BIT1_US - 400 && sp < NEC_BIT1_US + 400) {
            code |= (1u << (31 - bit));
        } else if (sp > NEC_BIT0_US - 300 && sp < NEC_BIT0_US + 300) {
            /* бит = 0 */
        } else if (bit == 31) {
            /* последний бит */
        } else {
            return 0;
        }
        bit++;
    }

    return (bit == 32) ? code : 0;
}

static bool rx_done_cb(rmt_channel_handle_t ch,
                       const rmt_rx_done_event_data_t *edata,
                       void *user_data)
{
    (void)ch;
    (void)user_data;
    BaseType_t woke = pdFALSE;
    xQueueSendFromISR(s_rx_queue, edata, &woke);
    return woke == pdTRUE;
}

static void ir_task(void *arg)
{
    (void)arg;
    rmt_receive_config_t rx_cfg = {
        .signal_range_min_ns = 1000,
        .signal_range_max_ns = 12000000,
    };

    uint32_t last_code = 0;
    TickType_t last_tick = 0;
    uint32_t repeat_count = 0;

    ESP_ERROR_CHECK(rmt_receive(s_rx, s_rx_buf,
                                IR_BUF_SYMBOLS * sizeof(rmt_symbol_word_t),
                                &rx_cfg));

    for (;;) {
        rmt_rx_done_event_data_t rx_data;
        if (xQueueReceive(s_rx_queue, &rx_data, portMAX_DELAY) == pdPASS) {
            bool is_repeat = false;
            uint32_t code = nec_decode(rx_data.received_symbols,
                                       rx_data.num_symbols, &is_repeat);

            ESP_LOGD(TAG, "raw syms=%u, code=0x%08lX, rep=%d, s0=(%u,%u)",
                     (unsigned)rx_data.num_symbols,
                     (unsigned long)code,
                     is_repeat,
                     rx_data.received_symbols[0].duration0,
                     rx_data.received_symbols[0].duration1);

            /* СРАЗУ перезапускаем приём до вызова коллбэка, чтобы не пропустить repeat! */
            esp_err_t err = rmt_receive(s_rx, s_rx_buf,
                                        IR_BUF_SYMBOLS * sizeof(rmt_symbol_word_t),
                                        &rx_cfg);
            if (err != ESP_OK) {
                ESP_LOGE(TAG, "rmt_receive failed: %s", esp_err_to_name(err));
            }

            TickType_t now = xTaskGetTickCount();

            if (code != 0) {
                if (code == last_code && (now - last_tick) <= pdMS_TO_TICKS(IR_REPEAT_TIMEOUT_MS)) {
                    last_tick = now;
                    repeat_count++;
                    if (repeat_count > IR_REPEAT_INITIAL_SKIP && s_user_cb) {
                        s_user_cb(last_code, true);
                    }
                } else {
                    last_code = code;
                    last_tick = now;
                    repeat_count = 0;
                    if (s_user_cb) {
                        s_user_cb(code, false);
                    }
                }
            } else if (is_repeat && last_code != 0) {
                if ((now - last_tick) <= pdMS_TO_TICKS(IR_REPEAT_TIMEOUT_MS)) {
                    last_tick = now;
                    repeat_count++;
                    if (repeat_count > IR_REPEAT_INITIAL_SKIP && s_user_cb) {
                        s_user_cb(last_code, true);
                    }
                } else {
                    last_code = 0;
                    repeat_count = 0;
                }
            }
        }
    }
}

esp_err_t ir_remote_init(ir_remote_cb_t cb)
{
#if !CONFIG_IR_REMOTE_ENABLE
    return ESP_ERR_NOT_SUPPORTED;
#else
    s_user_cb = cb;

    rmt_rx_channel_config_t rx_ch_cfg = {
        .gpio_num = CONFIG_IR_REMOTE_GPIO,
        .clk_src = RMT_CLK_SRC_DEFAULT,
        .resolution_hz = 1000000,
        .mem_block_symbols = IR_BUF_SYMBOLS,
    };
    ESP_ERROR_CHECK(rmt_new_rx_channel(&rx_ch_cfg, &s_rx));

    s_rx_buf = heap_caps_malloc(IR_BUF_SYMBOLS * sizeof(rmt_symbol_word_t),
                                MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA);
    if (!s_rx_buf) {
        return ESP_ERR_NO_MEM;
    }

    s_rx_queue = xQueueCreate(4, sizeof(rmt_rx_done_event_data_t));
    if (!s_rx_queue) {
        return ESP_ERR_NO_MEM;
    }

    rmt_rx_event_callbacks_t cbs = { .on_recv_done = rx_done_cb };
    ESP_ERROR_CHECK(rmt_rx_register_event_callbacks(s_rx, &cbs, NULL));
    ESP_ERROR_CHECK(rmt_enable(s_rx));

    xTaskCreate(ir_task, "ir_task", 4096, NULL, 5, NULL);

    ESP_LOGI(TAG, "IR receiver initialized on GPIO %d", CONFIG_IR_REMOTE_GPIO);
    return ESP_OK;
#endif
}
