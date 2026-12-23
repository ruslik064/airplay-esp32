#include "ui_manager.h"
#include "sdkconfig.h"

#if CONFIG_UI_MANAGER_ENABLE

#include "display.h"
#include "ir_remote.h"
#include "dsp_control.h"
#include "reflex_uart.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <string.h>
#include <stdio.h>


#define TAG "ui"

#define UI_STACK_DEPTH 6

typedef enum {
    UI_STATE_MAIN = 0,
    UI_STATE_MENU,
    UI_STATE_INPUT,
    UI_STATE_AIRPLAY,
    UI_STATE_WIFI,
    UI_STATE_TONE,
    UI_STATE_FORGET_CONFIRM,
} ui_state_t;

static ui_wifi_state_fn_t s_wifi_fn = NULL;
static ui_transport_ops_t s_transport_ops = {0};
static ui_forget_wifi_fn_t s_forget_wifi_fn = NULL;
static bool transport_is_airplay_active(void);

static ui_state_t s_state         = UI_STATE_MAIN;
static ui_state_t s_stack[UI_STACK_DEPTH];
static uint8_t    s_stack_top     = 0;
static uint8_t    s_menu_cursor   = 0;   /* 0..2 */
static uint8_t    s_tone_field    = 0;   /* 0=TREBLE 1=BASS 2=BOOST 3=LOUDNESS */
static uint8_t    s_input_preview = 0;
static uint32_t   s_last_input_ms = 0;

/* AirPlay auto-switch source state */
static bool       s_airplay_was_active      = false;
static int32_t    s_pre_airplay_source      = -1;
static bool       s_user_overrode_airplay   = false;

static uint32_t now_ms(void) {
    return (uint32_t)(xTaskGetTickCount() * portTICK_PERIOD_MS);
}

static display_screen_t screen_from_state(ui_state_t s) {
    switch (s) {
    case UI_STATE_MAIN:    return DISPLAY_SCREEN_MAIN;
    case UI_STATE_MENU:    return DISPLAY_SCREEN_MENU;
    case UI_STATE_INPUT:   return DISPLAY_SCREEN_INPUT;
    case UI_STATE_AIRPLAY: return DISPLAY_SCREEN_AIRPLAY;
    case UI_STATE_WIFI:    return DISPLAY_SCREEN_INFO;
    case UI_STATE_TONE:           return DISPLAY_SCREEN_TONE;
    case UI_STATE_FORGET_CONFIRM: return DISPLAY_SCREEN_MENU;
    }
    return DISPLAY_SCREEN_MAIN;
}

/* Пуш: сохранить текущее состояние в стек и перейти в новое */
static void ui_push(ui_state_t new_state) {
    if (s_stack_top < UI_STACK_DEPTH) {
        s_stack[s_stack_top++] = s_state;
    }
    s_state = new_state;
    display_show_screen(screen_from_state(new_state));
}

/* Поп: вернуться на предыдущий уровень. Если стек пуст — MAIN. */
static void ui_pop(void) {
    if (s_stack_top > 0) {
        s_state = s_stack[--s_stack_top];
    } else {
        s_state = UI_STATE_MAIN;
    }
    display_show_screen(screen_from_state(s_state));
}

/* Сброс на MAIN (для init и auto-return) */
static void ui_reset_to_main(void) {
    s_stack_top = 0;
    s_state = UI_STATE_MAIN;
    display_show_screen(DISPLAY_SCREEN_MAIN);
}

/* ================================================================
 *  Данные для рендеров
 * ================================================================ */

static void refresh_main_data(void)
{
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

    d.airplay_active = transport_is_airplay_active();

    display_set_main(&d);
}

static void refresh_menu_data(void)
{
    static const char *items[4] = { "INPUT", "AIRPLAY", "WIFI", "FORGET NET" };
    display_menu_data_t d = {0};
    snprintf(d.text, sizeof(d.text), "%u. %s",
             (unsigned)(s_menu_cursor + 1), items[s_menu_cursor]);
    display_set_menu(&d);
}

static void refresh_forget_confirm_data(void)
{
    display_menu_data_t d = {0};
    snprintf(d.text, sizeof(d.text), "FORGET NET?");
    snprintf(d.hint, sizeof(d.hint), "PLAY=YES  SCAN=NO");
    display_set_menu(&d);
}

static void refresh_input_data(void)
{
    dsp_map_t m = dsp_control_get_map();
    display_input_data_t d = {0};
    if (!dsp_enum_configured(&m.source)) {
        d.configured = false;
        snprintf(d.label, sizeof(d.label), "Source not config");
    } else {
        d.configured = true;
        uint8_t idx = s_input_preview;
        if (idx >= m.source.count) idx = 0;
        snprintf(d.label, sizeof(d.label), "%s", m.source.labels[idx]);
    }
    display_set_input(&d);
}

static void refresh_tone_data(void)
{
    dsp_values_t v = dsp_control_get_values();
    dsp_map_t    m = dsp_control_get_map();

    display_tone_data_t d = {0};

    switch (s_tone_field) {
    case 0: /* TREBLE */
        snprintf(d.field_name, sizeof(d.field_name), "TREBLE");
        if (dsp_param_configured(&m.treble)) {
            d.configured = true;
            int32_t lbl = dsp_param_dsp_to_label(&m.treble, v.treble);
            snprintf(d.value_text, sizeof(d.value_text), "%+ld", (long)lbl);
        }
        break;
    case 1: /* BASS */
        snprintf(d.field_name, sizeof(d.field_name), "BASS");
        if (dsp_param_configured(&m.bass)) {
            d.configured = true;
            int32_t lbl = dsp_param_dsp_to_label(&m.bass, v.bass);
            snprintf(d.value_text, sizeof(d.value_text), "%+ld", (long)lbl);
        }
        break;
    case 2: /* BOOST */
        snprintf(d.field_name, sizeof(d.field_name), "BOOST");
        if (dsp_param_configured(&m.boost)) {
            d.configured = true;
            snprintf(d.value_text, sizeof(d.value_text), "%s",
                     v.boost ? "ON" : "OFF");
        }
        break;
    case 3: /* LOUDNESS */
        snprintf(d.field_name, sizeof(d.field_name), "LOUD");
        if (dsp_param_configured(&m.loudness)) {
            d.configured = true;
            snprintf(d.value_text, sizeof(d.value_text), "%s",
                     v.loudness ? "ON" : "OFF");
        }
        break;
    }
    display_set_tone(&d);
}

static void refresh_wifi_data(void)
{
    refresh_main_data();
}

static void refresh_for_screen(void)
{
    switch (s_state) {
    case UI_STATE_MAIN:    refresh_main_data();  break;
    case UI_STATE_MENU:    refresh_menu_data();  break;
    case UI_STATE_INPUT:   refresh_input_data(); break;
    case UI_STATE_AIRPLAY: break;
    case UI_STATE_WIFI:    refresh_wifi_data();  break;
    case UI_STATE_TONE:           refresh_tone_data();          break;
    case UI_STATE_FORGET_CONFIRM: refresh_forget_confirm_data(); break;
    }
}

/* ================================================================
 *  Глобальные действия
 * ================================================================ */

static void source_next(void)
{
    dsp_map_t    m = dsp_control_get_map();
    dsp_values_t v = dsp_control_get_values();
    if (!dsp_enum_configured(&m.source)) return;
    int32_t next = v.source + 1;
    if (next >= (int32_t)m.source.count) next = 0;
    dsp_control_set_source(next);
}

static void transport_play_pause(void)
{
    if (s_transport_ops.play_pause) s_transport_ops.play_pause();
}

static void transport_next(void)
{
    if (s_transport_ops.next) s_transport_ops.next();
}

static void transport_prev(void)
{
    if (s_transport_ops.prev) s_transport_ops.prev();
}

static bool transport_is_airplay_active(void)
{
    return s_transport_ops.is_airplay_active
           ? s_transport_ops.is_airplay_active()
           : false;
}



static void tone_adjust(int dir)
{
    dsp_map_t    m = dsp_control_get_map();
    dsp_values_t v = dsp_control_get_values();
    switch (s_tone_field) {
    case 0: /* TREBLE */
        if (dsp_param_configured(&m.treble)) {
            int32_t next = v.treble + dir;
            if (next < m.treble.min) next = m.treble.min;
            if (next > m.treble.min + m.treble.count - 1)
                next = m.treble.min + m.treble.count - 1;
            dsp_control_set_treble(next);
        }
        break;
    case 1: /* BASS */
        if (dsp_param_configured(&m.bass)) {
            int32_t next = v.bass + dir;
            if (next < m.bass.min) next = m.bass.min;
            if (next > m.bass.min + m.bass.count - 1)
                next = m.bass.min + m.bass.count - 1;
            dsp_control_set_bass(next);
        }
        break;
    case 2: /* BOOST */
        if (dsp_param_configured(&m.boost)) {
            dsp_control_set_boost(dir > 0 ? 1 : 0);
        }
        break;
    case 3: /* LOUDNESS */
        if (dsp_param_configured(&m.loudness)) {
            dsp_control_set_loudness(dir > 0 ? 1 : 0);
        }
        break;
    }
}

/* ================================================================
 *  IR handler
 * ================================================================ */

void ui_on_ir(uint32_t code, bool is_repeat)
{
    s_last_input_ms = now_ms();

    /* === Глобальные === */
          if (code == IR_CODE_CH_PLUS) {
        if (transport_is_airplay_active()) {
            if (s_transport_ops.volume_up) s_transport_ops.volume_up();
        } else {
            reflex_vol_up();
        }
        display_show_overlay(DISPLAY_OVL_VOL_PLUS);
        return;
    }
    if (code == IR_CODE_CH_MINUS) {
        if (transport_is_airplay_active()) {
            if (s_transport_ops.volume_down) s_transport_ops.volume_down();
        } else {
            reflex_vol_down();
        }
        display_show_overlay(DISPLAY_OVL_VOL_MINUS);
        return;
    }
    if (code == IR_CODE_MUTE && !is_repeat) {
        dsp_values_t v = dsp_control_get_values();
        bool new_mute = !v.mute;
        dsp_control_set_mute(new_mute ? 1 : 0);
        display_show_overlay(new_mute ? DISPLAY_OVL_MUTE_ON
                                      : DISPLAY_OVL_MUTE_OFF);
        return;
    }
    if (code == IR_CODE_MODE && !is_repeat) {
        source_next();
        return;
    }

    /* === Локальные === */
    switch (s_state) {
            case UI_STATE_MAIN:
        if (is_repeat) return;
        if (code == IR_CODE_MENU) {
            s_menu_cursor = 0;
            ui_push(UI_STATE_MENU);
        } else if (code == IR_CODE_EQ) {
            s_tone_field = 1;
            ui_push(UI_STATE_TONE);
                } else if (code == IR_CODE_PLAY_PAUSE) {
            if (transport_is_airplay_active()) transport_play_pause();
            else                                reflex_play_pause();
        } else if (code == IR_CODE_RIGHT) {
            if (transport_is_airplay_active()) transport_next();
            else                                reflex_next();
        } else if (code == IR_CODE_LEFT) {
            if (transport_is_airplay_active()) transport_prev();
            else                                reflex_prev();
        }
        break;

    case UI_STATE_MENU:
        if (is_repeat) return;
                if (code == IR_CODE_UP) {
            s_menu_cursor = (s_menu_cursor + 3) % 4;
        } else if (code == IR_CODE_DOWN) {
            s_menu_cursor = (s_menu_cursor + 1) % 4;
        } else if (code == IR_CODE_PLAY_PAUSE) {
            switch (s_menu_cursor) {
            case 0:
                s_input_preview = dsp_control_get_values().source;
                ui_push(UI_STATE_INPUT);
                break;
            case 1:
                ui_push(UI_STATE_AIRPLAY);
                break;
            case 2:
                ui_push(UI_STATE_WIFI);
                break;
            case 3:
                ui_push(UI_STATE_FORGET_CONFIRM);
                break;
            }
        } else if (code == IR_CODE_SCAN || code == IR_CODE_MENU) {
            ui_pop();
        } else if (code == IR_CODE_EQ) {
            s_tone_field = 1;
            ui_push(UI_STATE_TONE);
        }
        break;

    case UI_STATE_INPUT: {
        if (is_repeat) return;
        dsp_map_t m = dsp_control_get_map();
        bool cfg = dsp_enum_configured(&m.source);
        if (code == IR_CODE_UP) {
            if (cfg) {
                if (s_input_preview == 0) s_input_preview = m.source.count - 1;
                else s_input_preview--;
            }
        } else if (code == IR_CODE_DOWN) {
            if (cfg) {
                s_input_preview++;
                if (s_input_preview >= m.source.count) s_input_preview = 0;
            }
        } else if (code == IR_CODE_PLAY_PAUSE) {
            if (cfg) dsp_control_set_source(s_input_preview);
        } else if (code == IR_CODE_SCAN || code == IR_CODE_MENU) {
            ui_pop();
        } else if (code == IR_CODE_EQ) {
            s_tone_field = 1;
            ui_push(UI_STATE_TONE);
        }
        break;
    }

        case UI_STATE_AIRPLAY:
        if (is_repeat) return;
        if (code == IR_CODE_PLAY_PAUSE) {
            transport_play_pause();
        } else if (code == IR_CODE_RIGHT) {
            transport_next();
        } else if (code == IR_CODE_LEFT) {
            transport_prev();
        } else if (code == IR_CODE_SCAN || code == IR_CODE_MENU) {
            ui_pop();
        } else if (code == IR_CODE_EQ) {
            s_tone_field = 1;
            ui_push(UI_STATE_TONE);
        }
        break;

    case UI_STATE_WIFI:
        if (is_repeat) return;
        if (code == IR_CODE_SCAN || code == IR_CODE_MENU) {
            ui_pop();
        } else if (code == IR_CODE_EQ) {
            s_tone_field = 1;
            ui_push(UI_STATE_TONE);
        }
        break;

    case UI_STATE_FORGET_CONFIRM:
        if (is_repeat) return;
        if (code == IR_CODE_PLAY_PAUSE) {
            ESP_LOGW(TAG, "Forgetting WiFi credentials via IR");
            if (s_forget_wifi_fn) {
                s_forget_wifi_fn();   /* clears + restart, never returns */
            } else {
                ESP_LOGE(TAG, "forget_wifi_fn not set");
            }
        } else if (code == IR_CODE_SCAN || code == IR_CODE_MENU) {
            ui_pop();   /* назад в MENU, пункт 4 остаётся */
        }
        break;

        case UI_STATE_TONE:
        if (is_repeat) break;   /* все действия дискретные */
        if (code == IR_CODE_UP) {
            s_tone_field = (s_tone_field + 3) % 4;
        } else if (code == IR_CODE_DOWN) {
            s_tone_field = (s_tone_field + 1) % 4;
        } else if (code == IR_CODE_LEFT) {
            tone_adjust(-1);
        } else if (code == IR_CODE_RIGHT) {
            tone_adjust(+1);
        } else if (code == IR_CODE_SCAN || code == IR_CODE_MENU) {
            ui_pop();
        } else if (code == IR_CODE_EQ) {
            ui_pop();
        }
        break;
    }
}

/* ================================================================
 *  Фоновая задача
 * ================================================================ */

static void ui_task(void *arg)
{
    (void)arg;
    TickType_t last = xTaskGetTickCount();

    for (;;) {
        /* === AirPlay auto-switch source === */
        bool airplay_now = transport_is_airplay_active();
        bool manual_changed = dsp_control_consume_manual_source_change();

        /* Если юзер вручную сменил source во время AirPlay — override */
        if (airplay_now && manual_changed) {
            s_user_overrode_airplay = true;
            ESP_LOGI(TAG, "Manual source change during AirPlay — override");
        }

        /* Восходящий фронт: AirPlay подключился */
        if (airplay_now && !s_airplay_was_active) {
            dsp_map_t m = dsp_control_get_map();
            dsp_values_t v = dsp_control_get_values();
            if (m.source.airplay_index >= 0 &&
                m.source.airplay_index < (int8_t)m.source.count) {
                s_pre_airplay_source = v.source;
                s_user_overrode_airplay = false;
                if (v.source != (int32_t)m.source.airplay_index) {
                    dsp_control_set_source_ex(m.source.airplay_index, false);
                    ESP_LOGI(TAG, "AirPlay session → source '%s'",
                             m.source.labels[m.source.airplay_index]);
                }
            }
        }

        /* Нисходящий фронт: AirPlay отключился */
        if (!airplay_now && s_airplay_was_active) {
            if (!s_user_overrode_airplay && s_pre_airplay_source >= 0) {
                dsp_control_set_source_ex(s_pre_airplay_source, true);
                ESP_LOGI(TAG, "AirPlay ended → source restored to %ld",
                         (long)s_pre_airplay_source);
            } else if (s_user_overrode_airplay) {
                ESP_LOGI(TAG, "AirPlay ended → keeping user-selected source");
            }
            s_pre_airplay_source = -1;
            s_user_overrode_airplay = false;
        }

        s_airplay_was_active = airplay_now;

        refresh_for_screen();

#if CONFIG_UI_MANAGER_RETURN_TO_MAIN_MS > 0
        if (s_state != UI_STATE_MAIN &&
            now_ms() - s_last_input_ms > CONFIG_UI_MANAGER_RETURN_TO_MAIN_MS) {
            ui_reset_to_main();
        }
#endif

        vTaskDelayUntil(&last, pdMS_TO_TICKS(200));
    }
}

esp_err_t ui_manager_init(ui_wifi_state_fn_t wifi_fn,
                          const ui_transport_ops_t *ops,
                          ui_forget_wifi_fn_t forget_wifi_fn)
{
    s_wifi_fn = wifi_fn;
    if (ops) s_transport_ops = *ops;
    s_forget_wifi_fn = forget_wifi_fn;
    s_last_input_ms = now_ms();
    ui_reset_to_main();
    xTaskCreate(ui_task, "ui_task", 4096, NULL, 3, NULL);
    ESP_LOGI(TAG, "UI manager started");
    return ESP_OK;
}

#else

esp_err_t ui_manager_init(ui_wifi_state_fn_t wifi_fn,
                          const ui_transport_ops_t *ops,
                          ui_forget_wifi_fn_t forget_wifi_fn)
{ (void)wifi_fn; (void)ops; (void)forget_wifi_fn; return ESP_ERR_NOT_SUPPORTED; }
void ui_on_ir(uint32_t code, bool is_repeat) { (void)code; (void)is_repeat; }

#endif