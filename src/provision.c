/**
 * @file provision.c
 * @brief Tuya IoT client init + BLE/AP netcfg + cloud online tracking.
 *
 * Credentials come from agent_license.h (gitignored, user-filled).
 */
#include "provision.h"

#include <string.h>

#include "agent_license.h"
#include "ble_uplink.h"
#include "voice.h"
#include "tal_api.h"
#include "tuya_iot.h"
#include "tuya_authorize.h"
#include "netmgr.h"
#include "netconn_wifi.h"
#include "netcfg.h"

static tuya_iot_client_t  s_client;
static volatile prov_state_t s_state = PROV_OFFLINE;
static volatile bool s_mqtt_connected = false;
static THREAD_HANDLE s_iot_thread = NULL;

/* Tuya IoT yield is blocking: in STATE_MQTT_YIELD it calls MQTT_ProcessLoop()
 * with MQTT_RECV_BLOCK_TIME_MS = 2000ms. Running it in the game render loop
 * stalls the UI/after a network connection. Drive it on its own task instead. */
#define IOT_YIELD_STACK  (6U * 1024U)
static void iot_yield_thread(void *arg)
{
    (void)arg;
    while (1) {
        tuya_iot_yield(&s_client);
    }
}

static void on_iot_event(tuya_iot_client_t *client, tuya_event_msg_t *event)
{
    (void)client;
    if (event == NULL) {
        return;
    }
    switch (event->id) {
    case TUYA_EVENT_MQTT_CONNECTED:
        s_mqtt_connected = true;
        s_state = PROV_ONLINE;
        kg_ble_on_cloud_online();
        kg_voice_on_cloud_online();
        PR_NOTICE("kg prov: MQTT online");
        break;
    case TUYA_EVENT_MQTT_DISCONNECT:
        s_mqtt_connected = false;
        s_state = PROV_OFFLINE;
        PR_NOTICE("kg prov: MQTT offline");
        break;
    case TUYA_EVENT_TIMESTAMP_SYNC:
        tal_time_set_posix(event->value.asInteger, 1);
        PR_NOTICE("kg prov: time synced");
        break;
    case TUYA_EVENT_ACTIVATE_SUCCESSED:
    case TUYA_EVENT_BIND_START:
        PR_NOTICE("kg prov: activated/bind start");
        break;
    default:
        break;
    }
}

static bool user_network_check(void)
{
    netmgr_status_e st = NETMGR_LINK_DOWN;
    if (netmgr_conn_get(NETCONN_AUTO, NETCONN_CMD_STATUS, &st) != OPRT_OK) {
        return false;
    }
    return (st != NETMGR_LINK_DOWN);
}

OPERATE_RET kg_provision_init(void)
{
    tal_kv_init(&(tal_kv_cfg_t){
        .seed = "ki-game-2026",
        .key  = "ki_game_kv",
    });
    tal_sw_timer_init();
    tal_workq_init();
    tal_time_service_init();

    tuya_iot_license_t license = {0};
    if (tuya_authorize_read(&license) != OPRT_OK) {
        PR_WARN("kg prov: no license in KV, using build-time macros");
    }
    license.uuid    = (char *)TUYA_OPENSDK_UUID;
    license.authkey = (char *)TUYA_OPENSDK_AUTHKEY;

    OPERATE_RET rt = tuya_iot_init(&s_client, &(const tuya_iot_config_t){
        .software_ver  = "0.2.0",
        .productkey    = (char *)TUYA_PRODUCT_ID,
        .uuid          = license.uuid,
        .authkey       = license.authkey,
        .event_handler = on_iot_event,
        .network_check = user_network_check,
    });
    if (rt != OPRT_OK) {
        PR_ERR("kg prov: tuya_iot_init failed: %d", rt);
        return rt;
    }

    kg_ble_configure_security();

    netmgr_init(NETCONN_WIFI);
    netmgr_conn_set(NETCONN_WIFI, NETCONN_CMD_NETCFG,
                    &(netcfg_args_t){.type = NETCFG_TUYA_BLE | NETCFG_TUYA_WIFI_AP});
    PR_NOTICE("kg prov: WiFi + BLE/AP provisioning enabled");

    /* Actually start the IoT client task (MQTT connect loop). */
    rt = tuya_iot_start(&s_client);
    if (rt != OPRT_OK) {
        PR_ERR("kg prov: tuya_iot_start failed: %d", rt);
        return rt;
    }

    s_state = PROV_CONNECTING;

    /* Run the blocking IoT state machine on its own task so the game UI
     * render loop is never stalled by MQTT's 2s blocking read. */
    THREAD_CFG_T tcfg = {
        .stackDepth = IOT_YIELD_STACK,
        .priority   = THREAD_PRIO_2,
        .thrdname   = "kg_iot_yield",
    };
    rt = tal_thread_create_and_start(&s_iot_thread, NULL, NULL,
                                     iot_yield_thread, NULL, &tcfg);
    if (rt != OPRT_OK) {
        PR_ERR("kg prov: iot yield thread create failed: %d", rt);
        return rt;
    }
    return OPRT_OK;
}

void kg_provision_poll(void)
{
    /* No-op: IoT yield now runs on the dedicated kg_iot_yield task.
     * Kept so existing call sites still compile. */
}

void kg_provision_start_netcfg(void)
{
    netmgr_conn_set(NETCONN_WIFI, NETCONN_CMD_NETCFG,
                    &(netcfg_args_t){.type = NETCFG_TUYA_BLE | NETCFG_TUYA_WIFI_AP});
    s_state = PROV_NETCFG;
    PR_NOTICE("kg prov: netcfg window opened");
}

prov_state_t kg_provision_state(void)
{
    return s_state;
}

bool kg_provision_online(void)
{
    return s_mqtt_connected;
}
