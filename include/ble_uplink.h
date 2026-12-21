/**
 * @file ble_uplink.h
 * @brief BLE NUS/FD50 line transport (coexists with Tuya ble_mgr provisioning).
 */
#ifndef KI_GAME_BLE_UPLINK_H
#define KI_GAME_BLE_UPLINK_H

#include <stdbool.h>

#include "tuya_cloud_types.h"

void kg_ble_configure_security(void);
OPERATE_RET kg_ble_uplink_init(void);
void kg_ble_on_cloud_online(void);
bool kg_ble_uplink_connected(void);
bool kg_ble_uplink_send(const uint8_t *data, uint32_t len);

#endif /* KI_GAME_BLE_UPLINK_H */
