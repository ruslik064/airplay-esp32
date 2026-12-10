// SPDX-FileCopyrightText: 2026 airplay-esp32 contributors
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file board.c
 * @brief ESP32-S3 Generic board implementation
 */

#include "iot_board.h"

#include "driver/gpio.h"
#include "esp_log.h"
#include "driver/i2c_master.h"

static const char TAG[] = "ESP32S3-Generic";
static i2c_master_bus_handle_t s_i2c_disp_bus = NULL;
static bool s_board_initialized = false;

#if defined(CONFIG_MUTE_GPIO) && CONFIG_MUTE_GPIO >= 0
static esp_err_t init_mute_gpio(void) {
  gpio_config_t io_conf = {
      .pin_bit_mask = (1ULL << CONFIG_MUTE_GPIO),
      .mode = GPIO_MODE_OUTPUT,
      .pull_up_en = GPIO_PULLUP_DISABLE,
      .pull_down_en = GPIO_PULLDOWN_DISABLE,
      .intr_type = GPIO_INTR_DISABLE,
  };
  esp_err_t err = gpio_config(&io_conf);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "Failed to configure mute GPIO: %s", esp_err_to_name(err));
    return err;
  }

  gpio_set_level(CONFIG_MUTE_GPIO, !CONFIG_MUTE_GPIO_LEVEL);

  ESP_LOGI(TAG, "Mute GPIO %d initialized (active %s, init %s)",
           CONFIG_MUTE_GPIO, CONFIG_MUTE_GPIO_LEVEL ? "high" : "low",
           CONFIG_MUTE_GPIO_LEVEL ? "low" : "high");
  return ESP_OK;
}
#endif

const char *iot_board_get_info(void) {
  return BOARD_NAME;
}

esp_err_t iot_board_init(void) {
  if (s_board_initialized) {
    ESP_LOGW(TAG, "Board already initialized");
    return ESP_OK;
  }

#if defined(CONFIG_MUTE_GPIO) && CONFIG_MUTE_GPIO >= 0
  esp_err_t mute_err = init_mute_gpio();
  if (mute_err != ESP_OK) {
    return mute_err;
  }
#endif

#if defined(CONFIG_DISPLAY_BUS_I2C)
  i2c_master_bus_config_t cfg = {
      .i2c_port = I2C_NUM_0,
      .sda_io_num = CONFIG_DISPLAY_I2C_SDA,
      .scl_io_num = CONFIG_DISPLAY_I2C_SCL,
      .clk_source = I2C_CLK_SRC_DEFAULT,
      .glitch_ignore_cnt = 7,
      .flags.enable_internal_pullup = true,
  };
  esp_err_t i2c_err = i2c_new_master_bus(&cfg, &s_i2c_disp_bus);
  if (i2c_err != ESP_OK) {
    ESP_LOGE(TAG, "Display I2C bus failed: %s", esp_err_to_name(i2c_err));
    return i2c_err;
  }
  ESP_LOGI(TAG, "Display I2C bus ready: SDA=%d SCL=%d",
           CONFIG_DISPLAY_I2C_SDA, CONFIG_DISPLAY_I2C_SCL);
#endif

  s_board_initialized = true;
  ESP_LOGI(TAG, "Generic board initialized");
  return ESP_OK;
}

board_res_handle_t iot_board_get_handle(int id) {
  switch (id) {
#if defined(CONFIG_DISPLAY_BUS_I2C)
    case BOARD_I2C_DISP_ID:
      return (board_res_handle_t)s_i2c_disp_bus;
#endif
    default:
      return NULL;
  }
}

esp_err_t iot_board_deinit(void) {
#if defined(CONFIG_DISPLAY_BUS_I2C)
  if (s_i2c_disp_bus) {
    i2c_del_master_bus(s_i2c_disp_bus);
    s_i2c_disp_bus = NULL;
  }
#endif
  s_board_initialized = false;
  return ESP_OK;
}