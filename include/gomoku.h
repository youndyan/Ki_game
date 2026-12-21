/**
 * @file gomoku.h
 * @brief 15x15 Gomoku (five-in-a-row) game logic + lightweight AI.
 *        Pure logic, no display / input / network dependencies.
 */
#ifndef KI_GAME_GOMOKU_H
#define KI_GAME_GOMOKU_H

#include <stdbool.h>
#include <stdint.h>

#define GMO_SIZE      15U
#define GMO_EMPTY     0U
#define GMO_BLACK     1U   /* player 0 / host moves first */
#define GMO_WHITE     2U   /* player 1 / guest */
#define GMO_DRAW      3U

typedef enum {
    GMO_PLAYING = 0,
    GMO_WIN,
    GMO_DRAW_END,
} gmo_state_t;

typedef struct {
    uint8_t  board[GMO_SIZE][GMO_SIZE]; /* GMO_EMPTY / GMO_BLACK / GMO_WHITE */
    uint8_t  turn;          /* whose move: GMO_BLACK or GMO_WHITE */
    uint8_t  winner;        /* GMO_BLACK/WHITE/DRAW or GMO_EMPTY while playing */
    uint8_t  cursor_x, cursor_y;
    uint8_t  last_x, last_y; /* last move, for highlighting; 0xFF when none */
    uint16_t move_no;
    gmo_state_t state;
    bool     need_redraw;
} gmo_game_t;

void gmo_init(gmo_game_t *g);
void gmo_reset(gmo_game_t *g);

/** Move cursor with clamping.  Returns true if it changed. */
bool gmo_cursor(gmo_game_t *g, int dx, int dy);
/** Try to place `color` at (x,y).  On success it switches turn, checks the
 *  win condition and updates state.  Returns false for an illegal move. */
bool gmo_place(gmo_game_t *g, uint8_t x, uint8_t y, uint8_t color);
/** True when (x,y) is empty and inside the board. */
bool gmo_can_place(const gmo_game_t *g, uint8_t x, uint8_t y);
/** Lightweight AI: pick a move for `color` by scoring candidate points
 *  (own attack + opponent block).  Returns true if a move was found. */
bool gmo_ai_pick(const gmo_game_t *g, uint8_t color,
                 uint8_t *out_x, uint8_t *out_y);

/** Serialize a single move as [x, y, color, move_no_lo, move_no_hi]. */
uint16_t gmo_serialize_move(const gmo_game_t *g, uint8_t x, uint8_t y,
                            uint8_t color, uint8_t *buf, uint16_t cap);
/** Apply a move received from the peer.  Returns false on a bad/truncated
 *  payload or an illegal move. */
bool gmo_deserialize_move(gmo_game_t *g, const uint8_t *buf, uint16_t len);

#endif /* KI_GAME_GOMOKU_H */
