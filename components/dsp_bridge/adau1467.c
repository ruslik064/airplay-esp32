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
static SemaphoreHandle_t   s_lock;

esp_err_t adau1467_write(uint16_t addr, size_t len, const uint8_t *data)
{
    if (!s_spi) return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    size_t n = 3 + len;
    uint8_t *buf = heap_caps_malloc(n, MALLOC_CAP_DMA);
    if (!buf) { xSemaphoreGive(s_lock); return ESP_ERR_NO_MEM; }
    buf[0] = 0x00;                      /* chip addr write */
    buf[1] = (uint8_t)(addr >> 8);
    buf[2] = (uint8_t)addr;
    memcpy(buf + 3, data, len);
    spi_transaction_t t = {0};
    t.length = n * 8;
    t.tx_buffer = buf;
    esp_err_t r = spi_device_polling_transmit(s_spi, &t);
    free(buf);
    xSemaphoreGive(s_lock);
    return r;
}

esp_err_t adau1467_read(uint16_t addr, size_t len, uint8_t *data)
{
    if (!s_spi) return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    size_t n = 3 + len;
    uint8_t *tx = heap_caps_malloc(n, MALLOC_CAP_DMA);
    uint8_t *rx = heap_caps_malloc(n, MALLOC_CAP_DMA);
    esp_err_t r = ESP_ERR_NO_MEM;
    if (tx && rx) {
        memset(tx, 0, n);
        tx[0] = 0x01;                   /* chip addr read */
        tx[1] = (uint8_t)(addr >> 8);
        tx[2] = (uint8_t)addr;
        spi_transaction_t t = {0};
        t.length = n * 8; t.rxlength = n * 8;
        t.tx_buffer = tx; t.rx_buffer = rx;
        r = spi_device_polling_transmit(s_spi, &t);
        if (r == ESP_OK) memcpy(data, rx + 3, len);
    }
    free(tx); free(rx);
    xSemaphoreGive(s_lock);
    return r;
}

/* Аппаратный safeload ADAU1467:
   data -> base+0..4 ; target -> base+5 ; trigger -> base+6 (page0) / base+7 (page1).
   Регистр страницы 0xF899 (16 бит). Запись в trigger запускает атомарный перенос. */
esp_err_t adau1467_safeload(uint16_t addr, int nwords, const uint8_t *data)
{
    if (nwords < 1 || nwords > 5) return ESP_ERR_INVALID_ARG;
    int page = (addr >= 0x6000) ? 1 : 0;
    uint8_t pg[2] = {0, (uint8_t)page};
    adau1467_write(0xF899, 2, pg);
    for (int i = 0; i < nwords; i++)
        adau1467_write(SL_BASE + i, 4, data + 4 * i);
    uint8_t a[4] = {0, 0, (uint8_t)(addr >> 8), (uint8_t)addr};
    adau1467_write(SL_BASE + 5, 4, a);
    uint8_t n[4] = {0, 0, 0, (uint8_t)nwords};
    adau1467_write(SL_BASE + 6 + page, 4, n);
    return ESP_OK;
}

esp_err_t dsp_bridge_start(void)
{
    s_lock = xSemaphoreCreateMutex();

#if CONFIG_DSP_BRIDGE_PIN_RESET >= 0
    gpio_set_direction(CONFIG_DSP_BRIDGE_PIN_RESET, GPIO_MODE_OUTPUT);
    gpio_set_level(CONFIG_DSP_BRIDGE_PIN_RESET, 0);
    esp_rom_delay_us(1000);
    gpio_set_level(CONFIG_DSP_BRIDGE_PIN_RESET, 1);
    vTaskDelay(pdMS_TO_TICKS(10));
#endif

    spi_bus_config_t bus = {
        .mosi_io_num = CONFIG_DSP_BRIDGE_PIN_MOSI,
        .miso_io_num = CONFIG_DSP_BRIDGE_PIN_MISO,
        .sclk_io_num = CONFIG_DSP_BRIDGE_PIN_SCLK,
        .quadwp_io_num = -1, .quadhd_io_num = -1,
        .max_transfer_sz = 65536,
    };
    spi_device_interface_config_t dev = {
        .clock_speed_hz = CONFIG_DSP_BRIDGE_SPI_HZ,
        .mode = 3,                       /* CPOL=1, CPHA=1 */
        .spics_io_num = CONFIG_DSP_BRIDGE_PIN_CS,
        .queue_size = 4,
    };
    ESP_ERROR_CHECK(spi_bus_initialize(SPI_HOST, &bus, SPI_DMA_CH_AUTO));
    ESP_ERROR_CHECK(spi_bus_add_device(SPI_HOST, &dev, &s_spi));
    ESP_LOGI(TAG, "SPI ready (mode 3, %d Hz)", CONFIG_DSP_BRIDGE_SPI_HZ);

    void sigma_tcp_start(void);
    sigma_tcp_start();
    return ESP_OK;
}