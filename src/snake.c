/**
 * @file snake.c
 * @brief Snake logic: grid movement, food, growth, collision, level speed.
 */
#include "snake.h"

#include "tal_api.h"

static uint32_t s_rng = 98765U;
static uint32_t rnd(void)
{
    s_rng = s_rng * 1664525U + 1013904223U;
    return s_rng;
}

static void place_food(snk_game_t *g)
{
    if (g->len >= SNAKE_MAX_LEN) {
        g->food_valid = false;
        return;
    }
    for (int tries = 0; tries < 64; tries++) {
        uint8_t x = (uint8_t)(rnd() % SNAKE_COLS);
        uint8_t y = (uint8_t)(rnd() % SNAKE_ROWS);
        bool occupied = false;
        for (uint16_t i = 0; i < g->len; i++) {
            if (g->cells[i][0] == x && g->cells[i][1] == y) {
                occupied = true;
                break;
            }
        }
        if (!occupied) {
            g->food_x    = x;
            g->food_y    = y;
            g->food_valid = true;
            return;
        }
    }
    /* fallback: scan */
    for (uint16_t y = 0; y < SNAKE_ROWS; y++) {
        for (uint16_t x = 0; x < SNAKE_COLS; x++) {
            bool occupied = false;
            for (uint16_t i = 0; i < g->len; i++) {
                if (g->cells[i][0] == x && g->cells[i][1] == y) {
                    occupied = true;
                    break;
                }
            }
            if (!occupied) {
                g->food_x = (uint8_t)x;
                g->food_y = (uint8_t)y;
                g->food_valid = true;
                return;
            }
        }
    }
    g->food_valid = false;
}

void snk_init(snk_game_t *g)
{
    s_rng = (uint32_t)tal_system_get_millisecond() | 1U;
    snk_reset(g);
}

void snk_reset(snk_game_t *g)
{
    g->len = 3;
    uint16_t cx = SNAKE_COLS / 2;
    uint16_t cy = SNAKE_ROWS / 2;
    g->cells[0][0] = (uint8_t)cx;       g->cells[0][1] = (uint8_t)cy;
    g->cells[1][0] = (uint8_t)(cx - 1); g->cells[1][1] = (uint8_t)cy;
    g->cells[2][0] = (uint8_t)(cx - 2); g->cells[2][1] = (uint8_t)cy;
    g->dir = SNK_DIR_RIGHT;
    g->pending_dir = SNK_DIR_RIGHT;
    g->score = 0;
    g->level = 0;
    g->state = SNK_RUNNING;
    g->need_redraw = true;
    place_food(g);
}

static bool opposite(snk_dir_t a, snk_dir_t b)
{
    return (a == SNK_DIR_UP && b == SNK_DIR_DOWN) ||
           (a == SNK_DIR_DOWN && b == SNK_DIR_UP) ||
           (a == SNK_DIR_LEFT && b == SNK_DIR_RIGHT) ||
           (a == SNK_DIR_RIGHT && b == SNK_DIR_LEFT);
}

void snk_set_dir(snk_game_t *g, snk_dir_t dir)
{
    if (g->state != SNK_RUNNING) {
        return;
    }
    if (!opposite(dir, g->dir)) {
        g->pending_dir = dir;
    }
}

void snk_toggle_pause(snk_game_t *g)
{
    if (g->state == SNK_RUNNING) {
        g->state = SNK_PAUSED;
    } else if (g->state == SNK_PAUSED) {
        g->state = SNK_RUNNING;
    }
    g->need_redraw = true;
}

static uint32_t step_interval(const snk_game_t *g)
{
    uint32_t ms = 220U;
    for (uint32_t i = 0; i < g->level && i < 8U; i++) {
        ms = ms * 8U / 10U;
    }
    return ms < 60U ? 60U : ms;
}

bool snk_tick(snk_game_t *g, uint32_t dt_ms)
{
    static uint32_t accum = 0;
    if (g->state != SNK_RUNNING) {
        return false;
    }
    accum += dt_ms;
    if (accum < step_interval(g)) {
        return false;
    }
    accum = 0;
    g->dir = g->pending_dir;

    uint8_t nx = g->cells[0][0];
    uint8_t ny = g->cells[0][1];
    switch (g->dir) {
    case SNK_DIR_UP:    ny = (uint8_t)((ny + SNAKE_ROWS - 1) % SNAKE_ROWS); break;
    case SNK_DIR_DOWN:  ny = (uint8_t)((ny + 1) % SNAKE_ROWS); break;
    case SNK_DIR_LEFT:  nx = (uint8_t)((nx + SNAKE_COLS - 1) % SNAKE_COLS); break;
    case SNK_DIR_RIGHT: nx = (uint8_t)((nx + 1) % SNAKE_COLS); break;
    }

    /* self collision (tail cell will move away unless we eat) */
    bool eating = g->food_valid && nx == g->food_x && ny == g->food_y;
    uint16_t check_len = eating ? g->len : (uint16_t)(g->len - 1);
    for (uint16_t i = 0; i < check_len; i++) {
        if (g->cells[i][0] == nx && g->cells[i][1] == ny) {
            g->state = SNK_OVER;
            g->need_redraw = true;
            return true;
        }
    }

    /* shift body */
    for (uint16_t i = g->len; i > 0; i--) {
        g->cells[i][0] = g->cells[i - 1][0];
        g->cells[i][1] = g->cells[i - 1][1];
    }
    g->cells[0][0] = nx;
    g->cells[0][1] = ny;

    if (eating) {
        g->len++;
        g->score += 10;
        g->level = g->score / 100;
        place_food(g);
    }
    g->need_redraw = true;
    return true;
}
