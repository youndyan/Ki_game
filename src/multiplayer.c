/**
 * @file multiplayer.c
 * @brief LAN UDP room discovery and state sync (see multiplayer.h).
 *
 * Wire format (all UDP broadcast on KG_MP_PORT, one datagram per message):
 *   "KGMP" magic (4 bytes) | type (1) | id (6) | name (12) | players (1)
 *        | payload_len (1) | payload (0..128)
 * Header = 25 bytes. Fixed-size header keeps parsing trivial and safe.
 */
#include "multiplayer.h"

#include <string.h>

#include "tal_api.h"
#include "tal_network.h"
#include "tal_wifi.h"

/* Message type codes on the wire. */
#define KG_MP_W_HELLO   1U   /* scanning device -> LAN: "who is hosting?" */
#define KG_MP_W_ROOM    2U   /* host -> LAN: "I have a room" */
#define KG_MP_W_JOIN    3U   /* joiner -> host: "let me in" */
#define KG_MP_W_ACCEPT  4U   /* host -> joiner: "you are in" */
#define KG_MP_W_START   5U   /* host -> all: "game starts" */
#define KG_MP_W_STATE   6U   /* host -> all: serialized billiards table */
#define KG_MP_W_INPUT   7U   /* player -> host: aim/shoot input */
#define KG_MP_W_LEAVE   8U   /* anyone -> LAN: "I left" */
#define KG_MP_W_ACK     9U   /* joiner/host ack */

#define KG_MP_HDR       25U
#define KG_MP_STACK     (5U * 1024U)
#define KG_MP_RECV_BUF  192U

typedef struct {
    kg_mp_msg_t items[KG_MP_QUEUE_DEPTH];
    uint8_t     head, tail, count;
    MUTEX_HANDLE mutex;
} kg_mp_queue_t;

static int              s_fd = -1;
static THREAD_HANDLE    s_thread = NULL;
static volatile bool    s_running = false;
static MUTEX_HANDLE     s_state_mutex = NULL;
static kg_mp_queue_t    s_queue;
static kg_mp_role_t     s_role = KG_MP_IDLE;
static bool             s_scanning = false;
static bool             s_hosting = false;
static uint8_t          s_local_id[6];
static char             s_local_name[KG_MP_NAME_MAX] = "KI-BOARD";
static kg_mp_room_t     s_rooms[KG_MP_MAX_ROOMS];
static uint8_t          s_players[KG_MP_MAX_PLAYERS][6];
static uint8_t          s_player_count = 0U;
static uint8_t          s_local_index = 0U;  /* host=0; guest=seat from ACCEPT */
static uint8_t          s_game_id = KG_MP_GAME_BILLIARD; /* kind of game in this room */
static uint32_t         s_next_hello = 0U;
static uint32_t         s_next_room = 0U;

/* ---------- helpers ---------- */
static void q_push(const kg_mp_msg_t *m)
{
    tal_mutex_lock(s_queue.mutex);
    if (s_queue.count < KG_MP_QUEUE_DEPTH) {
        s_queue.items[s_queue.tail] = *m;
        s_queue.tail = (uint8_t)((s_queue.tail + 1U) % KG_MP_QUEUE_DEPTH);
        s_queue.count++;
    }
    tal_mutex_unlock(s_queue.mutex);
}

static void id_copy(uint8_t dst[6], const uint8_t src[6])
{
    memcpy(dst, src, 6U);
}

static bool id_equal(const uint8_t a[6], const uint8_t b[6])
{
    return memcmp(a, b, 6U) == 0;
}

static bool id_in_players(const uint8_t id[6])
{
    for (uint8_t i = 0U; i < s_player_count; i++) {
        if (id_equal(s_players[i], id)) return true;
    }
    return false;
}

static void add_player(const uint8_t id[6])
{
    if (id_in_players(id)) return;
    if (s_player_count >= KG_MP_MAX_PLAYERS) return;
    id_copy(s_players[s_player_count], id);
    s_player_count++;
}

static uint8_t index_of_id(const uint8_t id[6])
{
    for (uint8_t i = 0U; i < s_player_count; i++) {
        if (id_equal(s_players[i], id)) return i;
    }
    return 0xFFU;
}

static void pack_msg(uint8_t *buf, uint8_t type, const uint8_t id[6],
                     const uint8_t *payload, uint16_t plen)
{
    memcpy(buf, "KGMP", 4U);
    buf[4] = type;
    memcpy(buf + 5U, id, 6U);
    memset(buf + 11U, 0, KG_MP_NAME_MAX);
    strncpy((char *)buf + 11U, s_local_name, KG_MP_NAME_MAX - 1U);
    buf[23] = s_player_count;
    buf[24] = (uint8_t)(plen > KG_MP_MAX_PAYLOAD ? KG_MP_MAX_PAYLOAD : plen);
    if (plen > 0U) {
        memcpy(buf + KG_MP_HDR, payload, buf[24]);
    }
}

/* ---------- receive thread ---------- */
static void recv_thread(void *arg)
{
    (void)arg;
    uint8_t buf[KG_MP_RECV_BUF];
    TUYA_IP_ADDR_T from_ip = 0U;
    uint16_t from_port = 0U;
    while (s_running) {
        int n = tal_net_recvfrom(s_fd, buf, sizeof(buf), &from_ip, &from_port);
        if (n < (int)KG_MP_HDR) continue;
        if (memcmp(buf, "KGMP", 4U) != 0) continue;

        uint8_t type = buf[4];
        kg_mp_msg_t m;
        memset(&m, 0, sizeof(m));
        id_copy(m.id, buf + 5U);
        m.payload_len = buf[24];
        if (m.payload_len > (uint16_t)(n - (int)KG_MP_HDR)) {
            m.payload_len = (uint16_t)(n - (int)KG_MP_HDR);
        }
        if (m.payload_len > 0U) {
            memcpy(m.payload, buf + KG_MP_HDR, m.payload_len);
        }
        m.from_ip = from_ip;
        m.from_port = from_port;

        tal_mutex_lock(s_state_mutex);
        bool is_self = id_equal(m.id, s_local_id);
        tal_mutex_unlock(s_state_mutex);
        if (is_self) continue; /* ignore our own broadcast */

        switch (type) {
        case KG_MP_W_HELLO:
            if (s_hosting) {
                /* A scanner is looking: answer with our room advert, carrying
                 * our game kind so differently-themed rooms are distinguishable. */
                uint8_t payload[1U];
                payload[0] = s_game_id;
                uint8_t out[KG_MP_HDR + 1U];
                pack_msg(out, KG_MP_W_ROOM, s_local_id, payload, sizeof(payload));
                (void)tal_net_send_to(s_fd, out, KG_MP_HDR + sizeof(payload),
                                      TY_IPADDR_BROADCAST, KG_MP_PORT);
            }
            break;
        case KG_MP_W_ROOM: {
            if (!s_scanning) break;
            char name[KG_MP_NAME_MAX];
            memset(name, 0, sizeof(name));
            strncpy(name, (const char *)buf + 11U, KG_MP_NAME_MAX - 1U);
            tal_mutex_lock(s_state_mutex);
            uint8_t slot = KG_MP_MAX_ROOMS;
            for (uint8_t i = 0U; i < KG_MP_MAX_ROOMS; i++) {
                if (id_equal(s_rooms[i].id, m.id)) { slot = i; break; }
            }
            if (slot == KG_MP_MAX_ROOMS) {
                for (uint8_t i = 0U; i < KG_MP_MAX_ROOMS; i++) {
                    if (s_rooms[i].last_seen == 0U) { slot = i; break; }
                }
            }
            if (slot == KG_MP_MAX_ROOMS) {
                /* replace the oldest */
                slot = 0U;
                for (uint8_t i = 1U; i < KG_MP_MAX_ROOMS; i++) {
                    if (s_rooms[i].last_seen < s_rooms[slot].last_seen) slot = i;
                }
            }
            id_copy(s_rooms[slot].id, m.id);
            strncpy(s_rooms[slot].name, name, KG_MP_NAME_MAX - 1U);
            s_rooms[slot].players = buf[23];
            s_rooms[slot].game_id = (m.payload_len >= 1U) ? m.payload[0] : KG_MP_GAME_BILLIARD;
            s_rooms[slot].ip = from_ip;
            s_rooms[slot].last_seen = tal_system_get_millisecond();
            tal_mutex_unlock(s_state_mutex);
            m.type = KG_MP_EVT_ROOM_FOUND;
            q_push(&m);
            break;
        }
        case KG_MP_W_JOIN:
            if (s_hosting) {
                uint8_t payload[8U];
                tal_mutex_lock(s_state_mutex);
                add_player(m.id);
                /* Tell the newcomer its seat index.  The payload carries the
                 * target MAC so a second guest cannot claim another's seat. */
                payload[0] = s_player_count;
                payload[1] = index_of_id(m.id);
                memcpy(&payload[2U], m.id, 6U);
                tal_mutex_unlock(s_state_mutex);
                uint8_t out[KG_MP_HDR + 8U];
                pack_msg(out, KG_MP_W_ACCEPT, s_local_id, payload, sizeof(payload));
                (void)tal_net_send_to(s_fd, out, KG_MP_HDR + sizeof(payload),
                                      TY_IPADDR_BROADCAST, KG_MP_PORT);
                m.type = KG_MP_EVT_JOIN_REQ;
                q_push(&m);
            }
            break;
        case KG_MP_W_ACCEPT:
            if (s_role == KG_MP_JOINING) {
                tal_mutex_lock(s_state_mutex);
                s_role = KG_MP_PLAYING;
                s_player_count = (m.payload_len > 0U) ? m.payload[0] : 2U;
                /* Claim the seat only if this ACCEPT is addressed to us. */
                if (m.payload_len >= 8U &&
                    memcmp(&m.payload[2U], s_local_id, 6U) == 0) {
                    s_local_index = m.payload[1U];
                }
                tal_mutex_unlock(s_state_mutex);
                m.type = KG_MP_EVT_JOINED;
                q_push(&m);
            }
            break;
        case KG_MP_W_START:
            m.type = KG_MP_EVT_START;
            q_push(&m);
            break;
        case KG_MP_W_STATE:
            m.type = KG_MP_EVT_STATE;
            q_push(&m);
            break;
        case KG_MP_W_INPUT:
            m.type = KG_MP_EVT_INPUT;
            q_push(&m);
            break;
        case KG_MP_W_LEAVE:
            m.type = KG_MP_EVT_LEAVE;
            q_push(&m);
            break;
        default:
            break;
        }
    }
}

/* ---------- public API ---------- */
OPERATE_RET kg_mp_init(void)
{
    if (s_fd >= 0) return OPRT_OK;

    kg_mp_get_local_id(s_local_id);
    memset(&s_rooms, 0, sizeof(s_rooms));
    memset(&s_queue, 0, sizeof(s_queue));

    if (s_state_mutex == NULL && tal_mutex_create_init(&s_state_mutex) != OPRT_OK) {
        return OPRT_COM_ERROR;
    }
    if (s_queue.mutex == NULL && tal_mutex_create_init(&s_queue.mutex) != OPRT_OK) {
        return OPRT_COM_ERROR;
    }

    s_fd = tal_net_socket_create(PROTOCOL_UDP);
    if (s_fd < 0) {
        PR_ERR("kg mp: UDP socket create failed");
        return OPRT_COM_ERROR;
    }
    TUYA_IP_ADDR_T any = 0U;
    if (tal_net_bind(s_fd, any, KG_MP_PORT) != 0U) {
        PR_ERR("kg mp: UDP bind %u failed", KG_MP_PORT);
        tal_net_close(s_fd);
        s_fd = -1;
        return OPRT_COM_ERROR;
    }
    (void)tal_net_set_broadcast(s_fd);
    /* Make recvfrom non-blocking-ish via a short receive timeout so the
     * thread can notice s_running=false without being stuck forever. */
    (void)tal_net_set_timeout(s_fd, 500, TRANS_RECV);

    s_running = true;
    THREAD_CFG_T tcfg = {
        .stackDepth = KG_MP_STACK,
        .priority   = THREAD_PRIO_3,
        .thrdname   = "kg_mp_recv",
    };
    if (tal_thread_create_and_start(&s_thread, NULL, NULL,
                                    recv_thread, NULL, &tcfg) != OPRT_OK) {
        s_running = false;
        tal_net_close(s_fd);
        s_fd = -1;
        return OPRT_COM_ERROR;
    }
    PR_NOTICE("kg mp: UDP listening on %u id=%02X%02X%02X%02X%02X%02X",
              KG_MP_PORT, s_local_id[0], s_local_id[1], s_local_id[2],
              s_local_id[3], s_local_id[4], s_local_id[5]);
    return OPRT_OK;
}

void kg_mp_deinit(void)
{
    s_running = false;
    s_scanning = false;
    s_hosting = false;
    s_role = KG_MP_IDLE;
    if (s_thread != NULL) {
        tal_thread_delete(s_thread);
        s_thread = NULL;
    }
    if (s_fd >= 0) {
        tal_net_close(s_fd);
        s_fd = -1;
    }
}

void kg_mp_get_local_id(uint8_t id[6])
{
    NW_MAC_S mac;
    memset(&mac, 0, sizeof(mac));
    if (tal_wifi_get_mac(WF_STATION, &mac) == OPRT_OK) {
        memcpy(id, mac.mac, 6U);
    } else {
        /* Fallback: fixed-but-unique-ish id if WiFi is not up yet. */
        memcpy(id, "KGMP00", 6U);
    }
}

const char *kg_mp_local_name(void)
{
    return s_local_name;
}

void kg_mp_scan_start(void)
{
    kg_mp_init();
    tal_mutex_lock(s_state_mutex);
    memset(s_rooms, 0, sizeof(s_rooms));
    s_scanning = true;
    s_hosting = false;
    s_role = KG_MP_SCANNING;
    s_next_hello = 0U;
    tal_mutex_unlock(s_state_mutex);
}

void kg_mp_scan_stop(void)
{
    tal_mutex_lock(s_state_mutex);
    s_scanning = false;
    if (s_role == KG_MP_SCANNING) s_role = KG_MP_IDLE;
    tal_mutex_unlock(s_state_mutex);
}

void kg_mp_host_start(void)
{
    kg_mp_init();
    tal_mutex_lock(s_state_mutex);
    s_hosting = true;
    s_scanning = false;
    s_role = KG_MP_HOSTING;
    s_player_count = 1U; /* host is player 0 */
    s_local_index = 0U;
    id_copy(s_players[0], s_local_id);
    s_next_room = 0U;
    tal_mutex_unlock(s_state_mutex);
}

void kg_mp_host_stop(void)
{
    tal_mutex_lock(s_state_mutex);
    s_hosting = false;
    s_player_count = 0U;
    if (s_role == KG_MP_HOSTING || s_role == KG_MP_PLAYING) s_role = KG_MP_IDLE;
    tal_mutex_unlock(s_state_mutex);
}

void kg_mp_host_begin_game(uint8_t rule)
{
    /* START carries [game_id, rule] so every guest initializes the same game
     * and the same rule.  Guests of a different game ignore this START. */
    uint8_t payload[2U];
    payload[0] = s_game_id;
    payload[1] = rule;
    uint8_t out[KG_MP_HDR + 2U];
    pack_msg(out, KG_MP_W_START, s_local_id, payload, sizeof(payload));
    (void)tal_net_send_to(s_fd, out, KG_MP_HDR + sizeof(payload),
                          TY_IPADDR_BROADCAST, KG_MP_PORT);
    tal_mutex_lock(s_state_mutex);
    s_role = KG_MP_PLAYING;
    tal_mutex_unlock(s_state_mutex);
}

void kg_mp_set_game(uint8_t game_id)
{
    s_game_id = game_id;
}

uint8_t kg_mp_game(void)
{
    return s_game_id;
}

bool kg_mp_join(const kg_mp_room_t *room)
{
    if (room == NULL || s_fd < 0) return false;
    uint8_t out[KG_MP_HDR];
    pack_msg(out, KG_MP_W_JOIN, s_local_id, NULL, 0U);
    if (tal_net_send_to(s_fd, out, KG_MP_HDR, TY_IPADDR_BROADCAST, KG_MP_PORT) < 0) {
        return false;
    }
    tal_mutex_lock(s_state_mutex);
    s_scanning = false;
    s_role = KG_MP_JOINING;
    tal_mutex_unlock(s_state_mutex);
    return true;
}

void kg_mp_leave(void)
{
    if (s_fd >= 0) {
        uint8_t out[KG_MP_HDR];
        pack_msg(out, KG_MP_W_LEAVE, s_local_id, NULL, 0U);
        /* UDP is lossy and this one-shot packet was the only "I left" signal:
         * if it was dropped the peer stayed on the board/game screen forever.
         * Send a short burst so at least one copy arrives. */
        for (uint8_t i = 0U; i < 3U; i++) {
            (void)tal_net_send_to(s_fd, out, KG_MP_HDR, TY_IPADDR_BROADCAST, KG_MP_PORT);
            tal_system_sleep(10U);
        }
    }
    tal_mutex_lock(s_state_mutex);
    s_hosting = false;
    s_scanning = false;
    s_player_count = 0U;
    s_role = KG_MP_IDLE;
    tal_mutex_unlock(s_state_mutex);
}

void kg_mp_tick(uint32_t now_ms)
{
    tal_mutex_lock(s_state_mutex);
    bool scanning = s_scanning;
    bool hosting = s_hosting;
    tal_mutex_unlock(s_state_mutex);

    if (scanning && now_ms >= s_next_hello) {
        s_next_hello = now_ms + KG_MP_HELLO_MS;
        uint8_t out[KG_MP_HDR];
        pack_msg(out, KG_MP_W_HELLO, s_local_id, NULL, 0U);
        (void)tal_net_send_to(s_fd, out, KG_MP_HDR, TY_IPADDR_BROADCAST, KG_MP_PORT);
    }
    if (hosting && now_ms >= s_next_room) {
        s_next_room = now_ms + KG_MP_HELLO_MS;
        uint8_t payload[1U];
        payload[0] = s_game_id;
        uint8_t out[KG_MP_HDR + 1U];
        pack_msg(out, KG_MP_W_ROOM, s_local_id, payload, sizeof(payload));
        (void)tal_net_send_to(s_fd, out, KG_MP_HDR + sizeof(payload),
                              TY_IPADDR_BROADCAST, KG_MP_PORT);
    }
}

bool kg_mp_poll(kg_mp_msg_t *msg)
{
    if (msg == NULL) return false;
    bool got = false;
    tal_mutex_lock(s_queue.mutex);
    if (s_queue.count > 0U) {
        *msg = s_queue.items[s_queue.head];
        s_queue.head = (uint8_t)((s_queue.head + 1U) % KG_MP_QUEUE_DEPTH);
        s_queue.count--;
        got = true;
    }
    tal_mutex_unlock(s_queue.mutex);
    return got;
}

uint8_t kg_mp_rooms(kg_mp_room_t *out, uint8_t cap)
{
    uint8_t n = 0U;
    uint32_t now = tal_system_get_millisecond();
    tal_mutex_lock(s_state_mutex);
    for (uint8_t i = 0U; i < KG_MP_MAX_ROOMS && n < cap; i++) {
        if (s_rooms[i].last_seen == 0U) continue;
        if ((uint32_t)(now - s_rooms[i].last_seen) > KG_MP_ROOM_TTL_MS) {
            s_rooms[i].last_seen = 0U; /* expired */
            continue;
        }
        out[n++] = s_rooms[i];
    }
    tal_mutex_unlock(s_state_mutex);
    return n;
}

bool kg_mp_send(kg_mp_event_t type, const uint8_t *payload, uint16_t len)
{
    if (s_fd < 0) return false;
    uint8_t wire;
    switch (type) {
    case KG_MP_EVT_STATE: wire = KG_MP_W_STATE; break;
    case KG_MP_EVT_INPUT: wire = KG_MP_W_INPUT; break;
    case KG_MP_EVT_LEAVE: wire = KG_MP_W_LEAVE; break;
    case KG_MP_EVT_START: wire = KG_MP_W_START; break;
    default: return false;
    }
    uint8_t buf[KG_MP_HDR + KG_MP_MAX_PAYLOAD];
    pack_msg(buf, wire, s_local_id, payload, len);
    return tal_net_send_to(s_fd, buf, (uint32_t)(KG_MP_HDR + len),
                           TY_IPADDR_BROADCAST, KG_MP_PORT) >= 0;
}

kg_mp_role_t kg_mp_role(void)
{
    return s_role;
}

uint8_t kg_mp_player_count(void)
{
    return s_player_count;
}

bool kg_mp_is_host(void)
{
    return s_hosting;
}

uint8_t kg_mp_local_index(void)
{
    return s_local_index;
}

uint8_t kg_mp_index_of_id(const uint8_t id[6])
{
    uint8_t idx;
    tal_mutex_lock(s_state_mutex);
    idx = index_of_id(id);
    tal_mutex_unlock(s_state_mutex);
    return idx;
}
