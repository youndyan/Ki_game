/**
 * @file uplink.h
 * @brief Text uplink to PC: BLE notify preferred, USB serial fallback.
 */
#ifndef KI_GAME_UPLINK_H
#define KI_GAME_UPLINK_H

#include <stdbool.h>
#include <stdint.h>

#include "tuya_cloud_types.h"

OPERATE_RET kg_uplink_init(void);
void kg_uplink_send_text(const char *text);
/** Send a keyboard command to PC bridge: "enter", "backspace", "up/down/left/right". */
void kg_uplink_send_key(const char *key);
void kg_uplink_send_event(bool recording);
void kg_uplink_send_status(const char *state);

/* Implemented in ble_uplink.c */
bool kg_ble_uplink_send(const uint8_t *data, uint32_t len);
bool kg_ble_uplink_connected(void);

#endif /* KI_GAME_UPLINK_H */
