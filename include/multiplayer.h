/**
 * @file multiplayer.h
 * @brief LAN UDP room discovery + state sync for local multiplayer games.
 *
 * Design: a single low-priority thread blocks in tal_net_recvfrom() and only
 * pushes parsed messages into a mutex-protected ring queue. The 5ms game
 * loop calls kg_mp_poll() to drain events non-blockingly -- no socket call
 * ever touches the render loop (avoids the MQTT-yield UI stall).
 */
#ifndef KI_GAME_MULTIPLAYER_H
#define KI_GAME_MULTIPLAYER_H

#include <stdbool.h>
#include <stdint.h>

#include "tuya_cloud_types.h"

#define KG_MP_PORT          9100U
#define KG_MP_MAX_ROOMS     8U
#define KG_MP_MAX_PLAYERS   5U
#define KG_MP_NAME_MAX      12U
#define KG_MP_MSG_MAX       160U
#define KG_MP_QUEUE_DEPTH   16U
#define KG_MP_HELLO_MS      2000U
#define KG_MP_ROOM_TTL_MS   6000U
#define KG_MP_MAX_PAYLOAD   128U

/* Game kind carried in ROOM adverts and START so different games' rooms do
 * not mix in the scan list and guests only start the matching game. */
#define KG_MP_GAME_BILLIARD 0U
#define KG_MP_GAME_GOMOKU   1U
#define KG_MP_GAME_XIANGQI  2U

typedef enum {
    KG_MP_EVT_NONE = 0,
    KG_MP_EVT_ROOM_FOUND,   /* a host announced a room (refresh list) */
    KG_MP_EVT_JOIN_REQ,     /* a device asked to join our room */
    KG_MP_EVT_JOINED,       /* we were accepted into a room */
    KG_MP_EVT_START,        /* host started the game */
    KG_MP_EVT_STATE,        /* host broadcast table state */
    KG_MP_EVT_INPUT,        /* a player sent an input */
    KG_MP_EVT_LEAVE,
} kg_mp_event_t;

typedef struct {
    kg_mp_event_t type;
    uint8_t  id[6];          /* MAC address of sender */
    uint8_t  payload[KG_MP_MAX_PAYLOAD];
    uint16_t payload_len;
    uint32_t from_ip;
    uint16_t from_port;
} kg_mp_msg_t;

typedef struct {
    uint8_t  id[6];
    char     name[KG_MP_NAME_MAX];
    uint8_t  players;
    uint8_t  game_id;       /* KG_MP_GAME_* from the room advert */
    uint32_t last_seen;
    uint32_t ip;
} kg_mp_room_t;

typedef enum {
    KG_MP_IDLE = 0,
    KG_MP_SCANNING,          /* looking for rooms */
    KG_MP_HOSTING,           /* we created a room, waiting for players */
    KG_MP_JOINING,           /* we sent a join request */
    KG_MP_PLAYING,           /* game in progress */
} kg_mp_role_t;

OPERATE_RET kg_mp_init(void);
void        kg_mp_deinit(void);

/** Fill id from the device WiFi MAC. */
void kg_mp_get_local_id(uint8_t id[6]);
const char *kg_mp_local_name(void);

/** Start/stop scanning for rooms (broadcasts HELLO, collects ROOM announcements). */
void kg_mp_scan_start(void);
void kg_mp_scan_stop(void);

/** Create a room: we become host and answer join requests. */
void kg_mp_host_start(void);
void kg_mp_host_stop(void);
/** Set the game kind this device is hosting/joining (KG_MP_GAME_*).  It is
 *  carried in ROOM adverts and START so rooms of different games are visible
 *  separately and a guest never starts the wrong game.  Call before
 *  host_start()/scan_start(). */
void kg_mp_set_game(uint8_t game_id);
uint8_t kg_mp_game(void);

/** Host: begin the game, notifying all joined players.  rule is a game-specific
 *  byte (billiards: 0=snooker, 1=Chinese-8; chess games: 0).  START payload is
 *  [game_id, rule] so the guest picks the right game and rule. */
void kg_mp_host_begin_game(uint8_t rule);

/** Join a room discovered by scan. */
bool kg_mp_join(const kg_mp_room_t *room);
void kg_mp_leave(void);

/** Broadcast our periodic announcement / heartbeat. Call from the 5ms loop. */
void kg_mp_tick(uint32_t now_ms);

/** Drain one pending event into msg. Returns false when the queue is empty. */
bool kg_mp_poll(kg_mp_msg_t *msg);

/** Room list snapshot (scanning mode). Returns count. */
uint8_t kg_mp_rooms(kg_mp_room_t *out, uint8_t cap);

/** Send arbitrary payload to the current peer/host (broadcast on LAN). */
bool kg_mp_send(kg_mp_event_t type, const uint8_t *payload, uint16_t len);

kg_mp_role_t kg_mp_role(void);
uint8_t      kg_mp_player_count(void);
bool         kg_mp_is_host(void);

/** Seat index assigned when joining (host is always 0). Used by the game to
 *  gate input to the player whose turn it is. Returns 0 until ACCEPT arrives. */
uint8_t      kg_mp_local_index(void);
/** Resolve a sender MAC to its seat index, or 0xFF if unknown. Host only. */
uint8_t      kg_mp_index_of_id(const uint8_t id[6]);

#endif /* KI_GAME_MULTIPLAYER_H */
