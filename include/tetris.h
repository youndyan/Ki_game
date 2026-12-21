/**
 * @file tetris.h
 * @brief Pure Tetris game state machine. Rendering is done by the caller.
 */
#ifndef KI_GAME_TETRIS_H
#define KI_GAME_TETRIS_H

#include <stdbool.h>
#include <stdint.h>

#define TRS_COLS 10U
#define TRS_ROWS 20U

typedef enum {
    TRS_RUNNING = 0,
    TRS_PAUSED,
    TRS_OVER,
} trs_state_t;

typedef struct {
    uint8_t  board[TRS_ROWS][TRS_COLS]; /* 0 = empty, else colour id 1..7 */
    trs_state_t state;
    int      piece;      /* current piece index 0..6 */
    int      rotation;   /* 0..3 */
    int      x, y;       /* current piece top-left in board cells */
    uint32_t score;
    uint32_t lines;
    uint32_t level;
    bool     need_redraw;
    bool     spawned;
} trs_game_t;

void trs_init(trs_game_t *g);
void trs_reset(trs_game_t *g);

/** Advance gravity by `dt_ms`; returns true if the board changed. */
bool trs_tick(trs_game_t *g, uint32_t dt_ms);

bool trs_move(trs_game_t *g, int dx);
bool trs_soft_drop(trs_game_t *g);
bool trs_hard_drop(trs_game_t *g);
bool trs_rotate(trs_game_t *g);
void trs_toggle_pause(trs_game_t *g);

/** Random helper from the game loop seed. */
void trs_set_seed(uint32_t seed);

/** Colour lookup for board cells (0 = empty) and active pieces. */
uint16_t trs_cell_color(uint8_t id);
const uint16_t *trs_piece_colors(void);

#endif /* KI_GAME_TETRIS_H */
