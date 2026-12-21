/**
 * @file input.h
 * @brief Debounced scan of 6 keys + EC11 knob; maps physical order to logical
 *        game buttons via board_io.h. Poll from the main loop.
 */
#ifndef KI_GAME_INPUT_H
#define KI_GAME_INPUT_H

#include <stdbool.h>
#include <stdint.h>

#include "board_io.h"
#include "tuya_cloud_types.h"

typedef enum {
    KI_EV_NONE = 0,
    KI_EV_DOWN,
    KI_EV_UP,
    KI_EV_LONG,
} ki_event_t;

typedef void (*ki_key_cb)(ki_button_t btn, ki_event_t ev, uint32_t held_ms);
typedef void (*ki_enc_cb)(int32_t detents);
typedef void (*ki_enc_push_cb)(ki_event_t ev, uint32_t held_ms);

OPERATE_RET kg_input_init(void);
void kg_input_poll(uint32_t now_ms, ki_key_cb key_cb, ki_enc_cb enc_cb, ki_enc_push_cb push_cb);

/** Return the logical button for a physical slot index (0..5) or EC11. */
ki_button_t kg_input_button(uint32_t physical_index);

/** Return the WS2812 chain index for a logical LED position (1..7). */
uint32_t kg_led_chain_index(uint32_t logical_pos);

#endif /* KI_GAME_INPUT_H */
