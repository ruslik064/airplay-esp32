// SPDX-FileCopyrightText: 2026 airplay-esp32 contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "display.h"
#include "playback_events.h"

#include "u8g2.h"
#include "u8g2_esp32_hal.h"

#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include <stdio.h>
#include <string.h>
#include <math.h>

static const char *TAG = "display";

static display_screen_t    s_screen = DISPLAY_SCREEN_MAIN;
static display_overlay_t   s_overlay = DISPLAY_OVL_NONE;
static uint32_t            s_overlay_until_ms = 0;

static display_main_data_t s_main_data;
static display_tone_data_t s_tone_data;
static display_menu_data_t s_menu_data;
static display_input_data_t s_input_data;

static portMUX_TYPE s_ui_mux = portMUX_INITIALIZER_UNLOCKED;

// ============================================================================
// Display state (protected by copy-on-event, read by render task)
// ============================================================================

typedef enum {
  DISPLAY_STATE_STANDBY,
  DISPLAY_STATE_CONNECTED,
  DISPLAY_STATE_PLAYING,
  DISPLAY_STATE_PAUSED,
} display_state_t;

static u8g2_t s_u8g2;

// Written from whichever task emits the RTSP event (RTSP server, Bluedroid
// AVRCP callback, button action task, DACP client), read by the render task.
static portMUX_TYPE s_display_mux = portMUX_INITIALIZER_UNLOCKED;

static struct {
  char title[METADATA_STRING_MAX];
  char artist[METADATA_STRING_MAX];
  char album[METADATA_STRING_MAX];
  uint32_t duration_secs;
  uint32_t position_secs;
  display_state_t state;
  bool dirty;           // set by event callback, cleared by render
  int64_t sync_time_us; // esp_timer_get_time() when position was last synced
  int64_t standby_since_us; // esp_timer_get_time() when STANDBY was entered
} s_display;

// Consistent copy of s_display taken once per frame, so widths measured for a
// string always match the string that then gets drawn.
typedef struct {
  char title[METADATA_STRING_MAX];
  char artist[METADATA_STRING_MAX];
  char album[METADATA_STRING_MAX];
  uint32_t duration_secs;
  uint32_t position_secs;
  display_state_t state;
} display_snapshot_t;

// Scroll configuration. The interval is picked so the step lands on a whole
// pixel; a fractional step quantises and reads as jitter.
#define SCROLL_PX_PER_SEC  25  // 3 px per frame at the interval below
#define SCROLL_GAP_PX      30  // pixel gap before text wraps
#define SCROLL_PAUSE_TICKS 3   // pause before scrolling restarts
#define SCROLL_INTERVAL_MS 120 // render interval during active scroll
#define PAUSE_INDICATOR_W  14  // reserved width for "||" + gap

#if defined(CONFIG_DISPLAY_HEIGHT_32)
#define NUM_SCROLL_LINES 1
#else
#define NUM_SCROLL_LINES 3
#endif

static struct {
  int offset[NUM_SCROLL_LINES];
  int pause_ticks[NUM_SCROLL_LINES];
  int step;    // pixels to advance this frame
  bool active; // true if any line is scrolling
} s_scroll;

// Advance on elapsed time, not per frame, so a late frame steps further rather
// than scrolling slower.
static void scroll_tick(void) {
  static int64_t last_us;
  static int carry_subpx;

  const int64_t now = esp_timer_get_time();
  const int64_t interval_us = (int64_t)SCROLL_INTERVAL_MS * 1000;
  int64_t dt = (last_us == 0) ? interval_us : (now - last_us);
  last_us = now;
  if (dt > 4 * interval_us) {
    dt = 4 * interval_us; // resuming, not catching up
  }
  carry_subpx += (int)((dt * SCROLL_PX_PER_SEC * 256) / 1000000);
  s_scroll.step = carry_subpx / 256;
  carry_subpx -= s_scroll.step * 256;
}

static void scroll_reset(void) {
  memset(&s_scroll, 0, sizeof(s_scroll));
}

static void scroll_restart(void) {
  for (int i = 0; i < NUM_SCROLL_LINES; i++) {
    s_scroll.offset[i] = 0;
    s_scroll.pause_ticks[i] = SCROLL_PAUSE_TICKS;
  }
}

// ============================================================================
// Helpers
// ============================================================================

/**
 * Draw a separator bar in the gap between wrapped copies of the text.
 */
static void draw_scroll_separator(u8g2_t *u8g2, int x, int y) {
  int ascent = u8g2_GetAscent(u8g2);
  int h = ascent;
  u8g2_DrawVLine(u8g2, x, y - h + 1, h);
}

/**
 * Draw a text line with continuous horizontal scrolling when content exceeds
 * max_w.  The text wraps seamlessly: a vertical bar separator and the text's
 * beginning scroll in from the right before the end scrolls off the left,
 * creating a smooth loop with no snap-back.
 */
static void draw_scrolling_line(u8g2_t *u8g2, int idx, int y, const char *str,
                                int max_w) {
  if (!str || !str[0]) {
    return;
  }

  int text_w = u8g2_GetUTF8Width(u8g2, str);

  if (text_w <= max_w) {
    u8g2_DrawUTF8(u8g2, 0, y, str);
    s_scroll.offset[idx] = 0;
    return;
  }

  // Total loop length: text + gap (the gap holds the separator bar)
  int loop_w = text_w + SCROLL_GAP_PX;

  s_scroll.active = true;
  int ascent = u8g2_GetAscent(u8g2);
  int descent = u8g2_GetDescent(u8g2);
  u8g2_SetClipWindow(u8g2, 0, y - ascent, max_w, y - descent + 1);

  int off = s_scroll.offset[idx];

  // Draw the primary copy
  u8g2_DrawUTF8(u8g2, -off, y, str);
  // Draw separator bar in the gap
  draw_scroll_separator(u8g2, text_w + SCROLL_GAP_PX / 2 - off, y);
  // Draw the wrapped copy (appears from the right)
  u8g2_DrawUTF8(u8g2, loop_w - off, y, str);

  u8g2_SetMaxClipWindow(u8g2);

  if (s_scroll.pause_ticks[idx] > 0) {
    s_scroll.pause_ticks[idx]--;
  } else {
    s_scroll.offset[idx] += s_scroll.step;
    if (s_scroll.offset[idx] >= loop_w) {
      s_scroll.offset[idx] -= loop_w;
    }
  }
}

/**
 * Draw the progress bar: [====>          ] with time on each side.
 */
/**
 * Get the estimated playback position based on wall-clock interpolation.
 * Caller must hold s_display_mux.
 */
static uint32_t estimated_position_locked(void) {
  uint32_t pos = s_display.position_secs;
  if (s_display.state == DISPLAY_STATE_PLAYING && s_display.sync_time_us > 0) {
    int64_t elapsed_us = esp_timer_get_time() - s_display.sync_time_us;
    uint32_t elapsed_secs = (uint32_t)(elapsed_us / 1000000);
    pos += elapsed_secs;
    if (s_display.duration_secs > 0 && pos > s_display.duration_secs) {
      pos = s_display.duration_secs;
    }
  }
  return pos;
}

static void draw_progress(u8g2_t *u8g2, int y, uint32_t pos, uint32_t dur) {
  char pos_str[8], dur_str[8];
  playback_format_time_mmss(pos, pos_str, sizeof(pos_str));
  playback_format_time_mmss(dur, dur_str, sizeof(dur_str));

  // Measure time string widths
  int pos_w = u8g2_GetUTF8Width(u8g2, pos_str);
  int dur_w = u8g2_GetUTF8Width(u8g2, dur_str);

  // Draw position time on the left
  u8g2_DrawUTF8(u8g2, 0, y, pos_str);
  // Draw duration time on the right
  u8g2_DrawUTF8(u8g2, 128 - dur_w, y, dur_str);

  // Progress bar between the time strings
  int bar_x = pos_w + 3;
  int bar_w = 128 - dur_w - 3 - bar_x;
  int bar_y = y - 5; // bar height ~5px, top-aligned to text baseline
  int bar_h = 5;

  if (bar_w > 0) {
    // Outline
    u8g2_DrawFrame(u8g2, bar_x, bar_y, bar_w, bar_h);
    // Fill proportional to position
    if (dur > 0 && pos <= dur) {
      int fill = (int)((uint64_t)(bar_w - 2) * pos / dur);
      if (fill > 0) {
        u8g2_DrawBox(u8g2, bar_x + 1, bar_y + 1, fill, bar_h - 2);
      }
    }
  }
}

// ============================================================================
// Rendering
// ============================================================================

static uint8_t s_shadow[1024];
static bool s_shadow_valid;

// Each tile row is a separate blocking I2C transfer, and waiting for those is
// most of a frame, so resend only the rows whose pixels moved.
static void send_dirty_rows(void) {
  const uint8_t *buf = u8g2_GetBufferPtr(&s_u8g2);
  const uint8_t tiles_w = u8g2_GetBufferTileWidth(&s_u8g2);
  const uint8_t tiles_h = u8g2_GetBufferTileHeight(&s_u8g2);
  const size_t row_bytes = (size_t)tiles_w * 8;
  const size_t total = row_bytes * tiles_h;
  const uint32_t errors_before = u8g2_esp32_i2c_error_count();

  if (total > sizeof(s_shadow)) {
    u8g2_SendBuffer(&s_u8g2);
    return;
  }

  if (!s_shadow_valid) {
    u8g2_SendBuffer(&s_u8g2);
  } else {
    uint8_t row = 0;
    while (row < tiles_h) {
      const size_t off = (size_t)row * row_bytes;
      if (memcmp(buf + off, s_shadow + off, row_bytes) == 0) {
        row++;
        continue;
      }
      const uint8_t first = row;
      while (row < tiles_h) {
        const size_t run = (size_t)row * row_bytes;
        if (memcmp(buf + run, s_shadow + run, row_bytes) == 0) {
          break;
        }
        row++;
      }
      u8g2_UpdateDisplayArea(&s_u8g2, 0, first, tiles_w,
                             (uint8_t)(row - first));
    }
  }

  // A dropped transfer leaves the panel showing something other than what was
  // sent, so keep the shadow invalid and repaint in full next frame rather
  // than recording rows that never landed as clean.
  if (u8g2_esp32_i2c_error_count() != errors_before) {
    s_shadow_valid = false;
    return;
  }

  memcpy(s_shadow, buf, total);
  s_shadow_valid = true;
}



// ============================================================================
// API: управление экранами и данными
// ============================================================================

static uint32_t now_ms(void) {
  return (uint32_t)(esp_timer_get_time() / 1000);
}

void display_show_screen(display_screen_t screen) {
  taskENTER_CRITICAL(&s_ui_mux);
  s_screen = screen;
  s_overlay = DISPLAY_OVL_NONE;
  taskEXIT_CRITICAL(&s_ui_mux);
  taskENTER_CRITICAL(&s_display_mux);
  s_display.dirty = true;
  taskEXIT_CRITICAL(&s_display_mux);
}

void display_set_main(const display_main_data_t *data) {
  if (!data) return;
  taskENTER_CRITICAL(&s_ui_mux);
  bool changed = (memcmp(&s_main_data, data, sizeof(*data)) != 0);
  s_main_data = *data;
  taskEXIT_CRITICAL(&s_ui_mux);
  if (changed) {
    taskENTER_CRITICAL(&s_display_mux);
    s_display.dirty = true;
    taskEXIT_CRITICAL(&s_display_mux);
  }
}

void display_set_tone(const display_tone_data_t *data) {
  if (!data) return;
  taskENTER_CRITICAL(&s_ui_mux);
  bool changed = (memcmp(&s_tone_data, data, sizeof(*data)) != 0);
  s_tone_data = *data;
  taskEXIT_CRITICAL(&s_ui_mux);
  if (changed) {
    taskENTER_CRITICAL(&s_display_mux);
    s_display.dirty = true;
    taskEXIT_CRITICAL(&s_display_mux);
  }
}

void display_set_menu(const display_menu_data_t *data) {
  if (!data) return;
  taskENTER_CRITICAL(&s_ui_mux);
  s_menu_data = *data;
  taskEXIT_CRITICAL(&s_ui_mux);
  taskENTER_CRITICAL(&s_display_mux);
  s_display.dirty = true;
  taskEXIT_CRITICAL(&s_display_mux);
}

void display_set_input(const display_input_data_t *data) {
  if (!data) return;
  taskENTER_CRITICAL(&s_ui_mux);
  bool changed = (memcmp(&s_input_data, data, sizeof(*data)) != 0);
  s_input_data = *data;
  taskEXIT_CRITICAL(&s_ui_mux);
  if (changed) {
    taskENTER_CRITICAL(&s_display_mux);
    s_display.dirty = true;
    taskEXIT_CRITICAL(&s_display_mux);
  }
}


void display_show_overlay(display_overlay_t overlay) {
  uint32_t until = now_ms() + 2000;       // ← сначала вычисляем
  taskENTER_CRITICAL(&s_ui_mux);
  s_overlay = overlay;
  s_overlay_until_ms = until;
  taskEXIT_CRITICAL(&s_ui_mux);
  taskENTER_CRITICAL(&s_display_mux);
  s_display.dirty = true;
  taskEXIT_CRITICAL(&s_display_mux);
}

// ============================================================================
// Рендеры экранов
// ============================================================================

static void draw_header(const char *title)
{
  if (title && title[0]) {
    u8g2_SetFont(&s_u8g2, u8g2_font_7x14B_tf);
    u8g2_DrawUTF8(&s_u8g2, 2, 13, title);
  }

  bool wifi_ok;
  taskENTER_CRITICAL(&s_ui_mux);
  wifi_ok = s_main_data.wifi_connected;
  taskEXIT_CRITICAL(&s_ui_mux);

  u8g2_SetDrawColor(&s_u8g2, 0);
  u8g2_DrawBox(&s_u8g2, 110, 0, 18, 16);
  u8g2_SetDrawColor(&s_u8g2, 1);

  if (wifi_ok) {
    u8g2_SetFont(&s_u8g2, u8g2_font_streamline_interface_essential_wifi_t);
    u8g2_DrawGlyph(&s_u8g2, 112, 15, 0x0030);
  }
  u8g2_DrawHLine(&s_u8g2, 0, 15, 128);
}

static void render_airplay_metadata(const display_snapshot_t *snap)
{
  draw_header("AIRPLAY");

  bool paused = (snap->state == DISPLAY_STATE_PAUSED);
  int disp_w = u8g2_GetDisplayWidth(&s_u8g2);
  int top_max_w = paused ? disp_w - PAUSE_INDICATOR_W : disp_w;

#if defined(CONFIG_DISPLAY_HEIGHT_32)
  char line[METADATA_STRING_MAX * 2 + 4];
  const char *title = snap->title[0] ? snap->title : "---";
  const char *artist = snap->artist[0] ? snap->artist : "";
  if (artist[0]) snprintf(line, sizeof(line), "%s - %s", title, artist);
  else           snprintf(line, sizeof(line), "%s", title);

  u8g2_SetFont(&s_u8g2, u8g2_font_6x13_tf);
  draw_scrolling_line(&s_u8g2, 0, 28, line, top_max_w);

  u8g2_SetFont(&s_u8g2, u8g2_font_5x8_tf);
  draw_progress(&s_u8g2, 42, snap->position_secs, snap->duration_secs);
#else
  u8g2_SetFont(&s_u8g2, u8g2_font_7x14B_tf);
  draw_scrolling_line(&s_u8g2, 0, 29,
                      snap->title[0] ? snap->title : "---", top_max_w);

  u8g2_SetFont(&s_u8g2, u8g2_font_6x13_tf);
  draw_scrolling_line(&s_u8g2, 1, 42,
                      snap->artist[0] ? snap->artist : "", disp_w);

  draw_scrolling_line(&s_u8g2, 2, 54,
                      snap->album[0] ? snap->album : "", disp_w);

  u8g2_SetFont(&s_u8g2, u8g2_font_5x8_tf);
  draw_progress(&s_u8g2, 63, snap->position_secs, snap->duration_secs);
#endif

  if (paused) {
    u8g2_SetFont(&s_u8g2, u8g2_font_5x8_tf);
    const char *p = "||";
    int w = u8g2_GetUTF8Width(&s_u8g2, p);
    u8g2_DrawUTF8(&s_u8g2, disp_w - w, 8, p);
  }
}



static void render_main(void)
{
    display_main_data_t d;
    taskENTER_CRITICAL(&s_ui_mux);
    d = s_main_data;
    taskEXIT_CRITICAL(&s_ui_mux);

     /* === ЖЁЛТАЯ ЗОНА (y = 0..15) — крупнее === */
    if (d.source_name[0]) {
        u8g2_SetFont(&s_u8g2, u8g2_font_7x14B_tf);
        u8g2_DrawUTF8(&s_u8g2, 2, 13, d.source_name);
    }

    /* Очищаем место справа под иконку на всю высоту полосы (18x16 px) */
    u8g2_SetDrawColor(&s_u8g2, 0);
    u8g2_DrawBox(&s_u8g2, 110, 0, 18, 16);
    u8g2_SetDrawColor(&s_u8g2, 1);

    if (d.wifi_connected) {
        u8g2_SetFont(&s_u8g2, u8g2_font_streamline_interface_essential_wifi_t);
        u8g2_DrawGlyph(&s_u8g2, 112, 15, 0x0030);
    }

    /* === СИНЯЯ ЗОНА (y = 16..63) === */

    if (d.mute) {
        /* Компактная инвертированная плашка по центру */
        const int bx = 36, by = 22, bw = 56, bh = 28;
        u8g2_DrawBox(&s_u8g2, bx, by, bw, bh);   /* белый фон */
        u8g2_SetDrawColor(&s_u8g2, 0);            /* чёрный текст */
        u8g2_SetFont(&s_u8g2, u8g2_font_10x20_tf);
        int w = u8g2_GetUTF8Width(&s_u8g2, "MUTE");
        u8g2_DrawUTF8(&s_u8g2, (128 - w) / 2, 43, "MUTE");
        u8g2_SetDrawColor(&s_u8g2, 1);
        return;
    }

if (d.airplay_active) {
        /* AirPlay-сессия активна: две строки в синей зоне */
        u8g2_SetFont(&s_u8g2, u8g2_font_luBS18_tr);
        u8g2_DrawUTF8(&s_u8g2, 4, 40, "AIRPLAY");
        u8g2_DrawUTF8(&s_u8g2, 4, 60, "44100Hz");
    } else {
        /* Частота */
        if (d.freq[0] != '\0') {
            u8g2_SetFont(&s_u8g2, u8g2_font_luBS18_tr);
            u8g2_uint_t w = u8g2_DrawUTF8(&s_u8g2, 4, 40, d.freq);
            u8g2_SetFont(&s_u8g2, u8g2_font_5x7_tf);
            u8g2_DrawUTF8(&s_u8g2, 4 + w + 3, 40, "Hz");
        }

        /* Битность */
        if (d.res[0] != '\0') {
            u8g2_SetFont(&s_u8g2, u8g2_font_luBS18_tr);
            u8g2_uint_t w = u8g2_DrawUTF8(&s_u8g2, 4, 60, d.res);
            u8g2_SetFont(&s_u8g2, u8g2_font_5x7_tf);
            u8g2_DrawUTF8(&s_u8g2, 4 + w + 3, 60, "bit");
        }
    }

}

static void render_tone(void)
{
  draw_header("TONE");

  display_tone_data_t d;
  taskENTER_CRITICAL(&s_ui_mux);
  d = s_tone_data;
  taskEXIT_CRITICAL(&s_ui_mux);

  if (!d.configured) {
    u8g2_SetFont(&s_u8g2, u8g2_font_7x14B_tf);
    const char *txt = "not config";
    int w = u8g2_GetUTF8Width(&s_u8g2, txt);
    int h = u8g2_GetAscent(&s_u8g2);
    u8g2_DrawUTF8(&s_u8g2, (128 - w) / 2, 42 + h / 2, txt);
    return;
  }

    /* Name — luBS18, baseline 34 → top ≈ 16 (ниже жёлтой, gap 1px) */
  u8g2_SetFont(&s_u8g2, u8g2_font_luBS18_tr);
  int w = u8g2_GetUTF8Width(&s_u8g2, d.field_name);
  u8g2_DrawUTF8(&s_u8g2, (128 - w) / 2, 34, d.field_name);

  /* Value — luBS18, baseline 58 → top ≈ 40 */
  w = u8g2_GetUTF8Width(&s_u8g2, d.value_text);
  u8g2_DrawUTF8(&s_u8g2, (128 - w) / 2, 58, d.value_text);
}

static void render_menu(void)
{
  draw_header("MENU");

  display_menu_data_t d;
  taskENTER_CRITICAL(&s_ui_mux);
  d = s_menu_data;
  taskEXIT_CRITICAL(&s_ui_mux);

  u8g2_SetFont(&s_u8g2, u8g2_font_10x20_tf);
  int w = u8g2_GetUTF8Width(&s_u8g2, d.text);
  int h = u8g2_GetAscent(&s_u8g2);
  u8g2_DrawUTF8(&s_u8g2, (128 - w) / 2, 38 + h / 2, d.text);

  if (d.hint[0]) {
    u8g2_SetFont(&s_u8g2, u8g2_font_5x7_tf);
    int hw = u8g2_GetUTF8Width(&s_u8g2, d.hint);
    u8g2_DrawUTF8(&s_u8g2, (128 - hw) / 2, 62, d.hint);
  }
}

static void render_info(void)
{
  draw_header("WIFI INFO");

  display_main_data_t d;
  taskENTER_CRITICAL(&s_ui_mux);
  d = s_main_data;
  taskEXIT_CRITICAL(&s_ui_mux);

  u8g2_SetFont(&s_u8g2, u8g2_font_7x14B_tf);
  char line[40];
  snprintf(line, sizeof(line), "WiFi: %s", d.wifi_connected ? "OK" : "DOWN");
  u8g2_DrawUTF8(&s_u8g2, 2, 30, line);
  snprintf(line, sizeof(line), "IP: %s", d.ip[0] ? d.ip : "---");
  u8g2_DrawUTF8(&s_u8g2, 2, 50, line);
}

static void render_input(void)
{
  draw_header("INPUT");

  display_input_data_t d;
  taskENTER_CRITICAL(&s_ui_mux);
  d = s_input_data;
  taskEXIT_CRITICAL(&s_ui_mux);

  u8g2_SetFont(&s_u8g2, u8g2_font_7x14B_tf);
  int w = u8g2_GetUTF8Width(&s_u8g2, d.label);
  if (w > 124) {
    u8g2_SetFont(&s_u8g2, u8g2_font_5x7_tf);
    w = u8g2_GetUTF8Width(&s_u8g2, d.label);
  }
  int h = u8g2_GetAscent(&s_u8g2);
  u8g2_DrawUTF8(&s_u8g2, (128 - w) / 2, 40 + h / 2, d.label);
}

static void render_airplay_idle(void)
{
  draw_header("AIRPLAY");

  u8g2_SetFont(&s_u8g2, u8g2_font_7x14B_tf);
  const char *txt = "iPhone Connected";
  int w = u8g2_GetUTF8Width(&s_u8g2, txt);
  if (w > 124) {
    u8g2_SetFont(&s_u8g2, u8g2_font_5x7_tf);
    w = u8g2_GetUTF8Width(&s_u8g2, txt);
  }
  int h = u8g2_GetAscent(&s_u8g2);
  u8g2_DrawUTF8(&s_u8g2, (128 - w) / 2, 42 + h / 2, txt);
}

static void render_overlay(void)
{
  display_overlay_t ov;
  taskENTER_CRITICAL(&s_ui_mux);
  ov = s_overlay;
  taskEXIT_CRITICAL(&s_ui_mux);

  const char *text = "";
  switch (ov) {
  case DISPLAY_OVL_VOL_PLUS:  text = "VOL +"; break;
  case DISPLAY_OVL_VOL_MINUS: text = "VOL -"; break;
  case DISPLAY_OVL_MUTE_ON:   text = "MUTE";  break;
  case DISPLAY_OVL_MUTE_OFF:  text = "UNMUTE"; break;
  default: return;
  }

  u8g2_SetDrawColor(&s_u8g2, 0);
  u8g2_DrawBox(&s_u8g2, 20, 20, 88, 22);
  u8g2_SetDrawColor(&s_u8g2, 1);
  u8g2_DrawFrame(&s_u8g2, 20, 20, 88, 22);

  u8g2_SetFont(&s_u8g2, u8g2_font_7x14B_tf);
  int w = u8g2_GetUTF8Width(&s_u8g2, text);
  u8g2_DrawUTF8(&s_u8g2, (128 - w) / 2, 36, text);
}

static void display_render(void)
{
    display_snapshot_t snap;
    display_screen_t screen;
    display_overlay_t overlay;

    taskENTER_CRITICAL(&s_display_mux);
    memcpy(snap.title, s_display.title, sizeof(snap.title));
    memcpy(snap.artist, s_display.artist, sizeof(snap.artist));
    memcpy(snap.album, s_display.album, sizeof(snap.album));
    snap.duration_secs = s_display.duration_secs;
    snap.position_secs = estimated_position_locked();
    snap.state = s_display.state;
    taskEXIT_CRITICAL(&s_display_mux);

  //  uint32_t now = now_ms();                  // ← снаружи
  taskENTER_CRITICAL(&s_ui_mux);
  screen = s_screen;
  overlay = s_overlay;
  uint32_t overlay_until = s_overlay_until_ms;
  taskEXIT_CRITICAL(&s_ui_mux);

  /* now_ms() — ВНЕ критической секции */
  if (overlay != DISPLAY_OVL_NONE && now_ms() > overlay_until) {
    overlay = DISPLAY_OVL_NONE;
    taskENTER_CRITICAL(&s_ui_mux);
    s_overlay = DISPLAY_OVL_NONE;
    taskEXIT_CRITICAL(&s_ui_mux);
  }

    u8g2_ClearBuffer(&s_u8g2);
    s_scroll.active = false;
    scroll_tick();

      switch (screen) {
  case DISPLAY_SCREEN_MAIN:
    /* БЕЗ авто-переключения на AirPlay — всегда render_main */
    render_main();
    break;
  case DISPLAY_SCREEN_AIRPLAY:
    if (snap.state == DISPLAY_STATE_PLAYING ||
        snap.state == DISPLAY_STATE_PAUSED) {
      render_airplay_metadata(&snap);
    } else {
      render_airplay_idle();
    }
    break;
  case DISPLAY_SCREEN_TONE:
    render_tone();
    break;
  case DISPLAY_SCREEN_MENU:
    render_menu();
    break;
  case DISPLAY_SCREEN_INFO:
    render_info();
    break;
  case DISPLAY_SCREEN_INPUT:
    render_input();
    break;
  }

    if (overlay != DISPLAY_OVL_NONE) {
        render_overlay();
    }

    send_dirty_rows();
}

// ============================================================================
// Playback event callback
// ============================================================================

static void on_playback_event(playback_source_t source, playback_event_t event,
                              const playback_event_data_t *data,
                              void *user_data) {
  (void)source;
  (void)user_data;

  taskENTER_CRITICAL(&s_display_mux);

  switch (event) {
  case PLAYBACK_EVENT_CONNECTED:
    s_display.state = DISPLAY_STATE_CONNECTED;
    memset(s_display.title, 0, sizeof(s_display.title));
    memset(s_display.artist, 0, sizeof(s_display.artist));
    memset(s_display.album, 0, sizeof(s_display.album));
    s_display.duration_secs = 0;
    s_display.position_secs = 0;
    s_display.sync_time_us = 0;
    s_display.dirty = true;
    scroll_reset();
    break;

  case PLAYBACK_EVENT_PLAYING:
    int64_t t = esp_timer_get_time();   /* ← ВНЕ */
    taskENTER_CRITICAL(&s_display_mux);
    s_display.state = DISPLAY_STATE_PLAYING;
    s_display.sync_time_us = t;
    s_display.dirty = true;
    taskEXIT_CRITICAL(&s_display_mux);
    break;

  case PLAYBACK_EVENT_PAUSED:
    // Freeze position at current estimate before pausing
    s_display.position_secs = estimated_position_locked();
    s_display.sync_time_us = 0;
    s_display.state = DISPLAY_STATE_PAUSED;
    s_display.dirty = true;
    break;

  case PLAYBACK_EVENT_DISCONNECTED:
    s_display.state = DISPLAY_STATE_STANDBY;
    memset(s_display.title, 0, sizeof(s_display.title));
    memset(s_display.artist, 0, sizeof(s_display.artist));
    memset(s_display.album, 0, sizeof(s_display.album));
    s_display.duration_secs = 0;
    s_display.position_secs = 0;
    s_display.sync_time_us = 0;
    s_display.standby_since_us = esp_timer_get_time();
    s_display.dirty = true;
    scroll_reset();
    break;

  case PLAYBACK_EVENT_METADATA:
    if (data) {
      // Detect a real track change so we know when position=0 is legitimate
      // (start of a new track) vs. a spurious mid-song reset from AirPlay.
      bool track_changed = data->metadata.title[0] &&
                           strncmp(s_display.title, data->metadata.title,
                                   METADATA_STRING_MAX) != 0;

      // Only overwrite text fields when the event actually carries them;
      // progress-only updates arrive with zeroed strings.
      if (data->metadata.title[0]) {
        memcpy(s_display.title, data->metadata.title, METADATA_STRING_MAX);
        s_display.title[METADATA_STRING_MAX - 1] = '\0';
      }
      if (data->metadata.artist[0]) {
        memcpy(s_display.artist, data->metadata.artist, METADATA_STRING_MAX);
        s_display.artist[METADATA_STRING_MAX - 1] = '\0';
      }
      if (data->metadata.album[0]) {
        memcpy(s_display.album, data->metadata.album, METADATA_STRING_MAX);
        s_display.album[METADATA_STRING_MAX - 1] = '\0';
      }
      if (data->metadata.duration_secs) {
        s_display.duration_secs = data->metadata.duration_secs;
      }
      // AirPlay occasionally emits position_secs=0 mid-song without a track
      // change, which would reset the progress bar. Only accept 0 on an
      // actual track change; otherwise ignore it and keep the current
      // interpolated position.
      if (data->metadata.position_secs != 0 || track_changed) {
        s_display.position_secs = data->metadata.position_secs;
        s_display.sync_time_us = esp_timer_get_time();
      }
      s_display.dirty = true;
      scroll_restart();
    }
    break;
  }

  taskEXIT_CRITICAL(&s_display_mux);
}

static void splash_equalizer(void)
{
    static const int barHeights[14] = {6,14,24,18,30,12,26,34,20,14,28,16,10,6};

    for (int frame = 0; frame < 40; frame++) {
        u8g2_ClearBuffer(&s_u8g2);

        // === Шапка ===
        u8g2_SetFont(&s_u8g2, u8g2_font_5x7_tf);
        u8g2_DrawUTF8(&s_u8g2, 28, 11, "AUDIO ENGINE");
        u8g2_DrawHLine(&s_u8g2, 0, 15, 128);

        // === Логотип RUSH (крупно) ===
        u8g2_SetFont(&s_u8g2, u8g2_font_10x20_tf);
        u8g2_DrawUTF8(&s_u8g2, 16, 38, "RUSH");

        // === DSP в инвертированном блоке ===
        u8g2_DrawBox(&s_u8g2, 68, 18, 44, 18);
        u8g2_SetDrawColor(&s_u8g2, 0);             // «стираем» → чёрные буквы
        u8g2_SetFont(&s_u8g2, u8g2_font_7x14B_tf);
        u8g2_DrawUTF8(&s_u8g2, 74, 32, "DSP");
        u8g2_SetDrawColor(&s_u8g2, 1);

        // === Эквалайзер ===
        float scale = (frame < 8) ? (frame / 8.0f) : 1.0f;
        for (int i = 0; i < 14; i++) {
            int wave = (int)(sinf((frame * 0.45f) + (i * 0.6f)) * 8.0f);
            int rawH = barHeights[i] / 2 + wave;
            if (rawH < 3)  rawH = 3;
            if (rawH > 22) rawH = 22;
            int h = (int)(rawH * scale);
            int xPos = 10 + i * 8;
            if (h > 0) u8g2_DrawBox(&s_u8g2, xPos, 64 - h, 5, h);
        }

        // ВАЖНО: полный кадр, не dirty-rows
        u8g2_SendBuffer(&s_u8g2);
        vTaskDelay(pdMS_TO_TICKS(25));
    }

    // Финальный кадр без эквалайзера — пауза 1 сек
    u8g2_ClearBuffer(&s_u8g2);
    u8g2_SetFont(&s_u8g2, u8g2_font_5x7_tf);
    u8g2_DrawUTF8(&s_u8g2, 28, 11, "AUDIO ENGINE");
    u8g2_DrawHLine(&s_u8g2, 0, 15, 128);
    u8g2_SetFont(&s_u8g2, u8g2_font_10x20_tf);
    u8g2_DrawUTF8(&s_u8g2, 16, 38, "RUSH");
    u8g2_DrawBox(&s_u8g2, 68, 18, 44, 18);
    u8g2_SetDrawColor(&s_u8g2, 0);
    u8g2_SetFont(&s_u8g2, u8g2_font_7x14B_tf);
    u8g2_DrawUTF8(&s_u8g2, 74, 32, "DSP");
    u8g2_SetDrawColor(&s_u8g2, 1);
    u8g2_SendBuffer(&s_u8g2);
    vTaskDelay(pdMS_TO_TICKS(1000));

    // Сбросить shadow, чтобы следующий render_main сделал полную перерисовку
    s_shadow_valid = false;
}
// ============================================================================
// Display task
// ============================================================================

static void display_task(void *pvParameters)
{
    (void)pvParameters;
    const TickType_t interval = pdMS_TO_TICKS(CONFIG_DISPLAY_UPDATE_MS);
    const TickType_t scroll_interval = pdMS_TO_TICKS(SCROLL_INTERVAL_MS);
    TickType_t last_wake = xTaskGetTickCount();

    display_render();

    while (1) {
        // overlay активен → рендерим часто, чтобы отследить истечение
        bool overlay_active;
        taskENTER_CRITICAL(&s_ui_mux);
        overlay_active = (s_overlay != DISPLAY_OVL_NONE);
        taskEXIT_CRITICAL(&s_ui_mux);

        if (overlay_active || s_scroll.active) {
            if (xTaskDelayUntil(&last_wake, scroll_interval) == pdFALSE) {
                vTaskDelay(1);
                last_wake = xTaskGetTickCount();
            }
            s_display.dirty = false;
            display_render();
            continue;
        }

        vTaskDelay(interval);
        last_wake = xTaskGetTickCount();
        if (s_display.dirty) {
            s_display.dirty = false;
            display_render();
        }
    }
}

// ============================================================================
// Initialization
// ============================================================================

void display_init(void *bus) {
#if defined(CONFIG_DISPLAY_BUS_SPI)
  ESP_LOGI(
      TAG, "Initializing OLED display (SPI: CLK=%d MOSI=%d CS=%d DC=%d RST=%d)",
      CONFIG_DISPLAY_SPI_CLK, CONFIG_DISPLAY_SPI_MOSI, CONFIG_DISPLAY_SPI_CS,
      CONFIG_DISPLAY_SPI_DC, CONFIG_DISPLAY_SPI_RST);

  u8g2_esp32_hal_t hal = U8G2_ESP32_HAL_DEFAULT;
  if (bus == NULL) {
    hal.bus.spi.clk = CONFIG_DISPLAY_SPI_CLK;
    hal.bus.spi.mosi = CONFIG_DISPLAY_SPI_MOSI;
  }
  hal.bus.spi.cs = CONFIG_DISPLAY_SPI_CS;
  hal.dc = CONFIG_DISPLAY_SPI_DC;
  hal.reset = CONFIG_DISPLAY_SPI_RST;
  u8g2_esp32_hal_init(hal);
  if (bus != NULL) {
    u8g2_esp32_hal_set_spi_host((spi_host_device_t)(intptr_t)bus);
  }

  // Setup u8g2 for the selected display driver and height (SPI)
#if defined(CONFIG_DISPLAY_DRIVER_SH1106)
#if defined(CONFIG_DISPLAY_HEIGHT_32)
  u8g2_Setup_sh1106_128x32_visionox_f(&s_u8g2, U8G2_R0, u8g2_esp32_spi_byte_cb,
                                      u8g2_esp32_gpio_and_delay_cb);
#else
  u8g2_Setup_sh1106_128x64_noname_f(&s_u8g2, U8G2_R0, u8g2_esp32_spi_byte_cb,
                                    u8g2_esp32_gpio_and_delay_cb);
#endif
#elif defined(CONFIG_DISPLAY_DRIVER_SSD1309)
  u8g2_Setup_ssd1309_128x64_noname0_f(&s_u8g2, U8G2_R0, u8g2_esp32_spi_byte_cb,
                                      u8g2_esp32_gpio_and_delay_cb);
#elif defined(CONFIG_DISPLAY_DRIVER_SH1107)
  u8g2_Setup_sh1107_seeed_128x128_f(&s_u8g2, U8G2_R0, u8g2_esp32_spi_byte_cb,
                                    u8g2_esp32_gpio_and_delay_cb);
#else // SSD1306 (default)
#if defined(CONFIG_DISPLAY_HEIGHT_32)
  u8g2_Setup_ssd1306_128x32_univision_f(
      &s_u8g2, U8G2_R0, u8g2_esp32_spi_byte_cb, u8g2_esp32_gpio_and_delay_cb);
#else
  u8g2_Setup_ssd1306_128x64_vcomh0_f(&s_u8g2, U8G2_R0, u8g2_esp32_spi_byte_cb,
                                     u8g2_esp32_gpio_and_delay_cb);
#endif
#endif

#else // I2C (default)
  ESP_LOGI(TAG, "Initializing OLED display (I2C: SDA=%d SCL=%d addr=0x%02x)",
           CONFIG_DISPLAY_I2C_SDA, CONFIG_DISPLAY_I2C_SCL,
           CONFIG_DISPLAY_I2C_ADDR);

  // Bus must be supplied by the board; display cannot init without one.
  if (bus == NULL) {
    ESP_LOGW(TAG, "No I2C bus supplied — display disabled");
    return;
  }
  i2c_master_bus_handle_t i2c_bus = (i2c_master_bus_handle_t)bus;

  // Probe for the display before attempting init. OLED controllers can take
  // up to 100ms to boot after power-on, so retry a few times with delays.
  bool display_found = false;
  for (int attempt = 0; attempt < 5; attempt++) {
    if (attempt > 0) {
      vTaskDelay(pdMS_TO_TICKS(50));
      i2c_master_bus_reset(i2c_bus);
    }
    if (i2c_master_probe(i2c_bus, CONFIG_DISPLAY_I2C_ADDR, 100) == ESP_OK) {
      display_found = true;
      break;
    }
    ESP_LOGD(TAG, "Display probe attempt %d failed", attempt + 1);
  }

  if (!display_found) {
    ESP_LOGW(
        TAG,
        "No OLED display at I2C addr 0x%02x after retries — display disabled",
        CONFIG_DISPLAY_I2C_ADDR);
    i2c_master_bus_reset(i2c_bus);
    // Scan the bus so the caller can see what is actually present
    ESP_LOGW(TAG, "Scanning I2C bus for devices...");
    bool found_any = false;
    for (uint8_t addr = 0x08; addr < 0x78; addr++) {
      if (i2c_master_probe(i2c_bus, addr, 10) == ESP_OK) {
        ESP_LOGW(TAG, "  found device at 0x%02x", addr);
        found_any = true;
      }
    }
    if (!found_any) {
      ESP_LOGW(TAG, "  no devices found on I2C bus");
    }
    return;
  }

  // Configure the ESP32 HAL for I2C
  u8g2_esp32_hal_t hal = U8G2_ESP32_HAL_DEFAULT;
  u8g2_esp32_hal_init(hal);
  u8g2_esp32_hal_set_i2c_bus(i2c_bus);

  // Setup u8g2 for the selected display driver and height (I2C)
#if defined(CONFIG_DISPLAY_DRIVER_SH1106)
#if defined(CONFIG_DISPLAY_HEIGHT_32)
  u8g2_Setup_sh1106_i2c_128x32_visionox_f(
      &s_u8g2, U8G2_R0, u8g2_esp32_i2c_byte_cb, u8g2_esp32_gpio_and_delay_cb);
#else
  u8g2_Setup_sh1106_i2c_128x64_noname_f(
      &s_u8g2, U8G2_R0, u8g2_esp32_i2c_byte_cb, u8g2_esp32_gpio_and_delay_cb);
#endif
#elif defined(CONFIG_DISPLAY_DRIVER_SSD1309)
  u8g2_Setup_ssd1309_i2c_128x64_noname0_f(
      &s_u8g2, U8G2_R0, u8g2_esp32_i2c_byte_cb, u8g2_esp32_gpio_and_delay_cb);
#elif defined(CONFIG_DISPLAY_DRIVER_SH1107)
  u8g2_Setup_sh1107_i2c_seeed_128x128_f(
      &s_u8g2, U8G2_R0, u8g2_esp32_i2c_byte_cb, u8g2_esp32_gpio_and_delay_cb);
#else // SSD1306 (default)
#if defined(CONFIG_DISPLAY_HEIGHT_32)
  u8g2_Setup_ssd1306_i2c_128x32_univision_f(
      &s_u8g2, U8G2_R0, u8g2_esp32_i2c_byte_cb, u8g2_esp32_gpio_and_delay_cb);
#else
  u8g2_Setup_ssd1306_i2c_128x64_noname_f(
      &s_u8g2, U8G2_R0, u8g2_esp32_i2c_byte_cb, u8g2_esp32_gpio_and_delay_cb);
#endif
#endif

  // Set I2C address (u8x8 expects left-shifted 7-bit address)
  u8x8_SetI2CAddress(&s_u8g2.u8x8, CONFIG_DISPLAY_I2C_ADDR << 1);
#endif // DISPLAY_BUS

  u8g2_InitDisplay(&s_u8g2);
  u8g2_SetPowerSave(&s_u8g2, 0);

#ifdef CONFIG_DISPLAY_FLIP
  u8g2_SetFlipMode(&s_u8g2, 1);
#endif

  u8g2_ClearBuffer(&s_u8g2);
  u8g2_SendBuffer(&s_u8g2);
  splash_equalizer();
  // Initialize state
  s_display.state = DISPLAY_STATE_STANDBY;
  s_display.standby_since_us = esp_timer_get_time();
  s_display.dirty = true;

  // Register for RTSP events
  playback_events_register(on_playback_event, NULL);

  // Start display refresh task. Left unpinned: SendBuffer blocks eight times a
  // frame, and the audio core wakes every 5.8 ms, so affinity there is costly.
  xTaskCreate(display_task, "display", 4096, NULL, 3, NULL);

s_screen = DISPLAY_SCREEN_MAIN;
s_overlay = DISPLAY_OVL_NONE;

  ESP_LOGI(TAG, "OLED display initialized");
}
