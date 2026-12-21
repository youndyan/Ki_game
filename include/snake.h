/**
 * @file snake.h
 * @brief Snake game logic, independent of display/input.
 */
#ifndef KI_GAME_SNAKE_H
#define KI_GAME_SNAKE_H

#include <stdbool.h>
#include <stdint.h>

#define SNAKE_COLS 20U
#define SNAKE_ROWS 16U
#define SNAKE_MAX_LEN (SNAKE_COLS * SNAKE_ROWS)

typedef enum {
    SNK_DIR_UP = 0,
    SNK_DIR_DOWN,
    SNK_DIR_LEFT,
    SNK_DIR_RIGHT,
} snk_dir_t;

typedef enum {
    SNK_READY = 0,
    SNK_RUNNING,
    SNK_PAUSED,
    SNK_OVER,
} snk_state_t;

typedef struct {
    uint8_t  cells[SNAKE_MAX_LEN][2]; /* body: x,y; index 0 = head */
    uint16_t len;
    snk_dir_t dir;
    snk_dir_t pending_dir;
    uint8_t  food_x, food_y;
    bool     food_valid;
    snk_state_t state;
    uint32_t score;
    uint32_t level;
    bool     need_redraw;
} snk_game_t;

void snk_init(snk_game_t *g);
void snk_reset(snk_game_t *g);
bool snk_tick(snk_game_t *g, uint32_t dt_ms);
void snk_set_dir(snk_game_t *g, snk_dir_t dir); /* ignores 180-degree reversals */
void snk_toggle_pause(snk_game_t *g);

#endif /* KI_GAME_SNAKE_H */
