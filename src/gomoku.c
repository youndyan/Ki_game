/**
 * @file gomoku.c
 * @brief 15x15 Gomoku logic + lightweight attack/defence scoring AI.
 *
 * The AI scores only candidate cells within 2 of an existing stone (no full
 * 225-cell scan in the hot path), in four directions.  It combines "my best
 * line" with "opponent's best line" so it both attacks and blocks.  A single
 * pick is well under a millisecond on the T5AI, so it can run synchronously
 * in the 5ms main loop without stuttering.
 */
#include "gomoku.h"

#include <string.h>

void gmo_init(gmo_game_t *g)
{
    if (g == NULL) return;
    memset(g, 0, sizeof(*g));
    g->turn = GMO_BLACK;
    g->winner = GMO_EMPTY;
    g->cursor_x = GMO_SIZE / 2U;
    g->cursor_y = GMO_SIZE / 2U;
    g->last_x = 0xFFU;
    g->last_y = 0xFFU;
    g->state = GMO_PLAYING;
    g->need_redraw = true;
}

void gmo_reset(gmo_game_t *g)
{
    gmo_init(g);
}

bool gmo_can_place(const gmo_game_t *g, uint8_t x, uint8_t y)
{
    return g != NULL && x < GMO_SIZE && y < GMO_SIZE &&
           g->board[y][x] == GMO_EMPTY;
}

bool gmo_cursor(gmo_game_t *g, int dx, int dy)
{
    if (g == NULL) return false;
    int nx = (int)g->cursor_x + dx;
    int ny = (int)g->cursor_y + dy;
    if (nx < 0) nx = 0;
    if (ny < 0) ny = 0;
    if (nx >= (int)GMO_SIZE) nx = (int)GMO_SIZE - 1;
    if (ny >= (int)GMO_SIZE) ny = (int)GMO_SIZE - 1;
    if ((uint8_t)nx == g->cursor_x && (uint8_t)ny == g->cursor_y) return false;
    g->cursor_x = (uint8_t)nx;
    g->cursor_y = (uint8_t)ny;
    g->need_redraw = true;
    return true;
}

/* Count stones of `color` from (x,y) along (dx,dy), excluding the origin,
 * until the board edge / an empty / an opponent stone.  Also detect an open
 * end (gap for one more stone) to value live threes/fours. */
static int run_length(const gmo_game_t *g, int x, int y, int dx, int dy,
                      uint8_t color, bool *open_end)
{
    int len = 0;
    int nx = x + dx, ny = y + dy;
    while (nx >= 0 && nx < (int)GMO_SIZE && ny >= 0 && ny < (int)GMO_SIZE &&
           g->board[ny][nx] == color) {
        len++;
        nx += dx; ny += dy;
    }
    if (nx >= 0 && nx < (int)GMO_SIZE && ny >= 0 && ny < (int)GMO_SIZE &&
        g->board[ny][nx] == GMO_EMPTY) {
        *open_end = true;
    }
    return len;
}

/* Score a hypothetical placement of `color` at (x,y).  Higher is better.
 * Five in a row dominates everything; open fours > closed fours > open
 * threes, etc.  Two directions combine additively (a double-three is strong). */
static int cell_score(const gmo_game_t *g, int x, int y, uint8_t color)
{
    static const int dirs[4][2] = {{1,0},{0,1},{1,1},{1,-1}};
    int total = 0;
    for (int d = 0; d < 4; d++) {
        int dx = dirs[d][0], dy = dirs[d][1];
        bool open1 = false, open2 = false;
        int a = run_length(g, x, y,  dx,  dy, color, &open1);
        int b = run_length(g, x, y, -dx, -dy, color, &open2);
        int run = a + b + 1;               /* include the new stone */
        int open = (open1 ? 1 : 0) + (open2 ? 1 : 0);
        int v;
        if (run >= 5)        v = 1000000;
        else if (run == 4)   v = (open == 2) ? 100000 : (open == 1 ? 10000 : 100);
        else if (run == 3)   v = (open == 2) ? 8000 : (open == 1 ? 800 : 80);
        else if (run == 2)   v = (open == 2) ? 600 : (open == 1 ? 80 : 10);
        else                 v = 8;
        total += v;
    }
    return total;
}

bool gmo_ai_pick(const gmo_game_t *g, uint8_t color,
                 uint8_t *out_x, uint8_t *out_y)
{
    if (g == NULL || out_x == NULL || out_y == NULL) return false;
    if (color != GMO_BLACK && color != GMO_WHITE) return false;
    uint8_t foe = (color == GMO_BLACK) ? GMO_WHITE : GMO_BLACK;

    int best = -1;
    uint8_t bx = GMO_SIZE / 2U, by = GMO_SIZE / 2U;
    /* Candidate cells: empty and within 2 of any stone. */
    for (uint8_t y = 0U; y < GMO_SIZE; y++) {
        for (uint8_t x = 0U; x < GMO_SIZE; x++) {
            if (g->board[y][x] != GMO_EMPTY) continue;
            bool near = false;
            for (int dy = -2; dy <= 2 && !near; dy++) {
                for (int dx = -2; dx <= 2; dx++) {
                    int nx = (int)x + dx, ny = (int)y + dy;
                    if (nx < 0 || ny < 0 || nx >= (int)GMO_SIZE || ny >= (int)GMO_SIZE) continue;
                    if (g->board[ny][nx] != GMO_EMPTY) { near = true; break; }
                }
            }
            if (!near) continue;
            /* Attack + a slightly discounted block of the opponent. */
            int mine = cell_score(g, (int)x, (int)y, color);
            int block = cell_score(g, (int)x, (int)y, foe);
            int score = mine + block * 9 / 10;
            if (score > best) {
                best = score;
                bx = x; by = y;
            }
        }
    }
    if (best < 0) {  /* empty board: centre */
        bx = by = GMO_SIZE / 2U;
    }
    *out_x = bx;
    *out_y = by;
    return true;
}

/* Check whether the last stone at (x,y) completes five in a row. */
static bool wins_at(const gmo_game_t *g, int x, int y, uint8_t color)
{
    static const int dirs[4][2] = {{1,0},{0,1},{1,1},{1,-1}};
    for (int d = 0; d < 4; d++) {
        int dx = dirs[d][0], dy = dirs[d][1];
        int count = 1;
        for (int s = 1; s <= 4; s++) {
            int nx = x + dx * s, ny = y + dy * s;
            if (nx < 0 || ny < 0 || nx >= (int)GMO_SIZE || ny >= (int)GMO_SIZE) break;
            if (g->board[ny][nx] != color) break;
            count++;
        }
        for (int s = 1; s <= 4; s++) {
            int nx = x - dx * s, ny = y - dy * s;
            if (nx < 0 || ny < 0 || nx >= (int)GMO_SIZE || ny >= (int)GMO_SIZE) break;
            if (g->board[ny][nx] != color) break;
            count++;
        }
        if (count >= 5) return true;
    }
    return false;
}

bool gmo_place(gmo_game_t *g, uint8_t x, uint8_t y, uint8_t color)
{
    if (g == NULL || g->state != GMO_PLAYING) return false;
    if (color != GMO_BLACK && color != GMO_WHITE) return false;
    if (!gmo_can_place(g, x, y)) return false;

    g->board[y][x] = color;
    g->last_x = x;
    g->last_y = y;
    g->cursor_x = x;
    g->cursor_y = y;
    g->move_no++;
    g->need_redraw = true;

    if (wins_at(g, (int)x, (int)y, color)) {
        g->winner = color;
        g->state = GMO_WIN;
    } else if (g->move_no >= GMO_SIZE * GMO_SIZE) {
        g->winner = GMO_DRAW;
        g->state = GMO_DRAW_END;
    } else {
        g->turn = (color == GMO_BLACK) ? GMO_WHITE : GMO_BLACK;
    }
    return true;
}

uint16_t gmo_serialize_move(const gmo_game_t *g, uint8_t x, uint8_t y,
                            uint8_t color, uint8_t *buf, uint16_t cap)
{
    if (buf == NULL || cap < 5U) return 0U;
    /* Write the sequence number of THIS move (the one being serialized).
     * Callers serialize right after gmo_place(), so move_no already counts it. */
    buf[0] = x;
    buf[1] = y;
    buf[2] = color;
    buf[3] = (uint8_t)(g->move_no & 0xFFU);
    buf[4] = (uint8_t)((g->move_no >> 8) & 0xFFU);
    return 5U;
}

bool gmo_deserialize_move(gmo_game_t *g, const uint8_t *buf, uint16_t len)
{
    if (g == NULL || buf == NULL || len < 5U) return false;
    uint8_t x = buf[0], y = buf[1], color = buf[2];
    if (x >= GMO_SIZE || y >= GMO_SIZE) return false;
    if (color != GMO_BLACK && color != GMO_WHITE) return false;
    /* Reject a stale/duplicate move by move number. */
    uint16_t mv = (uint16_t)(buf[3] | ((uint16_t)buf[4] << 8));
    if (mv != (uint16_t)(g->move_no + 1U)) return false;
    return gmo_place(g, x, y, color);
}
