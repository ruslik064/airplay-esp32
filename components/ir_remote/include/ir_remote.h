#pragma once

#include <stdint.h>
#include <stdbool.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Коды кнопок вашего пульта (протокол NEC) */
#define IR_CODE_MODE        0x807F906F
#define IR_CODE_POWER       0x807F00FF
#define IR_CODE_MENU        0x807F807F
#define IR_CODE_UP          0x807FA05F
#define IR_CODE_DOWN        0x807F20DF
#define IR_CODE_RIGHT       0x807F50AF
#define IR_CODE_LEFT        0x807F40BF
#define IR_CODE_PLAY_PAUSE  0x807F609F
#define IR_CODE_CH_MINUS    0x807FC03F  /* VOL - */
#define IR_CODE_SCAN        0x807FE01F
#define IR_CODE_CH_PLUS     0x807FD02F  /* VOL + */
#define IR_CODE_MUTE        0x807F02FD
#define IR_CODE_EQ          0x807F12ED
#define IR_CODE_BASS        0x807F22DD

/**
 * @brief Коллбэк нажатия кнопки пульта
 *
 * @param code      32-битный NEC-код кнопки
 * @param is_repeat true, если кнопка удерживается; false при первом нажатии
 */
typedef void (*ir_remote_cb_t)(uint32_t code, bool is_repeat);

/**
 * @brief Инициализация ИК-приёмника на базе RMT
 */
esp_err_t ir_remote_init(ir_remote_cb_t cb);

#ifdef __cplusplus
}
#endif
