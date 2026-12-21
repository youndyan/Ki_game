/**
 * @file board_io.h
 * @brief Ki-board v0.3 pinout + this specific board's physical key/LED mapping.
 *
 * GPIO numbers come from hardware/pinmap/pinmap-v0.3.md (authoritative).
 * The PHYSICAL order of this user's board differs from the official K1..K6
 * naming, so all game code must go through the mapping helpers below and never
 * use AK_KEY*_PIN directly.
 */
#ifndef KI_GAME_BOARD_IO_H
#define KI_GAME_BOARD_IO_H

#include "tuya_cloud_types.h"

/* ---- raw board pins (v0.3) ------------------------------------------------ */
#define AK_UART_PORT           TUYA_UART_NUM_0
#define AK_UART_RX_PIN         TUYA_IO_PIN_10
#define AK_UART_TX_PIN         TUYA_IO_PIN_11
#define AK_UART_BAUDRATE       115200U

#define AK_KEY1_PIN           TUYA_GPIO_NUM_24
#define AK_KEY2_PIN           TUYA_GPIO_NUM_25
#define AK_KEY3_PIN           TUYA_GPIO_NUM_26
#define AK_KEY4_PIN           TUYA_GPIO_NUM_27
#define AK_KEY5_PIN           TUYA_GPIO_NUM_23
#define AK_KEY6_PIN           TUYA_GPIO_NUM_32
#define AK_KEY_ACTIVE_LEVEL   TUYA_GPIO_LEVEL_LOW

#define AK_EC11_A_PIN           TUYA_GPIO_NUM_20
#define AK_EC11_B_PIN           TUYA_GPIO_NUM_21
#define AK_EC11_SW_PIN          TUYA_GPIO_NUM_22
#define AK_EC11_SW_ACTIVE_LEVEL TUYA_GPIO_LEVEL_LOW

#define AK_LCD_SPI_PORT       TUYA_SPI_NUM_0
#define AK_LCD_SPI_CS_PIN     TUYA_GPIO_NUM_15
#define AK_LCD_SPI_SCK_PIN    TUYA_GPIO_NUM_14
#define AK_LCD_SPI_MOSI_PIN   TUYA_GPIO_NUM_16
#define AK_LCD_DC_PIN         TUYA_GPIO_NUM_17
#define AK_LCD_RST_PIN        TUYA_GPIO_NUM_6
#define AK_LCD_BACKLIGHT_PIN       TUYA_GPIO_NUM_8
/* P8 = PWMG0_PWM2 on T5AI; using PWM gives real backlight dimming.
 * The board drives a high-active low-side transistor (Q1). */
#define AK_LCD_BACKLIGHT_PWM_ID    TUYA_PWM_NUM_6
#define AK_LCD_BACKLIGHT_PWM_FREQ  1000U
#define AK_LCD_TE_PIN         TUYA_GPIO_NUM_7
#define AK_LCD_NATIVE_WIDTH   240U
#define AK_LCD_NATIVE_HEIGHT  320U
#define AK_LCD_SPI_CLOCK_HZ   48000000U
#define AK_LCD_CONTROL_ACTIVE TUYA_GPIO_LEVEL_HIGH

#define AK_WS2812_SPI_PORT TUYA_SPI_NUM_1
#define AK_WS2812_DATA_PIN TUYA_GPIO_NUM_4
#define AK_WS2812_COUNT    7U
#define AK_LED_PWR_EN_PIN  TUYA_GPIO_NUM_18

/* ---- physical mapping (adapt to THIS board) ------------------------------
 * User-reported physical order 1..6 -> "keyN-GPIO":
 *   1=key3-23  2=key6-25  3=key2-26  4=key5-27  5=key1-24  6=key4-32
 * Index 0..5 below are physical positions 1..6 as seen left-to-right.
 */
#define KI_KEY_COUNT 6U
enum {
    KI_KEY_P1 = 0, KI_KEY_P2, KI_KEY_P3, KI_KEY_P4, KI_KEY_P5, KI_KEY_P6,
    KI_KEY_ENC
};
#define KI_INPUT_COUNT 7U

/* Logical game buttons, independent of the physical wiring. */
typedef enum {
    KBtn_None = 0,
    KBtn_Up,
    KBtn_Down,
    KBtn_Left,
    KBtn_Right,
    KBtn_A,       /* confirm / rotate / start */
    KBtn_B,       /* cancel / exit / hard drop */
    KBtn_Start,   /* pause (unused in current 6-key layout) */
} ki_button_t;

/* WS2812 chain order: LED1..LED7 along the wire. User says physical LED
 * positions 4 and 5 are swapped, so logical position 4 -> chain index 4
 * (chain[3] is physically at position 5) and vice versa.
 *   logical slot 1..6 -> chain index: 0,1,2,4,3,5 ; knob LED -> 6.
 */
#define KI_LED_LOGICAL_COUNT 7U

#endif /* KI_GAME_BOARD_IO_H */
