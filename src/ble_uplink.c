/**
 * @file ble_uplink.c
 * @brief BLE uplink over Tuya FD50/NUS characteristics.
 *
 * Requires the SDK BLE agent patch (tools/ble_patch_backup + patch file).
 * Hooks implemented here: tal_ble_agent_event_hook,
 * tal_ble_agent_keep_adv, tuya_ble_agent_line_passthrough.
 */
#include "ble_uplink.h"

#include <string.h>

/* ble_hs.h pulls in the NimBLE queue macros (LIST_HEAD, SLIST_HEAD).
 * Do NOT include tal_api.h here: tal_event.h -> tuya_list.h redefines
 * LIST_HEAD(name) and conflicts with NimBLE's LIST_HEAD(name, type). */
#include "ble_hs.h"
#include "tal_bluetooth.h"
#include "tal_bluetooth_def.h"
#include "tal_log.h"
#include "tal_mutex.h"

extern int  tuya_ble_adv_update(void);
extern void tuya_ble_agent_keep_connection(void);

#define BLE_MTU_DEFAULT 23U
#define BLE_MTU_MAX     247U

static volatile bool     s_connected  = false;
static volatile bool     s_subscribed = false;
static volatile uint16_t s_mtu        = BLE_MTU_DEFAULT;
static MUTEX_HANDLE      s_tx_mutex   = NULL;

static void on_ble_event(TAL_BLE_EVT_PARAMS_T *msg)
{
    if (msg == NULL) {
        return;
    }
    switch (msg->type) {
    case TAL_BLE_EVT_PERIPHERAL_CONNECT:
        s_connected  = (msg->ble_event.connect.result == 0);
        s_subscribed = false;
        s_mtu        = BLE_MTU_DEFAULT;
        if (s_connected) {
            tuya_ble_agent_keep_connection();
            PR_NOTICE("kg ble: connected");
        }
        break;
    case TAL_BLE_EVT_DISCONNECT:
        s_connected  = false;
        s_subscribed = false;
        s_mtu        = BLE_MTU_DEFAULT;
        PR_NOTICE("kg ble: disconnected");
        break;
    case TAL_BLE_EVT_MTU_REQUEST: {
        uint16_t m = msg->ble_event.exchange_mtu.mtu;
        s_mtu = (m < BLE_MTU_MAX) ? m : BLE_MTU_MAX;
        if (s_mtu < BLE_MTU_DEFAULT) {
            s_mtu = BLE_MTU_DEFAULT;
        }
        tuya_ble_agent_keep_connection();
        PR_NOTICE("kg ble: MTU %u", (unsigned)s_mtu);
        break;
    }
    case TAL_BLE_EVT_SUBSCRIBE:
        s_subscribed = msg->ble_event.subscribe.cur_notify ? true : false;
        if (s_subscribed) {
            tuya_ble_agent_keep_connection();
            PR_NOTICE("kg ble: notify enabled");
        }
        break;
    default:
        break;
    }
}

/* SDK ble_mgr weak hook (added by patch) */
void tal_ble_agent_event_hook(TAL_BLE_EVT_PARAMS_T *msg)
{
    on_ble_event(msg);
}

/* SDK ble_mgr/tkl weak hooks (added by patch) */
bool tal_ble_agent_keep_adv(void)
{
    return true; /* keep advertising after MQTT so PC can connect */
}

void tuya_ble_agent_line_passthrough(const uint8_t *data, uint16_t len)
{
    /* PC -> device lines (L:1 link, I: identity) are not required for ASR
     * uplink; acknowledge I: so the bridge can verify the right device. */
    if (data != NULL && len >= 2 && data[0] == (uint8_t)'I' && data[1] == (uint8_t)':') {
        const char *ack = "I:ki-game\n";
        (void)kg_ble_uplink_send((const uint8_t *)ack, (uint32_t)strlen(ack));
    }
}

void kg_ble_configure_security(void)
{
    tuya_ble_hs_cfg.sm_bonding = 0;
    tuya_ble_hs_cfg.sm_mitm    = 0;
    tuya_ble_hs_cfg.sm_sc      = 0;
    tuya_ble_hs_cfg.sm_io_cap  = BLE_HS_IO_NO_INPUT_OUTPUT;
}

OPERATE_RET kg_ble_uplink_init(void)
{
    if (s_tx_mutex == NULL) {
        OPERATE_RET rt = tal_mutex_create_init(&s_tx_mutex);
        if (rt != OPRT_OK) {
            return rt;
        }
    }
    tuya_ble_adv_update();
    return OPRT_OK;
}

void kg_ble_on_cloud_online(void)
{
    tuya_ble_adv_update();
}

bool kg_ble_uplink_connected(void)
{
    return s_connected && s_subscribed;
}

bool kg_ble_uplink_send(const uint8_t *data, uint32_t len)
{
    if (!kg_ble_uplink_connected() || data == NULL || len == 0) {
        return false;
    }
    uint16_t chunk_max = (s_mtu > 3) ? (uint16_t)(s_mtu - 3) : 20U;
    uint32_t offset = 0;
    bool ok = false;
    tal_mutex_lock(s_tx_mutex);
    while (offset < len) {
        uint32_t remain = len - offset;
        uint16_t chunk = (remain > chunk_max) ? chunk_max : (uint16_t)remain;
        TAL_BLE_DATA_T pkt = {
            .len     = chunk,
            .p_data  = (uint8_t *)(data + offset),
        };
        if (tal_ble_server_common_send(&pkt) == OPRT_OK) {
            ok = true;
        }
        offset += chunk;
    }
    tal_mutex_unlock(s_tx_mutex);
    return ok;
}
