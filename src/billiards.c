/**
 * @file billiards.c
 * @brief Simplified pool physics. Integer fixed-step integration, no floats.
 *
 * The renderer interpolates ball motion inside a physics step using
 * g->step_accum, exactly as the breakout ball does, so a 125Hz physics step
 * still produces smooth per-frame motion on the 60fps display loop.
 */
#include "billiards.h"

#include <string.h>

static int16_t clamp_v(int32_t v)
{
    if (v > (int32_t)BIL_MAX_V) return (int16_t)BIL_MAX_V;
    if (v < -(int32_t)BIL_MAX_V) return -(int16_t)BIL_MAX_V;
    return (int16_t)v;
}

static int32_t iabs32(int32_t v)
{
    return (v < 0) ? -v : v;
}

/* Constant deceleration with fractional carry.  Below BIL_FRICTION_TAIL_V
 * the deceleration is gentler, so a slow ball glides to a stop instead of
 * snapping off in one visible step.  Speed reaches exactly 0 by exhaustion. */
static int16_t apply_friction(int16_t v, uint16_t *acc)
{
    int32_t av = iabs32(v);
    if (av == 0) {
        *acc = 0U;
        return 0;
    }
    uint32_t num = (av <= (int32_t)BIL_FRICTION_TAIL_V)
                       ? (uint32_t)BIL_FRICTION_TAIL_NUM
                       : (uint32_t)BIL_FRICTION_NUM;
    uint32_t frac = (uint32_t)(*acc) + num;
    int32_t nv = av;
    while (frac >= BIL_FRICTION_DEN) {
        frac -= BIL_FRICTION_DEN;
        nv--;
    }
    *acc = (uint16_t)frac;
    if (nv < 0) nv = 0;
    return (int16_t)(v < 0 ? -nv : nv);
}

/* Rail bounce: always force an inward velocity >= 1 so a ball touching a
 * cushion can never feed its own remainder back and stick/overflow. */
static int16_t bounce_inward(int16_t v, bool positive)
{
    int32_t mag = iabs32(v) * (int32_t)BIL_WALL_BOUNCE / 100;
    if (mag < 1) mag = 1;
    return (int16_t)(positive ? mag : -mag);
}

/* Pocket centres in table coordinates. */
typedef struct { uint16_t x, y; } pocket_t;
static const pocket_t s_pockets[6] = {
    {0U, 0U}, {BIL_TABLE_W / 2U, 0U}, {BIL_TABLE_W, 0U},
    {0U, BIL_TABLE_H}, {BIL_TABLE_W / 2U, BIL_TABLE_H}, {BIL_TABLE_W, BIL_TABLE_H},
};

/* Snooker colours: 0 cue, 1 red, 2 yellow, 3 green, 4 brown,
 * 5 blue, 6 pink, 7 black.  Index 0 is the cue; 1..15 are the reds;
 * 16..21 are yellow/green/brown/blue/pink/black. */
static const uint8_t s_snooker_colors[BIL_BALL_COUNT] = {
    0U,
    1U, 1U, 1U, 1U, 1U, 1U, 1U, 1U, 1U, 1U, 1U, 1U, 1U, 1U, 1U,
    2U, 3U, 4U, 5U, 6U, 7U,
};

/* Standard Chinese-8 triangle: colour == printed number (index i = ball i). */
static const uint8_t s_8ball_colors[BIL_BALL_COUNT] = {
    0U,
    1U, 2U, 3U, 4U, 5U, 6U, 7U, 8U,
    9U, 10U, 11U, 12U, 13U, 14U, 15U,
    0U, 0U, 0U, 0U, 0U, 0U,   /* unused capacity (snooker-only slots) */
};

/* Snooker opening layout: cue on the baulk half, 15 reds in a 1+2+3+4+5
 * triangle on the foot spot, six colours on their snooker spots. */
static void place_snooker(bil_game_t *g)
{
    const int16_t cy = (int16_t)(BIL_TABLE_H / 2U);
    const int16_t gap = (int16_t)(BIL_BALL_R * 2U + 1U);
    memset(g->balls, 0, sizeof(g->balls));
    for (uint8_t i = 0U; i < BIL_BALL_COUNT; i++) {
        g->balls[i].active = true;
        g->balls[i].color  = s_snooker_colors[i];
    }
    g->balls[0].x = (int16_t)BIL_CUE_X;
    g->balls[0].y = (int16_t)BIL_CUE_Y;

    const int16_t apex_x = (int16_t)(BIL_TABLE_W * 17U / 24U);
    uint8_t n = 1U;
    for (uint8_t r = 0U; r < 5U; r++) {
        for (uint8_t c = 0U; c <= r; c++) {
            int16_t off = (int16_t)((int16_t)c * gap - (int16_t)r * gap / 2);
            g->balls[n].x = (int16_t)(apex_x + (int16_t)r * gap);
            g->balls[n].y = (int16_t)(cy + off);
            n++;
        }
    }
    static const int16_t spot[6][2] = {
        { 40,  40}, { 40,  92}, { 64,  66},
        {114,  66}, {172,  66}, {256,  66},
    };
    for (uint8_t k = 0U; k < 6U; k++) {
        g->balls[16U + k].x = spot[k][0];
        g->balls[16U + k].y = spot[k][1];
    }
}

/* Chinese-8 triangle: apex = 1, 8-ball in the centre of the 3rd row,
 * the two back corners are one solid and one stripe. */
static void place_8ball(bil_game_t *g)
{
    const int16_t cy   = (int16_t)(BIL_TABLE_H / 2U);
    const int16_t gap  = (int16_t)(BIL_BALL_R * 2U + 1U);
    const int16_t step = (int16_t)(gap * 7U / 8U);   /* ~cos30 * pitch */
    memset(g->balls, 0, sizeof(g->balls));
    for (uint8_t i = 0U; i < BIL_BALL_COUNT; i++) {
        g->balls[i].active = (i < 16U);
        g->balls[i].color  = s_8ball_colors[i];
    }
    g->balls[0].x = (int16_t)BIL_CUE_X;
    g->balls[0].y = (int16_t)BIL_CUE_Y;

    static const uint8_t rack[15] = {
        1U,
        9U, 2U,
        10U, 8U, 3U,
        11U, 14U, 15U, 4U,
        12U, 13U, 7U, 6U, 5U,
    };
    const int16_t apex_x = (int16_t)(BIL_TABLE_W * 2U / 3U);
    uint8_t n = 0U;
    for (uint8_t r = 0U; r < 5U; r++) {
        for (uint8_t c = 0U; c <= r; c++) {
            int16_t off = (int16_t)((int16_t)c * gap - (int16_t)r * gap / 2);
            uint8_t ball_no = rack[n++];
            g->balls[ball_no].x = (int16_t)(apex_x + (int16_t)r * step);
            g->balls[ball_no].y = (int16_t)(cy + off);
        }
    }
}

static void place_rack(bil_game_t *g)
{
    if (g->rule == BIL_RULE_CHINESE8) place_8ball(g);
    else                              place_snooker(g);
}

uint8_t bil_ball_count(const bil_game_t *g)
{
    return (g != NULL && g->rule == BIL_RULE_CHINESE8) ? 16U : BIL_BALL_COUNT;
}

void bil_init(bil_game_t *g, uint8_t player_count, bil_rule_t rule)
{
    if (g == NULL) return;
    memset(g, 0, sizeof(*g));
    g->rule = (rule == BIL_RULE_CHINESE8) ? BIL_RULE_CHINESE8 : BIL_RULE_SNOOKER;
    g->player_count = (player_count == 0U) ? 1U : player_count;
    g->angle_deg = 0U;
    g->power = BIL_POWER_MIN;
    g->current_player = 0U;
    /* 8-ball: table starts open (no groups) and untouched. */
    g->winner = BIL_NO_PLAYER;
    g->first_hit = BIL_NO_BALL;
    for (uint8_t i = 0U; i < BIL_MAX_PLAYERS; i++) {
        g->player_group[i] = BIL_GROUP_NONE;
    }
    place_rack(g);
    g->state = BIL_READY;
    g->need_redraw = true;
}

void bil_reset(bil_game_t *g)
{
    if (g == NULL) return;
    bil_init(g, g->player_count, g->rule);
}

bool bil_rotate(bil_game_t *g, int dir)
{
    if (g == NULL || (g->state != BIL_READY && g->state != BIL_CHARGING)) {
        return false;
    }
    uint16_t a = g->angle_deg;
    if (dir > 0) {
        a = (uint16_t)((a + BIL_ANGLE_STEP) % 360U);
    } else {
        a = (uint16_t)((a + 360U - BIL_ANGLE_STEP) % 360U);
    }
    if (a == g->angle_deg) return false;
    g->angle_deg = a;
    g->need_redraw = true;
    return true;
}

void bil_charge_start(bil_game_t *g)
{
    if (g == NULL || g->state != BIL_READY) return;
    g->state = BIL_CHARGING;
    g->power = BIL_POWER_MIN;
    g->charge_accum = 0U;
    g->need_redraw = true;
}

bool bil_charge_tick(bil_game_t *g, uint32_t dt_ms)
{
    if (g == NULL || g->state != BIL_CHARGING) return false;
    uint16_t acc = (uint16_t)(g->charge_accum + dt_ms);
    uint16_t inc = 0U;
    while (acc >= BIL_POWER_MS) {
        acc = (uint16_t)(acc - BIL_POWER_MS);
        inc++;
    }
    g->charge_accum = (uint8_t)acc;
    if (inc == 0U) return false;
    uint16_t p = (uint16_t)(g->power + inc);
    if (p > BIL_POWER_MAX) p = BIL_POWER_MAX;
    if (p == g->power) return false;
    g->power = (uint8_t)p;
    g->need_redraw = true;
    return true;
}

void bil_charge_stop(bil_game_t *g)
{
    if (g == NULL || g->state != BIL_CHARGING) return;
    g->state = BIL_READY;
    g->need_redraw = true;
}

/* sin table, x1000, one entry per degree 0..90. */
static const int16_t s_sin90[91] = {
       0,   17,   35,   52,   70,   87,  105,  122,  139,  156,
     174,  191,  208,  225,  242,  259,  276,  292,  309,  326,
     342,  358,  375,  391,  407,  423,  438,  454,  469,  485,
     500,  515,  530,  545,  559,  574,  588,  602,  616,  629,
     643,  656,  669,  682,  695,  707,  719,  731,  743,  755,
     766,  777,  788,  799,  809,  819,  829,  839,  848,  857,
     866,  875,  883,  891,  899,  906,  914,  921,  927,  934,
     940,  946,  951,  956,  961,  966,  970,  974,  978,  982,
     985,  988,  990,  993,  995,  996,  998,  999,  999, 1000,
    1000,
};

int16_t bil_sin1000(uint16_t deg)
{
    uint16_t d = deg % 360U;
    bool neg = false;
    if (d >= 180U) {
        d = (uint16_t)(d - 180U);
        neg = true;
    }
    int16_t v;
    if (d <= 90U) {
        v = s_sin90[d];
    } else {
        v = s_sin90[180U - d];
    }
    return neg ? (int16_t)-v : v;
}

int16_t bil_cos1000(uint16_t deg)
{
    return bil_sin1000((uint16_t)((deg + 90U) % 360U));
}

bool bil_shoot(bil_game_t *g)
{
    if (g == NULL || g->state != BIL_READY) return false;
    bil_ball_t *cue = &g->balls[0];
    if (!cue->active) return false;

    int16_t s = bil_sin1000(g->angle_deg);
    int16_t c = bil_cos1000(g->angle_deg);
    /* Full linear power -> speed: power 0 gives a gentle 3-unit nudge, power
     * 100 gives BIL_SHOT_SPEED.  Keep the direction vector normalised in the
     * 1/16 domain so diagonal shots are not faster than axis-aligned ones. */
    int32_t speed = (int32_t)BIL_SHOT_MIN +
        ((int32_t)(BIL_SHOT_SPEED - BIL_SHOT_MIN) *
         (int32_t)g->power / (int32_t)BIL_POWER_MAX);
    if (speed < 3) speed = 3;
    cue->vx = clamp_v((int32_t)c * speed / 1000);
    cue->vy = clamp_v((int32_t)s * speed / 1000);
    if (cue->vx == 0 && cue->vy == 0) {
        cue->vx = (int16_t)(c >= 0 ? speed : -speed);
    }
    cue->sub_x = 0U;
    cue->sub_y = 0U;
    cue->flash = BIL_FLASH_TICKS;
    g->last_pocket = 0xFFU;
    g->scratch = false;
    /* Reset per-shot rule tracking: first contact, foul flag and the set of
     * balls potted during THIS shot (group assignment / 8-ball legality). */
    g->first_hit = BIL_NO_BALL;
    g->foul = false;
    g->continue_turn = false;
    memset(g->potted, 0, sizeof(g->potted));
    g->state = BIL_ROLLING;
    g->need_redraw = true;
    return true;
}

bool bil_at_rest(const bil_game_t *g)
{
    if (g == NULL) return true;
    for (uint8_t i = 0U; i < BIL_BALL_COUNT; i++) {
        const bil_ball_t *b = &g->balls[i];
        if (!b->active) continue;
        if (b->vx != 0 || b->vy != 0 || b->sub_x != 0U || b->sub_y != 0U) {
            return false;
        }
    }
    return true;
}

static bool in_pocket(int16_t x, int16_t y)
{
    for (uint8_t i = 0U; i < 6U; i++) {
        int32_t dx = x - (int16_t)s_pockets[i].x;
        int32_t dy = y - (int16_t)s_pockets[i].y;
        if (dx * dx + dy * dy <= (int32_t)(BIL_POCKET_R * BIL_POCKET_R)) {
            return true;
        }
    }
    return false;
}

static void step_one(bil_game_t *g)
{
    /* Integrate with sub-pixel remainder and bounce off the cushions. */
    for (uint8_t i = 0U; i < BIL_BALL_COUNT; i++) {
        bil_ball_t *b = &g->balls[i];
        if (!b->active) continue;

        uint16_t ax = (uint16_t)iabs32(b->vx);
        uint16_t ay = (uint16_t)iabs32(b->vy);
        uint16_t sx = (uint16_t)(b->sub_x + ax);
        uint16_t sy = (uint16_t)(b->sub_y + ay);
        int16_t move_x = (int16_t)(sx >> BIL_SUB_BITS);
        int16_t move_y = (int16_t)(sy >> BIL_SUB_BITS);
        b->sub_x = (uint8_t)(sx & BIL_SUB_MASK);
        b->sub_y = (uint8_t)(sy & BIL_SUB_MASK);
        if (b->vx < 0) b->x = (int16_t)(b->x - move_x);
        else           b->x = (int16_t)(b->x + move_x);
        if (b->vy < 0) b->y = (int16_t)(b->y - move_y);
        else           b->y = (int16_t)(b->y + move_y);

        if (b->x < (int16_t)BIL_BALL_R) {
            b->x = (int16_t)BIL_BALL_R;
            b->vx = bounce_inward(b->vx, true);
            b->sub_x = 0U;
            b->flash = BIL_FLASH_TICKS;
        } else if (b->x > (int16_t)(BIL_TABLE_W - BIL_BALL_R)) {
            b->x = (int16_t)(BIL_TABLE_W - BIL_BALL_R);
            b->vx = bounce_inward(b->vx, false);
            b->sub_x = 0U;
            b->flash = BIL_FLASH_TICKS;
        }
        if (b->y < (int16_t)BIL_BALL_R) {
            b->y = (int16_t)BIL_BALL_R;
            b->vy = bounce_inward(b->vy, true);
            b->sub_y = 0U;
            b->flash = BIL_FLASH_TICKS;
        } else if (b->y > (int16_t)(BIL_TABLE_H - BIL_BALL_R)) {
            b->y = (int16_t)(BIL_TABLE_H - BIL_BALL_R);
            b->vy = bounce_inward(b->vy, false);
            b->sub_y = 0U;
            b->flash = BIL_FLASH_TICKS;
        }

        b->vx = clamp_v(apply_friction(b->vx, &b->fric_acc_x));
        b->vy = clamp_v(apply_friction(b->vy, &b->fric_acc_y));
        if (b->vx == 0 && b->vy == 0) {
            b->sub_x = 0U;
            b->sub_y = 0U;
            b->fric_acc_x = 0U;
            b->fric_acc_y = 0U;
        }
        if (b->flash > 0U) b->flash--;
    }

    /* Equal-mass ball-ball collisions; resolve along the contact normal. */
    const int16_t min_d = (int16_t)(BIL_BALL_R * 2);
    for (uint8_t i = 0U; i < BIL_BALL_COUNT; i++) {
        bil_ball_t *a = &g->balls[i];
        if (!a->active) continue;
        for (uint8_t j = (uint8_t)(i + 1U); j < BIL_BALL_COUNT; j++) {
            bil_ball_t *b = &g->balls[j];
            if (!b->active) continue;
            int32_t dx = (int32_t)b->x - a->x;
            int32_t dy = (int32_t)b->y - a->y;
            int32_t d2 = dx * dx + dy * dy;
            if (d2 >= (int32_t)min_d * min_d || d2 == 0) continue;

            int32_t dist = 1;
            while (dist * dist < d2) dist++;
            int32_t nx = dx * 256 / dist;
            int32_t ny = dy * 256 / dist;
            int32_t push = ((int32_t)min_d - dist) / 2 + 1;
            a->x = (int16_t)(a->x - nx * push / 256);
            a->y = (int16_t)(a->y - ny * push / 256);
            b->x = (int16_t)(b->x + nx * push / 256);
            b->y = (int16_t)(b->y + ny * push / 256);

            int32_t dvx = (int32_t)a->vx - b->vx;
            int32_t dvy = (int32_t)a->vy - b->vy;
            int32_t dot = (dvx * nx + dvy * ny) / 256;
            if (dot <= 0) continue;
            /* Remember the FIRST object ball the cue ball strikes this shot.
             * In 8-ball legality is decided by that first contact. */
            if (i == 0U && g->first_hit == BIL_NO_BALL) {
                g->first_hit = j;
            }
            dot = dot * (int32_t)BIL_BALL_REST / 100;
            a->vx = clamp_v(a->vx - dot * nx / 256);
            a->vy = clamp_v(a->vy - dot * ny / 256);
            b->vx = clamp_v(b->vx + dot * nx / 256);
            b->vy = clamp_v(b->vy + dot * ny / 256);
            a->sub_x = a->sub_y = 0U;
            b->sub_x = b->sub_y = 0U;
            a->flash = BIL_FLASH_TICKS;
            b->flash = BIL_FLASH_TICKS;
            g->need_redraw = true;
        }
    }

    /* Pocket detection. */
    for (uint8_t i = 0U; i < BIL_BALL_COUNT; i++) {
        bil_ball_t *b = &g->balls[i];
        if (!b->active || !in_pocket(b->x, b->y)) continue;
        b->active = false;
        b->vx = 0;
        b->vy = 0;
        g->last_pocket = i;
        if (i == 0U) {
            g->scratch = true;
        } else {
            g->potted[i] = true; /* used by the 8-ball rules at rest */
            g->pocketed[g->pocketed_count % BIL_BALL_COUNT] = g->current_player;
            g->pocketed_count++;
        }
        g->need_redraw = true;
    }
}

/* ---- Chinese 8-ball rules -------------------------------------------- */
uint8_t bil_ball_group(uint8_t ball_index)
{
    if (ball_index >= 1U && ball_index <= 7U)  return BIL_GROUP_SOLID;
    if (ball_index >= 9U && ball_index <= 15U) return BIL_GROUP_STRIPE;
    return BIL_GROUP_NONE; /* cue (0) and the 8-ball are in no group */
}

bool bil_group_cleared(const bil_game_t *g, uint8_t grp)
{
    if (g == NULL || grp == BIL_GROUP_NONE) return false;
    for (uint8_t i = 1U; i < BIL_BALL_COUNT; i++) {
        if (bil_ball_group((uint8_t)i) == grp && g->balls[i].active) return false;
    }
    return true;
}

/* Resolve the just-finished shot.  Called once, when every ball has stopped.
 * House rules (simple, unambiguous, 2-player Chinese 8-ball):
 *  - the break is open; the first legally potted ball after the break assigns
 *    groups (solids 1-7 / stripes 9-15) to the shooter, the other seat gets
 *    the opposite group;
 *  - a legal shot must strike your own group first (or the 8 once cleared);
 *  - potting your own group keeps the turn; otherwise the turn passes;
 *  - potting the 8 before your group is cleared, or scratching on the 8,
 *    loses; potting the 8 legally after clearing wins.
 *  Note: for a scratch the cue ball is respotted by the caller. */
static void bil_apply_rules(bil_game_t *g)
{
    uint8_t shooter = g->current_player;
    uint8_t other   = (shooter == 0U) ? 1U : 0U;
    bool    scratch = g->scratch;
    uint8_t fh      = g->first_hit;
    bool    pot8    = g->potted[8U];

    g->foul = false;
    g->continue_turn = false;

    uint8_t first_pot = BIL_NO_BALL;
    for (uint8_t i = 1U; i < BIL_BALL_COUNT; i++) {
        if (g->potted[i]) { first_pot = i; break; }
    }

    /* Opening break. */
    if (!g->broken) {
        g->broken = true;
        if (pot8) {                 /* 8 on the break: house rule loses */
            g->winner = other;
            g->foul = true;
            return;
        }
        if (first_pot != BIL_NO_BALL) {
            uint8_t grp = bil_ball_group(first_pot);
            g->player_group[shooter] = grp;
            g->player_group[other] = (grp == BIL_GROUP_SOLID)
                                         ? BIL_GROUP_STRIPE : BIL_GROUP_SOLID;
            g->continue_turn = !scratch;
            g->foul = scratch;
        } else {
            g->foul = scratch;      /* no ball down: turn passes */
        }
        return;
    }

    uint8_t grp = g->player_group[shooter];

    /* Table still open (break potted nothing): first pot now assigns groups. */
    if (grp == BIL_GROUP_NONE) {
        if (pot8) { g->winner = other; g->foul = true; return; }
        if (first_pot != BIL_NO_BALL) {
            uint8_t newgrp = bil_ball_group(first_pot);
            g->player_group[shooter] = newgrp;
            g->player_group[other] = (newgrp == BIL_GROUP_SOLID)
                                         ? BIL_GROUP_STRIPE : BIL_GROUP_SOLID;
            /* The first contact must belong to the group just claimed. */
            bool fh_ok = (bil_ball_group(fh) == newgrp);
            g->foul = scratch || !fh_ok;
            g->continue_turn = !g->foul;
        } else {
            g->foul = scratch;
        }
        return;
    }

    /* Assigned group. */
    if (bil_group_cleared(g, grp)) {
        /* Only the 8-ball is legal now. */
        if (pot8) {
            g->winner = (fh == 8U && !scratch) ? shooter : other;
        } else {
            g->foul = (fh != 8U) || scratch;
        }
        return;
    }

    /* Before the 8-ball: cue must hit our own group first, and the 8 may not
     * be potted yet. */
    if (pot8) {
        g->winner = other;          /* 8 potted early loses */
        g->foul = true;
        return;
    }
    bool fh_ok = (bil_ball_group(fh) == grp);
    g->foul = scratch || !fh_ok;
    if (!g->foul) {
        for (uint8_t i = 1U; i < BIL_BALL_COUNT; i++) {
            if (g->potted[i] && bil_ball_group((uint8_t)i) == grp) {
                g->continue_turn = true; /* legally potted our own ball */
                break;
            }
        }
    }
}

/* Restore the cue ball to its spot after a scratch, avoiding any ball
 * currently sitting there.  This keeps aiming/shooting usable next turn. */
static void respot_cue(bil_game_t *g)
{
    bil_ball_t *cue = &g->balls[0];
    cue->active = true;
    cue->x = (int16_t)BIL_CUE_X;
    cue->y = (int16_t)BIL_CUE_Y;
    cue->vx = 0;
    cue->vy = 0;
    cue->sub_x = 0U;
    cue->sub_y = 0U;
    for (uint8_t i = 1U; i < BIL_BALL_COUNT; i++) {
        const bil_ball_t *o = &g->balls[i];
        if (!o->active) continue;
        int32_t dx = (int32_t)o->x - cue->x;
        int32_t dy = (int32_t)o->y - cue->y;
        if (dx * dx + dy * dy < (int32_t)((BIL_BALL_R * 2) * (BIL_BALL_R * 2))) {
            cue->x = (int16_t)(cue->x - BIL_BALL_R * 2);
            break;
        }
    }
}

bool bil_tick(bil_game_t *g, uint32_t dt_ms)
{
    if (g == NULL) return false;

    if (g->state == BIL_CHARGING) {
        if (bil_charge_tick(g, dt_ms)) g->need_redraw = true;
    }

    if (g->state != BIL_ROLLING) {
        bool changed = g->need_redraw;
        g->need_redraw = false;
        return changed;
    }

    g->step_accum += dt_ms;
    uint32_t steps = g->step_accum / BIL_STEP_MS;
    g->step_accum -= steps * BIL_STEP_MS;
    if (steps > BIL_MAX_STEPS) steps = BIL_MAX_STEPS;

    for (uint32_t s = 0U; s < steps; s++) {
        step_one(g);
        if (bil_at_rest(g)) {
            if (g->rule == BIL_RULE_CHINESE8) {
                /* 8-ball: resolve legality BEFORE deciding the next turn;
                 * it sets winner / continue_turn / foul for this shot. */
                bil_apply_rules(g);
                if (g->scratch && !g->balls[0].active) respot_cue(g);
                g->state = (g->winner != BIL_NO_PLAYER) ? BIL_OVER : BIL_TURN_END;
            } else {
                /* Snooker: keep the original clear-the-table ending. */
                if (g->scratch && !g->balls[0].active) respot_cue(g);
                uint8_t remaining = 0U;
                for (uint8_t i = 1U; i < BIL_BALL_COUNT; i++) {
                    if (g->balls[i].active) remaining++;
                }
                g->state = (remaining == 0U) ? BIL_OVER : BIL_TURN_END;
            }
            g->turn_end_at = 0U; /* caller sets the timestamp */
            break;
        }
    }

    /* A rolling table must be redrawn on every display frame: the renderer
     * interpolates each ball inside the current physics step using
     * step_accum, so motion stays smooth even between 125Hz steps. */
    g->need_redraw = false;
    return true;
}

/* ---- sync: compact binary, 5 bytes per ball to stay inside the 128-byte
 * KG_MP_MAX_PAYLOAD even with the full 22-ball snooker rack:
 *   header 18 bytes + 22 * 5 = 128 bytes exactly.
 * Header:
 *   0 state, 1..2 angle, 3 power, 4 current_player, 5 player_count,
 *   6 last_pocket, 7 flags(scratch=1, broken=2),
 *   8 rule, 9 winner, 10 first_hit, 11 flags(continue=1, foul=2),
 *   12..16 player_group[0..4], 17 reserved.
 * Ball fields: x(u8) y(u8) vx(i8) vy(i8) flags
 *   flags: bit7=active, bits0..3=colour, bit4=x high bit (x is 0..276 so it
 *   needs 9 bits).  Packing x's 9th bit into the otherwise-free flag bits
 *   keeps EXACT integer coordinates -- an earlier x/2 encoding lost odd
 *   pixels and made the guest balls sit 1px off the host (visible desync).
 *   y is 0..132, speeds are clamped to +-96.  sub-pixel/friction accumulators
 *   are transient and deliberately omitted (the guest is a pure display of
 *   these host snapshots, so its interpolation accumulator is cleared). */
#define BIL_SYNC_HDR 18U
uint16_t bil_serialize(const bil_game_t *g, uint8_t *buf, uint16_t cap)
{
    if (g == NULL || buf == NULL || cap < BIL_SYNC_HDR) return 0U;
    buf[0] = (uint8_t)g->state;
    buf[1] = (uint8_t)(g->angle_deg & 0xFFU);
    buf[2] = (uint8_t)((g->angle_deg >> 8) & 0xFFU);
    buf[3] = g->power;
    buf[4] = g->current_player;
    buf[5] = g->player_count;
    buf[6] = g->last_pocket;
    buf[7] = (uint8_t)((g->scratch ? 1U : 0U) | (g->broken ? 2U : 0U));
    buf[8] = (uint8_t)g->rule;
    buf[9] = g->winner;
    buf[10] = g->first_hit;
    buf[11] = (uint8_t)((g->continue_turn ? 1U : 0U) | (g->foul ? 2U : 0U));
    for (uint8_t i = 0U; i < BIL_MAX_PLAYERS; i++) {
        buf[12U + i] = g->player_group[i];
    }
    buf[17] = 0U;
    uint16_t off = BIL_SYNC_HDR;
    for (uint8_t i = 0U; i < BIL_BALL_COUNT && (uint16_t)(off + 5U) <= cap; i++) {
        const bil_ball_t *b = &g->balls[i];
        buf[off + 0U] = (uint8_t)((uint16_t)b->x & 0xFFU);
        buf[off + 1U] = (uint8_t)b->y;
        buf[off + 2U] = (uint8_t)((uint16_t)b->vx & 0xFFU);
        buf[off + 3U] = (uint8_t)((uint16_t)b->vy & 0xFFU);
        buf[off + 4U] = (uint8_t)((b->active ? 0x80U : 0U) |
                                 (b->color & 0x0FU) |
                                 (((uint16_t)b->x & 0x100U) ? 0x10U : 0U));
        off = (uint16_t)(off + 5U);
    }
    return off;
}

bool bil_deserialize(bil_game_t *g, const uint8_t *buf, uint16_t len)
{
    if (g == NULL || buf == NULL || len < BIL_SYNC_HDR) return false;
    uint16_t need = (uint16_t)(BIL_SYNC_HDR + BIL_BALL_COUNT * 5U);
    if (len < need) return false;
    g->state = (bil_state_t)buf[0];
    g->rule = (bil_rule_t)buf[8];
    if (g->rule != BIL_RULE_CHINESE8) g->rule = BIL_RULE_SNOOKER;
    g->angle_deg = (uint16_t)(buf[1] | ((uint16_t)buf[2] << 8));
    g->power = buf[3];
    g->current_player = buf[4];
    g->player_count = buf[5];
    g->last_pocket = buf[6];
    g->scratch  = ((buf[7] & 1U) != 0U);
    g->broken   = ((buf[7] & 2U) != 0U);
    g->winner   = buf[9];
    g->first_hit = buf[10];
    g->continue_turn = ((buf[11] & 1U) != 0U);
    g->foul     = ((buf[11] & 2U) != 0U);
    for (uint8_t i = 0U; i < BIL_MAX_PLAYERS; i++) {
        g->player_group[i] = buf[12U + i];
    }
    /* A snapshot carries exact integer ball positions.  A guest does not run
     * physics, so its interpolation accumulator must be zero -- otherwise the
     * renderer would add a stale sub-step offset and the guest's balls would
     * sit 1-2px off the host's (visible as the screens not matching). */
    g->step_accum = 0U;
    uint16_t off = BIL_SYNC_HDR;
    for (uint8_t i = 0U; i < BIL_BALL_COUNT; i++) {
        bil_ball_t *b = &g->balls[i];
        b->x  = (int16_t)((uint16_t)buf[off + 0U] |
                          (((buf[off + 4U] & 0x10U) != 0U) ? 0x100U : 0U));
        b->y  = (int16_t)(uint8_t)buf[off + 1U];
        b->vx = (int16_t)(int8_t)buf[off + 2U];
        b->vy = (int16_t)(int8_t)buf[off + 3U];
        b->active = ((buf[off + 4U] & 0x80U) != 0U);
        b->color  = (uint8_t)(buf[off + 4U] & 0x0FU);
        b->sub_x = 0U;
        b->sub_y = 0U;
        b->fric_acc_x = 0U;
        b->fric_acc_y = 0U;
        b->flash = 0U;
        off = (uint16_t)(off + 5U);
    }
    memset(g->potted, 0, sizeof(g->potted));
    g->need_redraw = true;
    return true;
}
