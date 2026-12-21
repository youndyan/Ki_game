/**
 * @file breakout.c
 * @brief Brick breaker: paddle at the bottom, ball clears the brick wall.
 */
#include "breakout.h"

#include <string.h>

#include "gfx.h"

static const uint16_t s_row_colors[BRK_BRICK_ROWS] = {
    KG_RED, KG_ORANGE, KG_YELLOW, KG_GREEN, KG_CYAN,
};

uint16_t brk_brick_color(uint8_t row)
{
    if (row >= BRK_BRICK_ROWS) {
        return KG_WHITE;
    }
    return s_row_colors[row];
}

static int brk_iabs(int v)
{
    return (v < 0) ? -v : v;
}

static void brk_clear_wall(brk_game_t *g)
{
    for (uint8_t r = 0; r < BRK_BRICK_ROWS; r++) {
        for (uint8_t c = 0; c < BRK_BRICK_COLS; c++) {
            g->bricks[r][c] = true;
        }
    }
}

static void brk_reset_ball(brk_game_t *g)
{
    /* Constant, bounded speed: the old code accelerated with the level
     * (1 + (level-1)/2) and paddle bounces pushed vx up to +/-4, so the ball
     * crept faster and faster. Keep one px per axis per physics step. */
    int speed = (int)BRK_BALL_SPEED;
    g->vx = (g->level & 1U) ? speed : -speed;
    g->vy = -speed;
    g->ball_x = (int)(BRK_FIELD_W / 2U);
    g->ball_y = (int)BRK_PADDLE_Y - (int)BRK_BALL_R - 2;
    g->step_accum = 0U;
}

void brk_init(brk_game_t *g)
{
    memset(g, 0, sizeof(*g));
    g->lives = 3U;
    g->level = 1U;
    brk_clear_wall(g);
    g->paddle_x = (int)((BRK_FIELD_W - BRK_PADDLE_W) / 2U);
    g->paddle_target = g->paddle_x;
    g->cleared_count = 0U;
    g->bricks_overflow = false;
    brk_reset_ball(g);
    g->state = BRK_READY;
    g->need_redraw = true;
}

void brk_reset(brk_game_t *g)
{
    brk_init(g);
}

bool brk_move_paddle(brk_game_t *g, int dir)
{
    if (g->state == BRK_OVER) {
        return false;
    }

    int max_x = (int)(BRK_FIELD_W - BRK_PADDLE_W);
    int target = g->paddle_target + dir * (int)BRK_PADDLE_STEP;
    if (target < 0) {
        target = 0;
    } else if (target > max_x) {
        target = max_x;
    }
    g->paddle_target = target;

    /* Paused frames go through the full redraw path, so apply the request
     * immediately instead of animating (which would full-flush repeatedly). */
    if (g->state == BRK_PAUSED) {
        g->paddle_x = target;
    }
    g->need_redraw = true;
    return true;
}

void brk_action(brk_game_t *g)
{
    if (g->state == BRK_OVER) {
        brk_init(g);
        return;
    }
    if (g->state == BRK_READY) {
        g->state = BRK_RUNNING;
        g->step_accum = 0U;
    } else if (g->state == BRK_RUNNING) {
        g->state = BRK_PAUSED;
    } else {
        g->state = BRK_RUNNING;
    }
    g->need_redraw = true;
}

static bool brk_hit_brick(brk_game_t *g)
{
    for (uint8_t r = 0; r < BRK_BRICK_ROWS; r++) {
        int by = (int)(BRK_BRICK_TOP + r * (BRK_BRICK_H + BRK_BRICK_VGAP));
        for (uint8_t c = 0; c < BRK_BRICK_COLS; c++) {
            if (!g->bricks[r][c]) {
                continue;
            }
            int bx = (int)(c * (BRK_BRICK_W + BRK_BRICK_GAP));
            if (g->ball_x + (int)BRK_BALL_R <= bx ||
                g->ball_x - (int)BRK_BALL_R >= (int)(bx + BRK_BRICK_W) ||
                g->ball_y + (int)BRK_BALL_R <= by ||
                g->ball_y - (int)BRK_BALL_R >= (int)(by + BRK_BRICK_H)) {
                continue;
            }

            g->bricks[r][c] = false;
            if (g->cleared_count < BRK_MAX_BRICK_CLEAR) {
                g->bricks_cleared[g->cleared_count++] =
                    (uint8_t)(r * BRK_BRICK_COLS + c);
            } else {
                g->bricks_overflow = true;
            }
            int overlap_l = g->ball_x + (int)BRK_BALL_R - bx;
            int overlap_r = (int)(bx + BRK_BRICK_W) - (g->ball_x - (int)BRK_BALL_R);
            int overlap_t = g->ball_y + (int)BRK_BALL_R - by;
            int overlap_b = (int)(by + BRK_BRICK_H) - (g->ball_y - (int)BRK_BALL_R);
            int overlap_x = (overlap_l < overlap_r) ? overlap_l : overlap_r;
            int overlap_y = (overlap_t < overlap_b) ? overlap_t : overlap_b;
            if (overlap_x < overlap_y) {
                g->vx = -g->vx;
            } else {
                g->vy = -g->vy;
            }
            g->event_seq++;
            g->score += 10U + (uint32_t)r * 2U;
            return true;
        }
    }
    return false;
}

static bool brk_wall_cleared(const brk_game_t *g)
{
    for (uint8_t r = 0; r < BRK_BRICK_ROWS; r++) {
        for (uint8_t c = 0; c < BRK_BRICK_COLS; c++) {
            if (g->bricks[r][c]) {
                return false;
            }
        }
    }
    return true;
}

static void brk_next_level(brk_game_t *g)
{
    g->score += 100U;
    g->level++;
    if (g->level > 99U) {
        g->level = 99U;
    }
    brk_clear_wall(g);
    brk_reset_ball(g);
    g->state = BRK_READY;
}

bool brk_tick(brk_game_t *g, uint32_t dt_ms)
{
    bool changed = false;

    /* Ease the paddle toward the encoder/key target instead of snapping 10px
     * on every detent. At 900px/s a 10px request is caught in ~11ms, which
     * looks continuous without feeling laggy. */
    if (g->state != BRK_OVER && g->paddle_x != g->paddle_target) {
        int diff = g->paddle_target - g->paddle_x;
        int max_step = (int)((dt_ms * BRK_PADDLE_SPEED) / 1000U);
        if (max_step < 1) {
            max_step = 1;
        }
        int step;
        if (diff > 0) {
            step = (diff < max_step) ? diff : max_step;
        } else {
            step = (-diff < max_step) ? diff : -max_step;
        }
        g->paddle_x += step;
        changed = true;
    }
    if (g->state == BRK_READY) {
        int bx = g->paddle_x + (int)(BRK_PADDLE_W / 2U);
        if (g->ball_x != bx) {
            g->ball_x = bx;
            changed = true;
        }
    }

    if (g->state != BRK_RUNNING) {
        if (changed) {
            g->need_redraw = true;
        }
        return changed;
    }

    g->step_accum += dt_ms;
    uint32_t steps = g->step_accum / BRK_STEP_MS;
    if (steps == 0U) {
        if (changed) {
            g->need_redraw = true;
        }
        return changed;
    }
    g->step_accum -= steps * BRK_STEP_MS;
    if (steps > 16U) {
        steps = 16U; /* avoid a burst after a long blocked loop */
    }

    /* Any physics step moves the ball, so the caller must redraw. */
    changed = true;
    for (uint32_t s = 0; s < steps; s++) {
        g->ball_x += g->vx;
        g->ball_y += g->vy;

        if (g->ball_x - (int)BRK_BALL_R < 0) {
            g->ball_x = (int)BRK_BALL_R;
            g->vx = brk_iabs(g->vx);
            g->event_seq++;
        } else if (g->ball_x + (int)BRK_BALL_R >= (int)BRK_FIELD_W) {
            g->ball_x = (int)BRK_FIELD_W - (int)BRK_BALL_R - 1;
            g->vx = -brk_iabs(g->vx);
            g->event_seq++;
        }
        if (g->ball_y - (int)BRK_BALL_R < 0) {
            g->ball_y = (int)BRK_BALL_R;
            g->vy = brk_iabs(g->vy);
            g->event_seq++;
        }

        if (brk_hit_brick(g)) {
            changed = true;
            if (brk_wall_cleared(g)) {
                brk_next_level(g);
                return true;
            }
        }

        /* Paddle bounce: hit position changes the outgoing angle. */
        if (g->vy > 0 &&
            g->ball_y + (int)BRK_BALL_R >= (int)BRK_PADDLE_Y &&
            g->ball_y - (int)BRK_BALL_R <= (int)(BRK_PADDLE_Y + BRK_PADDLE_H) &&
            g->ball_x + (int)BRK_BALL_R >= g->paddle_x &&
            g->ball_x - (int)BRK_BALL_R <= g->paddle_x + (int)BRK_PADDLE_W) {
            g->ball_y = (int)BRK_PADDLE_Y - (int)BRK_BALL_R - 1;
            int centre = g->paddle_x + (int)(BRK_PADDLE_W / 2U);
            /* Steer with a bounded angle, then renormalise so the total
             * speed never grows: |vx| + |vy| stays 2*BRK_BALL_SPEED. */
            int angle = (g->ball_x - centre) / 12;
            if (angle > (int)BRK_BALL_SPEED) {
                angle = (int)BRK_BALL_SPEED;
            } else if (angle < -(int)BRK_BALL_SPEED) {
                angle = -(int)BRK_BALL_SPEED;
            } else if (angle == 0) {
                angle = 1;
            }
            g->vx = angle;
            g->vy = -(int)BRK_BALL_SPEED;
            g->event_seq++;
            changed = true;
        }

        if (g->ball_y - (int)BRK_BALL_R > (int)BRK_FIELD_H) {
            if (g->lives > 0U) {
                g->lives--;
            }
            if (g->lives == 0U) {
                g->state = BRK_OVER;
            } else {
                brk_reset_ball(g);
                g->state = BRK_READY;
            }
            changed = true;
            break;
        }
    }

    if (changed) {
        g->need_redraw = true;
    }
    return changed;
}
