/**
 * @file breakout.h
 * @brief Classic brick-breaker logic, independent of display/input.
 */
#ifndef KI_GAME_BREAKOUT_H
#define KI_GAME_BREAKOUT_H

#include <stdbool.h>
#include <stdint.h>

#define BRK_FIELD_W       288U
#define BRK_FIELD_H       180U
#define BRK_BRICK_COLS    12U
#define BRK_BRICK_ROWS    5U
#define BRK_BRICK_W       22U
#define BRK_BRICK_H       10U
#define BRK_BRICK_GAP     2U
#define BRK_BRICK_VGAP    3U
#define BRK_BRICK_TOP     20U  /* leaves room for the score line */
#define BRK_PADDLE_W      48U
#define BRK_PADDLE_STEP   10U  /* px per encoder detent / key press */
#define BRK_PADDLE_SPEED  900U /* px/s easing toward the requested position */
#define BRK_PADDLE_H      6U
#define BRK_PADDLE_Y      (BRK_FIELD_H - 14U)
#define BRK_BALL_R        4U
#define BRK_STEP_MS       8U  /* physics step; render interpolates within it */
#define BRK_BALL_SPEED    1U  /* px per physics step, constant (no accel) */
#define BRK_MAX_BRICK_CLEAR 4U /* destroyed bricks pending local erase */

typedef enum {
    BRK_READY = 0,
    BRK_RUNNING,
    BRK_PAUSED,
    BRK_OVER,
} brk_state_t;

typedef struct {
    bool     bricks[BRK_BRICK_ROWS][BRK_BRICK_COLS];
    int      ball_x, ball_y;   /* centre, in field coordinates */
    int      vx, vy;
    int      paddle_x;         /* left edge, in field coordinates */
    int      paddle_target;    /* requested left edge, eased by brk_tick */
    uint8_t  bricks_cleared[BRK_MAX_BRICK_CLEAR]; /* flat idx r*COLS+c */
    uint8_t  cleared_count;
    bool     bricks_overflow; /* queue full -> caller must full-redraw */
    uint32_t score;
    uint16_t lives;
    uint16_t level;
    uint32_t step_accum;
    uint32_t event_seq;       /* bumped on every bounce; renderer clears trail */
    brk_state_t state;
    bool     need_redraw;
} brk_game_t;

void brk_init(brk_game_t *g);
void brk_reset(brk_game_t *g);
/** Advance the ball; returns true when the field changed. */
bool brk_tick(brk_game_t *g, uint32_t dt_ms);
/** Move the bottom paddle by dir*BRK_PADDLE_STEP px; also steers the ball while READY. */
bool brk_move_paddle(brk_game_t *g, int dir);
/** K1: launch / pause-resume / restart when game over. */
void brk_action(brk_game_t *g);
uint16_t brk_brick_color(uint8_t row);

#endif /* KI_GAME_BREAKOUT_H */
