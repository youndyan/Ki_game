/**
 * @file tetris.c
 * @brief Classic 7-bag Tetris logic, independent of display/input.
 */
#include "tetris.h"

#include <stdlib.h>

#include "gfx.h"

/* Each piece is 4x4, four rotations, bit = 1 means filled. */
static const uint16_t s_shapes[7][4] = {
    /* I */ {0x0F00, 0x2222, 0x00F0, 0x4444},
    /* O */ {0x06C0, 0x06C0, 0x06C0, 0x06C0},
    /* T */ {0x0E40, 0x04C0, 0x0380, 0x4640},
    /* S */ {0x06C0, 0x2640, 0x06C0, 0x2640},
    /* Z */ {0x0C60, 0x4620, 0x0C60, 0x4620},
    /* J */ {0x0E80, 0x4460, 0x02E0, 0x0622},
    /* L */ {0x0E20, 0x6440, 0x0740, 0x2260},
};

static const uint16_t s_colors[7] = {
    KG_CYAN, KG_YELLOW, KG_MAGENTA, KG_GREEN, KG_RED, KG_BLUE, KG_ORANGE,
};

static uint32_t s_rng = 12345U;

void trs_set_seed(uint32_t seed)
{
    s_rng = seed ? seed : 1U;
}

static uint32_t rnd_next(void)
{
    s_rng = s_rng * 1664525U + 1013904223U;
    return s_rng;
}

/* ---- 7-bag randomiser ---------------------------------------------------- */
static uint8_t s_bag[7];
static int     s_bag_pos = 7;

static int next_piece(void)
{
    if (s_bag_pos >= 7) {
        for (int i = 0; i < 7; i++) {
            s_bag[i] = (uint8_t)i;
        }
        for (int i = 6; i > 0; i--) {
            int     j   = (int)(rnd_next() % (uint32_t)(i + 1));
            uint8_t tmp = s_bag[i];
            s_bag[i]    = s_bag[j];
            s_bag[j]    = tmp;
        }
        s_bag_pos = 0;
    }
    return s_bag[s_bag_pos++];
}

/* Collision test: shape cells mapped row-major from a 4x4 grid.
 * bit index = row*4 + col (bit 15 = row0 col3, as in the constants above). */
static bool collides(const trs_game_t *g, int piece, int rot, int px, int py)
{
    uint16_t mask = s_shapes[piece][rot & 3];
    for (int row = 0; row < 4; row++) {
        for (int col = 0; col < 4; col++) {
            uint16_t bit = (uint16_t)(1U << (15U - (uint32_t)(row * 4 + col)));
            if ((mask & bit) == 0) {
                continue;
            }
            int bx = px + col;
            int by = py + row;
            if (bx < 0 || bx >= TRS_COLS || by >= TRS_ROWS) {
                return true;
            }
            if (by >= 0 && g->board[by][bx] != 0) {
                return true;
            }
        }
    }
    return false;
}

static void merge_piece(trs_game_t *g)
{
    uint16_t mask = s_shapes[g->piece][g->rotation & 3];
    for (int row = 0; row < 4; row++) {
        for (int col = 0; col < 4; col++) {
            uint16_t bit = (uint16_t)(1U << (15U - (uint32_t)(row * 4 + col)));
            if ((mask & bit) == 0) {
                continue;
            }
            int bx = g->x + col;
            int by = g->y + row;
            if (by >= 0 && by < TRS_ROWS && bx >= 0 && bx < TRS_COLS) {
                g->board[by][bx] = (uint8_t)(g->piece + 1);
            }
        }
    }
}

static uint32_t clear_lines(trs_game_t *g)
{
    uint32_t cleared = 0;
    for (int row = (int)TRS_ROWS - 1; row >= 0; row--) {
        bool full = true;
        for (int col = 0; col < TRS_COLS; col++) {
            if (g->board[row][col] == 0) {
                full = false;
                break;
            }
        }
        if (full) {
            cleared++;
            for (int r = row; r > 0; r--) {
                for (int c = 0; c < TRS_COLS; c++) {
                    g->board[r][c] = g->board[r - 1][c];
                }
            }
            for (int c = 0; c < TRS_COLS; c++) {
                g->board[0][c] = 0;
            }
            row++; /* check the shifted-down row again */
        }
    }
    if (cleared > 0) {
        static const uint32_t pts[5] = {0, 100, 300, 500, 800};
        g->score += pts[cleared < 5 ? cleared : 4] * (g->level + 1);
        g->lines += cleared;
        g->level = g->lines / 10;
    }
    return cleared;
}

static void spawn_piece(trs_game_t *g)
{
    g->piece    = next_piece();
    g->rotation = 0;
    g->x        = (TRS_COLS / 2) - 2;
    g->y        = -1;
    g->spawned  = true;
    if (collides(g, g->piece, g->rotation, g->x, g->y)) {
        g->state = TRS_OVER;
    }
    g->need_redraw = true;
}

void trs_init(trs_game_t *g)
{
    trs_set_seed((uint32_t)rand());
    trs_reset(g);
}

void trs_reset(trs_game_t *g)
{
    for (int r = 0; r < TRS_ROWS; r++) {
        for (int c = 0; c < TRS_COLS; c++) {
            g->board[r][c] = 0;
        }
    }
    g->score       = 0;
    g->lines       = 0;
    g->level       = 0;
    g->state       = TRS_RUNNING;
    g->need_redraw = true;
    g->spawned     = false;
    s_bag_pos      = 7;
    spawn_piece(g);
}

static uint32_t gravity_interval(const trs_game_t *g)
{
    uint32_t ms = 700U;
    if (g->level >= 9) {
        return 60U;
    }
    for (uint32_t i = 0; i < g->level; i++) {
        ms = ms * 7U / 10U;
    }
    return ms < 60U ? 60U : ms;
}

bool trs_tick(trs_game_t *g, uint32_t dt_ms)
{
    static uint32_t s_accum = 0;
    if (g->state != TRS_RUNNING) {
        return false;
    }
    s_accum += dt_ms;
    uint32_t interval = gravity_interval(g);
    if (s_accum < interval) {
        return false;
    }
    s_accum = 0;
    if (!collides(g, g->piece, g->rotation, g->x, g->y + 1)) {
        g->y++;
        g->need_redraw = true;
        return true;
    }
    merge_piece(g);
    clear_lines(g);
    spawn_piece(g);
    g->need_redraw = true;
    return true;
}

bool trs_move(trs_game_t *g, int dx)
{
    if (g->state != TRS_RUNNING) {
        return false;
    }
    if (collides(g, g->piece, g->rotation, g->x + dx, g->y)) {
        return false;
    }
    g->x += dx;
    g->need_redraw = true;
    return true;
}

bool trs_soft_drop(trs_game_t *g)
{
    if (g->state != TRS_RUNNING) {
        return false;
    }
    if (collides(g, g->piece, g->rotation, g->x, g->y + 1)) {
        return false;
    }
    g->y++;
    g->score += 1;
    g->need_redraw = true;
    return true;
}

bool trs_hard_drop(trs_game_t *g)
{
    if (g->state != TRS_RUNNING) {
        return false;
    }
    while (!collides(g, g->piece, g->rotation, g->x, g->y + 1)) {
        g->y++;
        g->score += 2;
    }
    merge_piece(g);
    clear_lines(g);
    spawn_piece(g);
    g->need_redraw = true;
    return true;
}

bool trs_rotate(trs_game_t *g)
{
    if (g->state != TRS_RUNNING) {
        return false;
    }
    int next_rot = (g->rotation + 1) & 3;
    /* simple wall kicks: try current, then ±1 and ±2 columns */
    static const int kicks[5] = {0, -1, 1, -2, 2};
    for (int i = 0; i < 5; i++) {
        if (!collides(g, g->piece, next_rot, g->x + kicks[i], g->y)) {
            g->rotation = next_rot;
            g->x += kicks[i];
            g->need_redraw = true;
            return true;
        }
    }
    return false;
}

void trs_toggle_pause(trs_game_t *g)
{
    if (g->state == TRS_RUNNING) {
        g->state = TRS_PAUSED;
    } else if (g->state == TRS_PAUSED) {
        g->state = TRS_RUNNING;
    }
    g->need_redraw = true;
}

const uint16_t *trs_piece_colors(void)
{
    return s_colors;
}

uint16_t trs_cell_color(uint8_t id)
{
    if (id == 0 || id > 7) {
        return KG_DKGRAY;
    }
    return s_colors[id - 1];
}
