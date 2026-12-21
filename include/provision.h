/**
 * @file provision.h
 * @brief Tuya cloud client + BLE/AP provisioning.
 */
#ifndef KI_GAME_PROVISION_H
#define KI_GAME_PROVISION_H

#include <stdbool.h>

#include "tuya_cloud_types.h"

typedef enum {
    PROV_OFFLINE = 0,
    PROV_CONNECTING,
    PROV_ONLINE,
    PROV_NETCFG,     /* provisioning window open */
} prov_state_t;

OPERATE_RET kg_provision_init(void);
/**
 * @brief Drive one Tuya IoT state-machine step.
 * @note  This BLOCKS up to MQTT_RECV_BLOCK_TIME_MS (2s) in MQTT_YIELD state.
 *        It is now run on a dedicated task by kg_provision_init(); do NOT call
 *        it from the game render loop. Kept as a no-op stub for compatibility.
 */
void kg_provision_poll(void);
prov_state_t kg_provision_state(void);
bool kg_provision_online(void);
/** Open the provisioning window (called from settings/long combo). */
void kg_provision_start_netcfg(void);

#endif /* KI_GAME_PROVISION_H */
