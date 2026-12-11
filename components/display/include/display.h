// SPDX-FileCopyrightText: 2026 airplay-esp32 contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "sdkconfig.h"
#include <stdint.h>
#include <stdbool.h>

#ifdef CONFIG_DISPLAY_ENABLED

/* === Экраны === */
typedef enum {
    DISPLAY_SCREEN_MAIN = 0,   /* source + freq + res + wifi */
    DISPLAY_SCREEN_AIRPLAY,    /* metadata + progress (авто при playing) */
    DISPLAY_SCREEN_TONE,       /* bass / treble / boost / loudness */
    DISPLAY_SCREEN_MENU,       /* главное меню */
    DISPLAY_SCREEN_INFO,       /* Wi-Fi + DSP + AirPlay статус */
} display_screen_t;

/* Данные MAIN и INFO */
typedef struct {
    int   source;
    char  source_name[16];     /* "REFLEX", "AIRPLAY", "INPUT 0" */
    char  freq[16];            /* из reflex_uart */
    char  res[8];              /* из reflex_uart */
    bool  mute;
    bool  wifi_connected;
    char  ip[16];
    bool  airplay_playing;     /* если true — MAIN рисует AirPlay-metadata */
} display_main_data_t;

/* Данные TONE */
typedef struct {
    int8_t  bass;
    int8_t  treble;
    int8_t  bass_min, bass_max;
    int8_t  treble_min, treble_max;
    bool    boost;
    bool    loudness;
    bool    boost_cfg;
    bool    loudness_cfg;
    uint8_t field;             /* 0=bass 1=treble 2=boost 3=loudness */
} display_tone_data_t;

/* Данные MENU */
#define DISPLAY_MENU_MAX_ITEMS 6
typedef struct {
    const char *items[DISPLAY_MENU_MAX_ITEMS];
    uint8_t     count;
    uint8_t     cursor;
} display_menu_data_t;

/* Инициализация (как было) */
void display_init(void *bus);

/* Управление экраном */
void display_show_screen(display_screen_t screen);

/* Обновление данных — вызывается из ui_manager */
void display_set_main(const display_main_data_t *data);
void display_set_tone(const display_tone_data_t *data);
void display_set_menu(const display_menu_data_t *data);

/* Кратковременный overlay "Vol+" / "Vol-" / "MUTE" (2 секунды) */
typedef enum {
    DISPLAY_OVL_NONE = 0,
    DISPLAY_OVL_VOL_PLUS,
    DISPLAY_OVL_VOL_MINUS,
    DISPLAY_OVL_MUTE_ON,
    DISPLAY_OVL_MUTE_OFF,
} display_overlay_t;

void display_show_overlay(display_overlay_t overlay);

#else  /* !CONFIG_DISPLAY_ENABLED */

static inline void display_init(void *bus) { (void)bus; }
static inline void display_show_screen(display_screen_t s) { (void)s; }
static inline void display_set_main(const display_main_data_t *d) { (void)d; }
static inline void display_set_tone(const display_tone_data_t *d) { (void)d; }
static inline void display_set_menu(const display_menu_data_t *d) { (void)d; }
static inline void display_show_overlay(display_overlay_t o) { (void)o; }

#endif