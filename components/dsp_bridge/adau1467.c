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

/* Размер одного DMA-куска (4 КБ выделяются один раз при инициализации) */
#define SPI_DMA_CHUNK 4096

static spi_device_handle_t s_spi;
static SemaphoreHandle_t   s_spi_lock;
static SemaphoreHandle_t   s_op_lock;

/* Постоянные DMA-буферы без динамического выделения при каждом вызове */
static uint8_t *s_dma_tx = NULL;
static uint8_t *s_dma_rx = NULL;

static esp_err_t spi_xfer_flags(const uint8_t *tx, uint8_t *rx, size_t len, uint32_t flags)
{
    if (!s_spi) return ESP_ERR_INVALID_STATE;

    spi_transaction_t t = {0};
    t.length    = len * 8;
    t.tx_buffer = tx;
    t.flags     = flags;
    if (rx) {
        t.rxlength  = len * 8;
        t.rx_buffer = rx;
    }

    spi_transaction_t *ret = NULL;
    esp_err_t r = spi_device_queue_trans(s_spi, &t, pdMS_TO_TICKS(200));
    if (r == ESP_OK) {
        r = spi_device_get_trans_result(s_spi, &ret, pdMS_TO_TICKS(2000));
        if (r != ESP_OK) {
            ESP_LOGE(TAG, "SPI timeout/err=%s", esp_err_to_name(r));
        }
    } else {
        ESP_LOGE(TAG, "SPI queue err=%s", esp_err_to_name(r));
    }
    return r;
}

esp_err_t adau1467_write(uint16_t addr, size_t len, const uint8_t *data)
{
    if (!s_spi || !s_dma_tx || len == 0 || !data) return ESP_ERR_INVALID_ARG;

    ESP_LOGD(TAG, "write addr=0x%04X len=%u", addr, (unsigned)len);

    xSemaphoreTake(s_spi_lock, portMAX_DELAY);
    esp_err_t r = spi_device_acquire_bus(s_spi, portMAX_DELAY);
    if (r == ESP_OK) {
        size_t off = 0;
        bool first = true;

        while (off < len) {
            size_t hdr_len = first ? 3 : 0;
            size_t chunk   = (len - off) > SPI_DMA_CHUNK ? SPI_DMA_CHUNK : (len - off);
            bool   last    = (off + chunk) >= len;

            if (first) {
                s_dma_tx[0] = 0x00;
                s_dma_tx[1] = (uint8_t)(addr >> 8);
                s_dma_tx[2] = (uint8_t)addr;
            }
            memcpy(s_dma_tx + hdr_len, data + off, chunk);

            /* Удерживаем CS в LOW между кусками для непрерывного автоинкремента адреса */
            uint32_t flags = last ? 0 : SPI_TRANS_CS_KEEP_ACTIVE;
            r = spi_xfer_flags(s_dma_tx, NULL, hdr_len + chunk, flags);
            if (r != ESP_OK) break;

            off  += chunk;
            first = false;
        }
        spi_device_release_bus(s_spi);
    }
    xSemaphoreGive(s_spi_lock);

    /* Обязательные паузы для ADAU1467 после сброса или запуска PLL/ядра */
    if (r == ESP_OK) {
        if ((addr == 0xF890 || addr == 0xF400 || addr == 0xF003) &&
            len >= 2 && data[1] == 0x01) {
            vTaskDelay(pdMS_TO_TICKS(255));
        } else if (addr == 0xF402 && len >= 2 && data[1] == 0x01) {
            vTaskDelay(pdMS_TO_TICKS(10));
        }
    }
    return r;
}

esp_err_t adau1467_read(uint16_t addr, size_t len, uint8_t *data)
{
    if (!s_spi || !s_dma_tx || !s_dma_rx || len == 0 || !data) return ESP_ERR_INVALID_ARG;

    xSemaphoreTake(s_spi_lock, portMAX_DELAY);
    esp_err_t r = spi_device_acquire_bus(s_spi, portMAX_DELAY);
    if (r == ESP_OK) {
        size_t off = 0;
        bool first = true;

        while (off < len) {
            size_t hdr_len = first ? 3 : 0;
            size_t chunk   = (len - off) > SPI_DMA_CHUNK ? SPI_DMA_CHUNK : (len - off);
            bool   last    = (off + chunk) >= len;

            memset(s_dma_tx, 0, hdr_len + chunk);
            if (first) {
                s_dma_tx[0] = 0x01;
                s_dma_tx[1] = (uint8_t)(addr >> 8);
                s_dma_tx[2] = (uint8_t)addr;
            }

            uint32_t flags = last ? 0 : SPI_TRANS_CS_KEEP_ACTIVE;
            r = spi_xfer_flags(s_dma_tx, s_dma_rx, hdr_len + chunk, flags);
            if (r != ESP_OK) break;

            memcpy(data + off, s_dma_rx + hdr_len, chunk);

            off  += chunk;
            first = false;
        }
        spi_device_release_bus(s_spi);
    }
    xSemaphoreGive(s_spi_lock);

    return r;
}

esp_err_t adau1467_write_burst(uint16_t addr, size_t len, const uint8_t *data)
{
    if (!s_spi || len == 0 || !data) return ESP_ERR_INVALID_ARG;

    xSemaphoreTake(s_op_lock, portMAX_DELAY);
    esp_err_t r = adau1467_write(addr, len, data);
    xSemaphoreGive(s_op_lock);
    return r;
}

esp_err_t adau1467_read_burst(uint16_t addr, size_t len, uint8_t *data)
{
    if (!s_spi || len == 0 || !data) return ESP_ERR_INVALID_ARG;

    xSemaphoreTake(s_op_lock, portMAX_DELAY);
    esp_err_t r = adau1467_read(addr, len, data);
    xSemaphoreGive(s_op_lock);
    return r;
}

esp_err_t adau1467_safeload(uint16_t addr, int nwords, const uint8_t *data)
{
    if (nwords < 1 || nwords > 5 || !data) return ESP_ERR_INVALID_ARG;

    xSemaphoreTake(s_op_lock, portMAX_DELAY);

    esp_err_t r;
    int page = (addr >= 0x8000) ? 2 : (addr >= 0x4000) ? 1 : 0;
    uint8_t pg[2] = {0, (uint8_t)page};

    r = adau1467_write(0xF899, 2, pg);
    if (r != ESP_OK) goto out;

    for (int i = 0; i < nwords; i++) {
        r = adau1467_write(SL_BASE + i, 4, data + 4 * i);
        if (r != ESP_OK) goto out;
    }

    uint8_t a[4] = {0, 0, (uint8_t)(addr >> 8), (uint8_t)addr};
    r = adau1467_write(SL_BASE + 5, 4, a);
    if (r != ESP_OK) goto out;

    uint8_t n[4] = {0, 0, 0, (uint8_t)nwords};
    r = adau1467_write(SL_BASE + 6 + page, 4, n);
    if (r != ESP_OK) goto out;

    /* ВАЖНО: вернуть DSP в page 0. Иначе SigmaStudio через мост,
       которая считает, что DSP в page 0, читает из page 1 → мусор. */
    if (page != 0) {
        uint8_t pg0[2] = {0, 0};
        adau1467_write(0xF899, 2, pg0);
    }


out:
    xSemaphoreGive(s_op_lock);
    return r;
}

esp_err_t adau1467_spi_init(void)
{
    if (s_spi) return ESP_OK;

    s_spi_lock = xSemaphoreCreateMutex();
    s_op_lock  = xSemaphoreCreateMutex();
    if (!s_spi_lock || !s_op_lock) return ESP_ERR_NO_MEM;

    s_dma_tx = heap_caps_malloc(3 + SPI_DMA_CHUNK, MALLOC_CAP_DMA);
    s_dma_rx = heap_caps_malloc(3 + SPI_DMA_CHUNK, MALLOC_CAP_DMA);
    if (!s_dma_tx || !s_dma_rx) {
        ESP_LOGE(TAG, "Failed to allocate static SPI DMA buffers");
        return ESP_ERR_NO_MEM;
    }

#if CONFIG_DSP_BRIDGE_PIN_RESET >= 0
    gpio_reset_pin(CONFIG_DSP_BRIDGE_PIN_RESET);
    gpio_set_direction(CONFIG_DSP_BRIDGE_PIN_RESET, GPIO_MODE_OUTPUT);
    gpio_set_level(CONFIG_DSP_BRIDGE_PIN_RESET, 0);
    vTaskDelay(pdMS_TO_TICKS(10));
    gpio_set_level(CONFIG_DSP_BRIDGE_PIN_RESET, 1);
    vTaskDelay(pdMS_TO_TICKS(50));
#endif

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

    /* Перевод ADAU1467 из I2C в SPI Slave: 3 штатные транзакции (3 спада CS) */
    uint8_t dummy[2] = {0};
    for (int i = 0; i < 3; i++) {
        adau1467_read(0xF004, 2, dummy);
        vTaskDelay(pdMS_TO_TICKS(2));
    }

    uint8_t pll[2] = {0xFF, 0xFF};
    adau1467_read(0xF004, 2, pll);
    ESP_LOGI(TAG, "SPI ready (host=%d, mode 3, %d Hz, MOSI=%d, MISO=%d, SCLK=%d, CS=%d) | Reg 0xF004 = %02X %02X",
             SPI_HOST, CONFIG_DSP_BRIDGE_SPI_HZ,
             CONFIG_DSP_BRIDGE_PIN_MOSI, CONFIG_DSP_BRIDGE_PIN_MISO,
             CONFIG_DSP_BRIDGE_PIN_SCLK, CONFIG_DSP_BRIDGE_PIN_CS,
             pll[0], pll[1]);

    return ESP_OK;
}

esp_err_t dsp_bridge_start(void)
{
    esp_err_t r = adau1467_spi_init();
    if (r != ESP_OK) return r;
    return sigma_tcp_start();
}
