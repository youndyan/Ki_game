/**
 * @file xiangqi.h
 * @brief Chinese chess (Xiangqi) game logic + lightweight AI.
 *        Pure logic, no display / input / network dependencies.
 *
 * Board is 9 columns x 10 rows.  Red sits at the bottom (rows 7..9), black
 * at the top (rows 0..2).  A cell packs the piece as (color<<4)|type:
 *   color: XQ_RED=1, XQ_BLACK=2
 *   type : KING=1 ADVISOR=2 ELEPHANT=3 HORSE=4 ROOK=5 CANNON=6 PAWN=7
 */
#ifndef KI_GAME_XIANGQI_H
#define KI_GAME_XIANGQI_H

#include <stdbool.h>
#include <stdint.h>

#define XQ_COLS      9U
#define XQ_ROWS      10U
#define XQ_EMPTY     0U
#define XQ_NONE      0xFFU   /* "no cell" sentinel for selection / last move */
#define XQ_RED       1U
#define XQ_BLACK     2U

#define XQ_KING      1U
#define XQ_ADVISOR   2U
#define XQ_ELEPHANT  3U
#define XQ_HORSE     4U
#define XQ_ROOK      5U
#define XQ_CANNON    6U
#define XQ_PAWN      7U

#define XQ_PIECE(c, t)   (uint8_t)(((uint8_t)(c) << 4) | (uint8_t)(t))
#define XQ_COLOR(p)      (uint8_t)((p) >> 4)
#define XQ_TYPE(p)       (uint8_t)((p) & 0x0FU)

typedef enum {
    XQ_PLAYING = 0,
    XQ_CHECKMATE,   /* winner is the side that delivered mate */
    XQ_DRAW_END,
} xq_state_t;

typedef struct {
    uint8_t  board[XQ_ROWS][XQ_COLS];
    uint8_t  turn;          /* XQ_RED or XQ_BLACK */
    uint8_t  winner;        /* XQ_RED/BLACK on mate, XQ_EMPTY while playing */
    uint8_t  cursor_x, cursor_y;
    uint8_t  sel_x, sel_y;  /* selected piece cell; 0xFF when none */
    uint8_t  last_fx, last_fy, last_tx, last_ty; /* last move highlight */
    uint16_t move_no;
    xq_state_t state;
    bool     need_redraw;
} xq_game_t;

void xq_init(xq_game_t *g);
void xq_reset(xq_game_t *g);

/** Clamp the board cursor.  Returns true if it moved. */
bool xq_cursor(xq_game_t *g, int dx, int dy);
/** Toggle selection / attempt a move from the selected cell to the cursor.
 *  Returns true if the board changed (selection or a legal move). */
bool xq_activate(xq_game_t *g);
/** Try to move a piece of `color` from (fx,fy) to (tx,ty).  Validates all
 *  Xiangqi movement rules and rejects moves that leave one's own king in
 *  check.  On success it updates turn, last move and mate/draw state. */
bool xq_move(xq_game_t *g, uint8_t fx, uint8_t fy,
             uint8_t tx, uint8_t ty, uint8_t color);
/** True when `color`'s king is under attack. */
bool xq_in_check(const xq_game_t *g, uint8_t color);
/** Check a move's legality WITHOUT changing the board (used by the network
 * guest which sends the move to the host and waits for the authoritative
 * STATE before applying it locally). */
bool xq_move_legal(const xq_game_t *g, uint8_t fx, uint8_t fy,
                   uint8_t tx, uint8_t ty, uint8_t color);

/** Lightweight AI: pick a legal move for `color` (1-ply capture + piece
 *  value + centre bias).  Runs in well under 50ms. */
bool xq_ai_pick(const xq_game_t *g, uint8_t color,
                uint8_t *fx, uint8_t *fy, uint8_t *tx, uint8_t *ty);

/** The Chinese glyph for a packed piece (simplified forms), e.g. "帅"/"将". */
const char *xq_piece_glyph(uint8_t piece);

/** Serialize a move as [fx, fy, tx, ty, color, move_no_lo, move_no_hi]. */
uint16_t xq_serialize_move(const xq_game_t *g,
                           uint8_t fx, uint8_t fy, uint8_t tx, uint8_t ty,
                           uint8_t color, uint8_t *buf, uint16_t cap);
/** Apply a move received from the peer. */
bool xq_deserialize_move(xq_game_t *g, const uint8_t *buf, uint16_t len);

#endif /* KI_GAME_XIANGQI_H */
