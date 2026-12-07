#include "dsp_bridge.h"
#include "driver/gpio.h"
#include "sdkconfig.h"
#include "esp_log.h"

#define TAG "selfboot"

#if CONFIG_DSP_BRIDGE_PIN_SELFBOOT >= 0

static bool s_is_low = false;

static esp_err_t ensure_output(void)
{
    gpio_config_t cfg = {
        .pin_bit_mask = 1ULL << CONFIG_DSP_BRIDGE_PIN_SELFBOOT,
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    return gpio_config(&cfg);
}

esp_err_t dsp_selfboot_init(void)
{
    esp_err_t r = ensure_output();
    if (r != ESP_OK) return r;
    gpio_set_level(CONFIG_DSP_BRIDGE_PIN_SELFBOOT, 1);
    s_is_low = false;
    ESP_LOGI(TAG, "init: SELFBOOT=HIGH (GPIO=%d)", CONFIG_DSP_BRIDGE_PIN_SELFBOOT);
    return ESP_OK;
}

esp_err_t dsp_selfboot_start(void)
{
    esp_err_t r = ensure_output();
    if (r != ESP_OK) return r;
    gpio_set_level(CONFIG_DSP_BRIDGE_PIN_SELFBOOT, 0);
    s_is_low = true;
    ESP_LOGW(TAG, "SELFBOOT=LOW");
    return ESP_OK;
}

esp_err_t dsp_selfboot_stop(void)
{
    esp_err_t r = ensure_output();
    if (r != ESP_OK) return r;
    gpio_set_level(CONFIG_DSP_BRIDGE_PIN_SELFBOOT, 1);
    s_is_low = false;
    ESP_LOGW(TAG, "SELFBOOT=HIGH");
    return ESP_OK;
}

bool dsp_selfboot_is_active(void)
{
    return s_is_low;
}

#else
esp_err_t dsp_selfboot_init(void)      { return ESP_ERR_NOT_SUPPORTED; }
esp_err_t dsp_selfboot_start(void)     { return ESP_ERR_NOT_SUPPORTED; }
esp_err_t dsp_selfboot_stop(void)      { return ESP_ERR_NOT_SUPPORTED; }
bool      dsp_selfboot_is_active(void) { return false; }
#endif