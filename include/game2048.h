/**
 * @file game2048.h
 * @brief 2048 logic on a 4x4 grid, independent of display/input.
 */
#ifndef KI_GAME_2048_H
#define KI_GAME_2048_H

#include <stdbool.h>
#include <stdint.h>

#define G2048_SIZE 4U

typedef enum {
    G2048_UP = 0,
    G2048_DOWN,
    G2048_LEFT,
    G2048_RIGHT,
} g2048_dir_t;

typedef struct {
    uint32_t cells[G2048_SIZE][G2048_SIZE]; /* powers of two, 0 = empty */
    uint32_t score;
    uint32_t best;
    bool     moved;
    bool     over;
    bool     won;
    bool     need_redraw;
} g2048_game_t;

void g2048_init(g2048_game_t *g);
void g2048_reset(g2048_game_t *g);
bool g2048_move(g2048_game_t *g, g2048_dir_t dir);
void g2048_set_seed(uint32_t seed);

#endif /* KI_GAME_2048_H */
