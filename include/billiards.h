/**
 * @file billiards.h
 * @brief Simplified pool/billiards game logic, independent of display/input.
 *
 * Design notes (rewrite 2026-12-07):
 *  - Physics is a fixed 125Hz step (BIL_STEP_MS=8), the same cadence the
 *    breakout ball uses.  Velocity is signed int16 in 1/16 px per step with
 *    a 4-bit sub-pixel accumulator, so 16 == 1 px/step.  The renderer reads
 *    step_accum to interpolate the ball *between* physics steps, which is
 *    what makes the motion glide instead of jumping one pixel at a time.
 *  - Friction is a constant deceleration with a fractional accumulator per
 *    axis.  Speed falls linearly (with a gentler tail below 8 units) and the
 *    ball comes to rest naturally -- no speed threshold that snaps it to 0.
 *  - Every velocity is clamped to BIL_MAX_V and wall bounces force an inward
 *    velocity, so a ball pinned on a rail can never self-excite / overflow.
 *  - Two rule sets share the same physics engine: snooker (22 balls) and
 *    Chinese 8-ball (cue + 15 numbered).  The active rule is chosen before
 *    the game starts and is part of the serialized state so both devices in
 *    a LAN match use the same rules.
 */
#ifndef KI_GAME_BILLIARDS_H
#define KI_GAME_BILLIARDS_H

#include <stdbool.h>
#include <stdint.h>

#define BIL_TABLE_W        280U
#define BIL_TABLE_H        132U
#define BIL_RAIL           8U
#define BIL_BALL_R         4U
#define BIL_BALL_COUNT     22U           /* capacity = max(snooker 22, 8ball 16) */
#define BIL_MAX_PLAYERS    5U
#define BIL_POCKET_R       8U

/* Chinese 8-ball groups.  Ball colour == its printed number so the renderer
 * can tell solids from stripes with a single comparison:
 *   ball 0        = cue
 *   balls 1..7    = solids  (full colour, group BIL_GROUP_SOLID)
 *   ball  8       = the 8-ball (black)
 *   balls 9..15   = stripes  (group BIL_GROUP_STRIPE) */
#define BIL_GROUP_NONE     0U            /* not assigned yet (before the break) */
#define BIL_GROUP_SOLID    1U            /* 1..7 */
#define BIL_GROUP_STRIPE   2U            /* 9..15 */
#define BIL_NO_PLAYER      0xFFU
#define BIL_NO_BALL        0xFFU

#define BIL_STEP_MS        8U            /* 125Hz physics, matches breakout */
#define BIL_SUB_BITS       4U
#define BIL_SUB_MASK       15U
#define BIL_MAX_V          96U           /* 6 px/step hard cap, no int16 overflow */
#define BIL_SHOT_SPEED     72U           /* full power ~4.5px/step ~= 560px/s */
#define BIL_SHOT_MIN       3U            /* near-zero power = gentle nudge */
#define BIL_FRICTION_NUM   4U            /* decel NUM/DEN velocity units per step */
#define BIL_FRICTION_DEN   24U
#define BIL_FRICTION_TAIL_NUM 2U         /* gentler decel below 8 units */
#define BIL_FRICTION_TAIL_V   8U
#define BIL_WALL_BOUNCE    90U           /* rail restitution, percent */
#define BIL_BALL_REST      96U           /* ball-ball restitution, percent */
#define BIL_ANGLE_STEP     3U            /* degrees per encoder detent (fine aim) */
#define BIL_POWER_MIN      0U            /* charge starts from ZERO, not mid-bar */
#define BIL_POWER_MAX      100U
#define BIL_POWER_MS       8U            /* ms per +1 power while charging */
#define BIL_TURN_MS        400U
#define BIL_CUE_X          (BIL_TABLE_W / 7U)   /* baulk D, left of centre */
#define BIL_CUE_Y          (BIL_TABLE_H / 2U)
#define BIL_FLASH_TICKS    18U           /* white flash after a hit (physics steps) */
#define BIL_MAX_STEPS      12U           /* cap catch-up steps after a stalled loop */

typedef enum {
    BIL_RULE_SNOOKER = 0,   /* 1 cue + 15 red + 6 colour = 22 balls */
    BIL_RULE_CHINESE8 = 1,  /* 1 cue + 15 numbered = 16 balls */
} bil_rule_t;

typedef enum {
    BIL_READY = 0,      /* aiming: knob rotates angle, press charges power */
    BIL_CHARGING,       /* press held, power rising */
    BIL_ROLLING,        /* balls in motion, wait for rest */
    BIL_TURN_END,       /* show result briefly, then next player */
    BIL_OVER,           /* game finished (table cleared / 8-ball decided) */
} bil_state_t;

typedef struct {
    int16_t x, y;       /* centre in table coords, integer px */
    int16_t vx, vy;     /* 1/16 px per physics step (signed) */
    uint8_t sub_x, sub_y; /* 0..15 sub-pixel remainder */
    bool    active;
    uint8_t color;      /* snooker: 0=cue,1=red..7=black; 8ball: printed number */
    uint8_t flash;      /* >0: ball just took a hit (kept for physics, no recolour) */
    uint16_t fric_acc_x; /* fractional deceleration carry, per axis */
    uint16_t fric_acc_y;
} bil_ball_t;

typedef struct {
    bil_ball_t balls[BIL_BALL_COUNT];
    bil_state_t state;
    bil_rule_t  rule;           /* active rule set, synced host -> guest */
    uint16_t    angle_deg;       /* 0=right, 90=down (screen coords) */
    uint8_t     power;           /* 0..100, starts at 0 on charge */
    uint8_t     charge_accum;    /* ms accumulator for charging (transient) */
    uint8_t     current_player;  /* index into player list (host manages) */
    uint8_t     player_count;
    uint8_t     pocketed[BIL_BALL_COUNT]; /* which player pocketed ball i */
    uint8_t     pocketed_count;
    uint32_t    step_accum;      /* ms carried toward the next physics step;
                                  * renderer interpolates within it */
    uint32_t    turn_end_at;
    uint8_t     last_pocket;     /* index of last pocketed ball, 0xff=none */
    bool        scratch;         /* cue ball pocketed this shot */
    bool        need_redraw;

    /* ---- Chinese 8-ball rule state (unused for snooker) ---- */
    uint8_t     player_group[BIL_MAX_PLAYERS]; /* BIL_GROUP_* assigned per seat */
    bool        broken;          /* opening break has been taken */
    uint8_t     first_hit;       /* first object ball cue touched this shot, 0xff=none */
    uint8_t     winner;          /* BIL_NO_PLAYER=unfinished, else winning seat */
    bool        continue_turn;   /* shooter legally potted -> keeps the turn */
    bool        foul;            /* foul on the just-finished shot (for UI hint) */
    bool        potted[BIL_BALL_COUNT]; /* balls potted during the current shot */
} bil_game_t;

/** Initialize a table with the given rule set. */
void bil_init(bil_game_t *g, uint8_t player_count, bil_rule_t rule);
void bil_reset(bil_game_t *g);

/** Number of balls actually in play for the active rule. */
uint8_t bil_ball_count(const bil_game_t *g);

/** sin/cos in x1000 fixed point for a 0..359 degree angle. */
int16_t bil_sin1000(uint16_t deg);
int16_t bil_cos1000(uint16_t deg);

/** Rotate aim by dir * BIL_ANGLE_STEP degrees (wraps 0..355). Returns true if changed. */
bool bil_rotate(bil_game_t *g, int dir);
/** Start/recharge power. */
void bil_charge_start(bil_game_t *g);
/** Advance charge while held; returns true when power changed. */
bool bil_charge_tick(bil_game_t *g, uint32_t dt_ms);
/** Release press: keep the current power, stay in READY. */
void bil_charge_stop(bil_game_t *g);
/** Shoot the cue ball at the current angle/power. Returns true if fired. */
bool bil_shoot(bil_game_t *g);

/** Advance physics by dt_ms; returns true when the table changed. */
bool bil_tick(bil_game_t *g, uint32_t dt_ms);
/** True when no ball is moving. */
bool bil_at_rest(const bil_game_t *g);

/** Chinese 8-ball group of a numbered ball (0=cue, 8=eight). */
uint8_t  bil_ball_group(uint8_t ball_index);
/** True when every ball of grp has been pocketed (only meaningful if grp set). */
bool     bil_group_cleared(const bil_game_t *g, uint8_t grp);

/** Serialise/deserialise the table for host->client sync. */
uint16_t bil_serialize(const bil_game_t *g, uint8_t *buf, uint16_t cap);
bool     bil_deserialize(bil_game_t *g, const uint8_t *buf, uint16_t len);

#endif /* KI_GAME_BILLIARDS_H */
