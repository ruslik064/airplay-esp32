#pragma once

#include "sdkconfig.h"
#include <stdint.h>
#include <stdbool.h>

/* === Экраны === */
typedef enum {
    DISPLAY_SCREEN_MAIN = 0,
    DISPLAY_SCREEN_AIRPLAY,
    DISPLAY_SCREEN_TONE,
    DISPLAY_SCREEN_MENU,
    DISPLAY_SCREEN_INFO,
    DISPLAY_SCREEN_INPUT,
} display_screen_t;

/* Данные MAIN и INFO */
typedef struct {
    int   source;
    char  source_name[16];
    char  freq[16];
    char  res[8];
    bool  mute;
    bool  wifi_connected;
    char  ip[16];
    bool  airplay_playing;
    bool  airplay_active;     /* true — реальная AirPlay-сессия, показывать AIRPLAY/44100/16 */
} display_main_data_t;

/* Данные MENU — variant B: одна готовая строка "1. INPUT" */
typedef struct {
    char  text[24];
    char  hint[24];
} display_menu_data_t;

/* Данные TONE — variant B: одно поле + значение */
typedef struct {
    char  field_name[16];   /* "TREBLE", "BASS", "BOOST", "LOUDNESS" */
    char  value_text[8];    /* "+1", "-2", "ON", "OFF" */
    bool  configured;
} display_tone_data_t;

/* Данные INPUT — preview источника */
typedef struct {
    bool  configured;
    char  label[20];        /* "OPTICAL" или "Source not config" */
} display_input_data_t;

#ifdef CONFIG_DISPLAY_ENABLED

void display_init(void *bus);
void display_show_screen(display_screen_t screen);

void display_set_main(const display_main_data_t *data);
void display_set_tone(const display_tone_data_t *data);
void display_set_menu(const display_menu_data_t *data);
void display_set_input(const display_input_data_t *data);

typedef enum {
    DISPLAY_OVL_NONE = 0,
    DISPLAY_OVL_VOL_PLUS,
    DISPLAY_OVL_VOL_MINUS,
    DISPLAY_OVL_MUTE_ON,
    DISPLAY_OVL_MUTE_OFF,
} display_overlay_t;

void display_show_overlay(display_overlay_t overlay);

#else

static inline void display_init(void *bus) { (void)bus; }
static inline void display_show_screen(display_screen_t s) { (void)s; }
static inline void display_set_main(const display_main_data_t *d) { (void)d; }
static inline void display_set_tone(const display_tone_data_t *d) { (void)d; }
static inline void display_set_menu(const display_menu_data_t *d) { (void)d; }
static inline void display_set_input(const display_input_data_t *d) { (void)d; }
static inline void display_show_overlay(display_overlay_t o) { (void)o; }

#endif