#include "ui_manager.h"
#include "sdkconfig.h"

#if CONFIG_UI_MANAGER_ENABLE

#include "display.h"
#include "ir_remote.h"
#include "dsp_control.h"
#include "reflex_uart.h"
//#include "wifi.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <string.h>
#include <stdio.h>

#define TAG "ui"

typedef enum {
    UI_STATE_MAIN = 0,
    UI_STATE_TONE,
    UI_STATE_MENU,
    UI_STATE_INFO,
} ui_state_t;

static ui_state_t s_state = UI_STATE_MAIN;
static uint8_t    s_tone_field = 0;
static uint8_t    s_menu_cursor = 0;
static uint32_t   s_last_input_ms = 0;
static ui_wifi_state_fn_t s_wifi_fn = NULL;

/* Меню: строки строятся динамически — должны жить всё время */
#define MENU_COUNT 4
static char s_menu_buf[MENU_COUNT][24];
static const char *s_menu_ptrs[MENU_COUNT] = {
    s_menu_buf[0], s_menu_buf[1], s_menu_buf[2], s_menu_buf[3],
};

static uint32_t now_ms(void)
{
    return (uint32_t)(xTaskGetTickCount() * portTICK_PERIOD_MS);
}

/* ================================================================
 *  Заполнение данных для дисплея
 * ================================================================ */
static void refresh_main_data(void) {
    dsp_values_t v = dsp_control_get_values();
    dsp_map_t    m = dsp_control_get_map();
    reflex_state_t r = reflex_get_state();

    display_main_data_t d = {0};

    d.source = v.source;
    if (dsp_enum_configured(&m.source) &&
        v.source >= 0 && v.source < m.source.count) {
        snprintf(d.source_name, sizeof(d.source_name), "%s",
                 m.source.labels[v.source]);
    } else {
        snprintf(d.source_name, sizeof(d.source_name), "MUSIC");
    }

    snprintf(d.freq, sizeof(d.freq), "%s", r.freq);
    snprintf(d.res,  sizeof(d.res),  "%s", r.res);

    d.mute = (v.mute != 0);

    if (s_wifi_fn) {
        d.wifi_connected = s_wifi_fn(d.ip, sizeof(d.ip));
    } else {
        d.wifi_connected = false;
        snprintf(d.ip, sizeof(d.ip), "---");
    }

    display_set_main(&d);
}

static void refresh_tone_data(void)
{
    dsp_values_t v = dsp_control_get_values();
    dsp_map_t    m = dsp_control_get_map();

    display_tone_data_t d = {0};

    if (dsp_param_configured(&m.bass)) {
        d.bass     = (int8_t)dsp_param_dsp_to_label(&m.bass, v.bass);
        d.bass_min = m.bass.label_min;
        d.bass_max = (int8_t)dsp_param_label_max(&m.bass);
    }
    if (dsp_param_configured(&m.treble)) {
        d.treble     = (int8_t)dsp_param_dsp_to_label(&m.treble, v.treble);
        d.treble_min = m.treble.label_min;
        d.treble_max = (int8_t)dsp_param_label_max(&m.treble);
    }
    d.boost_cfg    = dsp_param_configured(&m.boost);
    d.loudness_cfg = dsp_param_configured(&m.loudness);
    d.boost        = (v.boost != 0);
    d.loudness     = (v.loudness != 0);
    d.field        = s_tone_field;

    display_set_tone(&d);
}

static void refresh_menu_data(void) {
    dsp_values_t v = dsp_control_get_values();
    dsp_map_t    m = dsp_control_get_map();

    snprintf(s_menu_buf[0], sizeof(s_menu_buf[0]), "Tone Control");

    if (dsp_enum_configured(&m.source) &&
        v.source >= 0 && v.source < m.source.count) {
        snprintf(s_menu_buf[1], sizeof(s_menu_buf[1]), "%s",
                 m.source.labels[v.source]);
    } else {
        snprintf(s_menu_buf[1], sizeof(s_menu_buf[1]), "Input (n/a)");
    }
    snprintf(s_menu_buf[2], sizeof(s_menu_buf[2]), "Info");
    snprintf(s_menu_buf[3], sizeof(s_menu_buf[3]), "Back");

    display_menu_data_t d = {0};
    d.count  = MENU_COUNT;
    d.cursor = s_menu_cursor;
    for (int i = 0; i < MENU_COUNT; i++) d.items[i] = s_menu_ptrs[i];

    display_set_menu(&d);
}

static void refresh_for_screen(void)
{
    switch (s_state) {
    case UI_STATE_MAIN: refresh_main_data(); break;
    case UI_STATE_TONE: refresh_tone_data(); break;
    case UI_STATE_MENU: refresh_menu_data(); break;
    case UI_STATE_INFO: refresh_main_data(); break;
    }
}

/* ================================================================
 *  Пресеты звука
 * ================================================================ */
static void bass_step(int dir)
{
    dsp_map_t    m = dsp_control_get_map();
    dsp_values_t v = dsp_control_get_values();
    if (!dsp_param_configured(&m.bass)) return;
    int32_t next = v.bass + dir;
    if (next < m.bass.min) next = m.bass.min;
    if (next > m.bass.min + m.bass.count - 1)
        next = m.bass.min + m.bass.count - 1;
    dsp_control_set_bass(next);
}

static void treble_step(int dir)
{
    dsp_map_t    m = dsp_control_get_map();
    dsp_values_t v = dsp_control_get_values();
    if (!dsp_param_configured(&m.treble)) return;
    int32_t next = v.treble + dir;
    if (next < m.treble.min) next = m.treble.min;
    if (next > m.treble.min + m.treble.count - 1)
        next = m.treble.min + m.treble.count - 1;
    dsp_control_set_treble(next);
}

static void source_next(void) {
    dsp_map_t    m = dsp_control_get_map();
    dsp_values_t v = dsp_control_get_values();
    if (!dsp_enum_configured(&m.source)) return;
    int32_t next = v.source + 1;
    if (next >= (int32_t)m.source.count) next = 0;
    dsp_control_set_source(next);
}

/* ================================================================
 *  IR handler
 * ================================================================ */
void ui_on_ir(uint32_t code, bool is_repeat)
{
    s_last_input_ms = now_ms();

    /* Глобальные кнопки — работают на любом экране */
    switch (code) {
    case IR_CODE_CH_PLUS:
        reflex_vol_up();
        display_show_overlay(DISPLAY_OVL_VOL_PLUS);
        return;
    case IR_CODE_CH_MINUS:
        reflex_vol_down();
        display_show_overlay(DISPLAY_OVL_VOL_MINUS);
        return;
    case IR_CODE_MUTE:
        if (!is_repeat) {
            dsp_values_t v = dsp_control_get_values();
            bool new_mute = !v.mute;
            dsp_control_set_mute(new_mute ? 1 : 0);
            display_show_overlay(new_mute ? DISPLAY_OVL_MUTE_ON
                                          : DISPLAY_OVL_MUTE_OFF);
        }
        return;
    case IR_CODE_MODE:
        if (!is_repeat) source_next();
        return;
    case IR_CODE_PLAY_PAUSE:
        if (!is_repeat) reflex_play_pause();
        return;
    default:
        break;
    }

    /* Локальные кнопки — зависят от текущего экрана */
    switch (s_state) {
    case UI_STATE_MAIN:
        if (is_repeat) return;
        if (code == IR_CODE_MENU) {
            s_state = UI_STATE_MENU;
            s_menu_cursor = 0;
            display_show_screen(DISPLAY_SCREEN_MENU);
        } else if (code == IR_CODE_EQ || code == IR_CODE_BASS) {
            s_state = UI_STATE_TONE;
            s_tone_field = (code == IR_CODE_BASS) ? 0 : 0;
            display_show_screen(DISPLAY_SCREEN_TONE);
        } else if (code == IR_CODE_SCAN) {
            s_state = UI_STATE_INFO;
            display_show_screen(DISPLAY_SCREEN_INFO);
        }
        break;

    case UI_STATE_TONE:
        if (code == IR_CODE_EQ && !is_repeat) {
            s_tone_field = (s_tone_field + 1) & 3;
        } else if (code == IR_CODE_UP) {
            if (s_tone_field == 0) bass_step(+1);
            else if (s_tone_field == 1) treble_step(+1);
            else if (s_tone_field == 2 && !is_repeat) dsp_control_set_boost(1);
            else if (s_tone_field == 3 && !is_repeat) dsp_control_set_loudness(1);
        } else if (code == IR_CODE_DOWN) {
            if (s_tone_field == 0) bass_step(-1);
            else if (s_tone_field == 1) treble_step(-1);
            else if (s_tone_field == 2 && !is_repeat) dsp_control_set_boost(0);
            else if (s_tone_field == 3 && !is_repeat) dsp_control_set_loudness(0);
        } else if ((code == IR_CODE_LEFT || code == IR_CODE_MENU) && !is_repeat) {
            s_state = UI_STATE_MAIN;
            display_show_screen(DISPLAY_SCREEN_MAIN);
        }
        break;

    case UI_STATE_MENU:
        if (code == IR_CODE_UP && !is_repeat) {
            s_menu_cursor = (s_menu_cursor + MENU_COUNT - 1) % MENU_COUNT;
        } else if (code == IR_CODE_DOWN && !is_repeat) {
            s_menu_cursor = (s_menu_cursor + 1) % MENU_COUNT;
        } else if (code == IR_CODE_RIGHT && !is_repeat) {
            switch (s_menu_cursor) {
            case 0:
                s_state = UI_STATE_TONE;
                display_show_screen(DISPLAY_SCREEN_TONE);
                break;
            case 1:
                source_next();
                break;
            case 2:
                s_state = UI_STATE_INFO;
                display_show_screen(DISPLAY_SCREEN_INFO);
                break;
            case 3:
                s_state = UI_STATE_MAIN;
                display_show_screen(DISPLAY_SCREEN_MAIN);
                break;
            }
        } else if ((code == IR_CODE_LEFT || code == IR_CODE_MENU) && !is_repeat) {
            s_state = UI_STATE_MAIN;
            display_show_screen(DISPLAY_SCREEN_MAIN);
        }
        break;

    case UI_STATE_INFO:
        if ((code == IR_CODE_LEFT || code == IR_CODE_MENU) && !is_repeat) {
            s_state = UI_STATE_MAIN;
            display_show_screen(DISPLAY_SCREEN_MAIN);
        }
        break;
    }
}

/* ================================================================
 *  Фоновая задача: обновление данных + авто-возврат
 * ================================================================ */
static void ui_task(void *arg)
{
    (void)arg;
    TickType_t last = xTaskGetTickCount();

    for (;;) {
        refresh_for_screen();

#if CONFIG_UI_MANAGER_RETURN_TO_MAIN_MS > 0
        if (s_state != UI_STATE_MAIN &&
            now_ms() - s_last_input_ms > CONFIG_UI_MANAGER_RETURN_TO_MAIN_MS) {
            s_state = UI_STATE_MAIN;
            display_show_screen(DISPLAY_SCREEN_MAIN);
        }
#endif

        vTaskDelayUntil(&last, pdMS_TO_TICKS(200));
    }
}

esp_err_t ui_manager_init(ui_wifi_state_fn_t wifi_fn)
{
    s_wifi_fn = wifi_fn;
    s_last_input_ms = now_ms();
    s_state = UI_STATE_MAIN;
    display_show_screen(DISPLAY_SCREEN_MAIN);
    xTaskCreate(ui_task, "ui_task", 4096, NULL, 3, NULL);
    ESP_LOGI(TAG, "UI manager started");
    return ESP_OK;
}

#else  /* CONFIG_UI_MANAGER_ENABLE */

esp_err_t ui_manager_init(ui_wifi_state_fn_t wifi_fn)
{ (void)wifi_fn; return ESP_ERR_NOT_SUPPORTED; }
void ui_on_ir(uint32_t code, bool is_repeat) { (void)code; (void)is_repeat; }

#endif