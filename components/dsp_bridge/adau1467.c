#include "dsp_bridge.h"
#include "driver/spi_master.h"
#include "driver/gpio.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "esp_rom_sys.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include <string.h>

#define TAG "adau1467"
#define SPI_HOST ((spi_host_device_t)CONFIG_DSP_BRIDGE_SPI_HOST)
#define SL_BASE  CONFIG_DSP_BRIDGE_SAFELOAD_BASE

static spi_device_handle_t s_spi;
static SemaphoreHandle_t   s_spi_lock;   /* per-transaction */
static SemaphoreHandle_t   s_op_lock;    /* per-operation (burst/safeload) */

/* Таймауты: короткие, чтобы задача не висела, если DSP не отвечает */
#define SPI_TX_TIMEOUT_MS 100
#define SPI_RX_TIMEOUT_MS 100

static esp_err_t spi_xfer(const uint8_t *tx, uint8_t *rx, size_t len)
{
    if (!s_spi) return ESP_ERR_INVALID_STATE;

    spi_transaction_t t = {0};
    t.length    = len * 8;
    t.tx_buffer = tx;
    if (rx) {
        t.rxlength  = len * 8;
        t.rx_buffer = rx;
    }

    xSemaphoreTake(s_spi_lock, portMAX_DELAY);
    spi_transaction_t *ret = NULL;
    esp_err_t r = spi_device_queue_trans(s_spi, &t, pdMS_TO_TICKS(SPI_TX_TIMEOUT_MS));
    if (r == ESP_OK) {
        r = spi_device_get_trans_result(s_spi, &ret, pdMS_TO_TICKS(SPI_RX_TIMEOUT_MS));
    }
    xSemaphoreGive(s_spi_lock);
    return r;
}

esp_err_t adau1467_write(uint16_t addr, size_t len, const uint8_t *data)
{
    if (!s_spi || len == 0) return ESP_ERR_INVALID_ARG;

    size_t n = 3 + len;
    uint8_t *buf = heap_caps_malloc(n, MALLOC_CAP_DMA);
    if (!buf) return ESP_ERR_NO_MEM;

    buf[0] = 0x00;
    buf[1] = (uint8_t)(addr >> 8);
    buf[2] = (uint8_t)addr;
    memcpy(buf + 3, data, len);

    esp_err_t r = spi_xfer(buf, NULL, n);
    free(buf);
    return r;
}

esp_err_t adau1467_read(uint16_t addr, size_t len, uint8_t *data)
{
    if (!s_spi || len == 0) return ESP_ERR_INVALID_ARG;

    size_t n = 3 + len;
    uint8_t *tx = heap_caps_malloc(n, MALLOC_CAP_DMA);
    uint8_t *rx = heap_caps_malloc(n, MALLOC_CAP_DMA);
    esp_err_t r = ESP_ERR_NO_MEM;

    if (tx && rx) {
        memset(tx, 0, n);
        tx[0] = 0x01;
        tx[1] = (uint8_t)(addr >> 8);
        tx[2] = (uint8_t)addr;

        r = spi_xfer(tx, rx, n);
        if (r == ESP_OK) memcpy(data, rx + 3, len);
    }
    free(tx);
    free(rx);
    return r;
}

esp_err_t adau1467_write_burst(uint16_t addr, size_t len, const uint8_t *data)
{
    if (!s_spi || len == 0) return ESP_ERR_INVALID_ARG;

    xSemaphoreTake(s_op_lock, portMAX_DELAY);

    size_t off = 0;
    esp_err_t r = ESP_OK;
    while (off < len) {
        size_t c = (len - off) > 512 ? 512 : (len - off);
        r = adau1467_write(addr + off / 4, c, data + off);
        if (r != ESP_OK) break;
        off += c;
    }

    xSemaphoreGive(s_op_lock);
    return r;
}

esp_err_t adau1467_read_burst(uint16_t addr, size_t len, uint8_t *data)
{
    if (!s_spi || len == 0) return ESP_ERR_INVALID_ARG;

    xSemaphoreTake(s_op_lock, portMAX_DELAY);

    size_t off = 0;
    esp_err_t r = ESP_OK;
    while (off < len) {
        size_t c = (len - off) > 512 ? 512 : (len - off);
        r = adau1467_read(addr + off / 4, c, data + off);
        if (r != ESP_OK) break;
        off += c;
    }

    xSemaphoreGive(s_op_lock);
    return r;
}

esp_err_t adau1467_safeload(uint16_t addr, int nwords, const uint8_t *data)
{
    if (nwords < 1 || nwords > 5) return ESP_ERR_INVALID_ARG;

    xSemaphoreTake(s_op_lock, portMAX_DELAY);

    int page = (addr >= 0x8000) ? 2 : (addr >= 0x4000) ? 1 : 0;
    uint8_t pg[2] = {0, (uint8_t)page};
    adau1467_write(0xF899, 2, pg);

    for (int i = 0; i < nwords; i++) {
        adau1467_write(SL_BASE + i, 4, data + 4 * i);
    }

    uint8_t a[4] = {0, 0, (uint8_t)(addr >> 8), (uint8_t)addr};
    adau1467_write(SL_BASE + 5, 4, a);

    uint8_t n[4] = {0, 0, 0, (uint8_t)nwords};
    adau1467_write(SL_BASE + 6 + page, 4, n);

    xSemaphoreGive(s_op_lock);
    return ESP_OK;
}

esp_err_t adau1467_spi_init(void)
{
    if (s_spi) return ESP_OK;  /* уже инициализирован */

    s_spi_lock = xSemaphoreCreateMutex();
    s_op_lock  = xSemaphoreCreateMutex();
    if (!s_spi_lock || !s_op_lock) return ESP_ERR_NO_MEM;

#if CONFIG_DSP_BRIDGE_PIN_RESET >= 0
    gpio_config_t io_rst = {
        .pin_bit_mask = 1ULL << CONFIG_DSP_BRIDGE_PIN_RESET,
        .mode = GPIO_MODE_OUTPUT,
    };
    gpio_config(&io_rst);
    gpio_set_level(CONFIG_DSP_BRIDGE_PIN_RESET, 0);
    esp_rom_delay_us(1000);
    gpio_set_level(CONFIG_DSP_BRIDGE_PIN_RESET, 1);
    vTaskDelay(pdMS_TO_TICKS(10));
#endif

    /* Вход в SPI-режим: 3× toggle CS в течение power-up окна */
    gpio_config_t io_cs = {
        .pin_bit_mask = 1ULL << CONFIG_DSP_BRIDGE_PIN_CS,
        .mode = GPIO_MODE_OUTPUT,
    };
    gpio_config(&io_cs);
    gpio_set_level(CONFIG_DSP_BRIDGE_PIN_CS, 1);
    esp_rom_delay_us(1000);
    for (int i = 0; i < 3; i++) {
        gpio_set_level(CONFIG_DSP_BRIDGE_PIN_CS, 0);
        esp_rom_delay_us(100);
        gpio_set_level(CONFIG_DSP_BRIDGE_PIN_CS, 1);
        esp_rom_delay_us(100);
    }

    spi_bus_config_t bus = {
        .mosi_io_num = CONFIG_DSP_BRIDGE_PIN_MOSI,
        .miso_io_num = CONFIG_DSP_BRIDGE_PIN_MISO,
        .sclk_io_num = CONFIG_DSP_BRIDGE_PIN_SCLK,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = 65536,
    };
    spi_device_interface_config_t dev = {
        .clock_speed_hz = CONFIG_DSP_BRIDGE_SPI_HZ,
        .mode = 3,
        .spics_io_num = CONFIG_DSP_BRIDGE_PIN_CS,
        .queue_size = 4,
    };

    ESP_ERROR_CHECK(spi_bus_initialize(SPI_HOST, &bus, SPI_DMA_CH_AUTO));
    ESP_ERROR_CHECK(spi_bus_add_device(SPI_HOST, &dev, &s_spi));

    ESP_LOGI(TAG, "SPI ready (mode 3, %d Hz, CS=%d)", CONFIG_DSP_BRIDGE_SPI_HZ, CONFIG_DSP_BRIDGE_PIN_CS);
    return ESP_OK;
}

/* Backward compat */
esp_err_t dsp_bridge_start(void)
{
    esp_err_t r = adau1467_spi_init();
    if (r != ESP_OK) return r;
    return sigma_tcp_start();
}