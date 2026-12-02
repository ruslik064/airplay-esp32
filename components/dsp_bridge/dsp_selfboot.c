#include "dsp_bridge.h"
#include "driver/gpio.h"
#include "sdkconfig.h"
#include "esp_log.h"

#define TAG "selfboot"

esp_err_t dsp_selfboot_start(void)
{
#if CONFIG_DSP_BRIDGE_PIN_SELFBOOT >= 0
    gpio_config_t cfg = {
        .pin_bit_mask = 1ULL << CONFIG_DSP_BRIDGE_PIN_SELFBOOT,
        .mode = GPIO_MODE_OUTPUT,
    };
    gpio_config(&cfg);
    gpio_set_level(CONFIG_DSP_BRIDGE_PIN_SELFBOOT, 0);
    ESP_LOGI(TAG, "SELFBOOT=LOW (DSP waits for EEPROM write)");
    return ESP_OK;
#else
    ESP_LOGW(TAG, "SELFBOOT GPIO not configured");
    return ESP_ERR_NOT_SUPPORTED;
#endif
}

esp_err_t dsp_selfboot_stop(void)
{
#if CONFIG_DSP_BRIDGE_PIN_SELFBOOT >= 0
    gpio_set_level(CONFIG_DSP_BRIDGE_PIN_SELFBOOT, 1);
    ESP_LOGI(TAG, "SELFBOOT=HIGH");
    return ESP_OK;
#else
    return ESP_ERR_NOT_SUPPORTED;
#endif
}