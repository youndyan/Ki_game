/**
 * @file xiangqi.c
 * @brief Chinese chess rules engine + lightweight AI. Pure integer logic.
 *
 * Movement rules implemented:
 *  - King/Advisor: inside the 3x3 palace, orthogonal / diagonal one step;
 *  - Elephant: two-step diagonal, blocked at the "eye", cannot cross river;
 *  - Horse: L-shape, blocked at the adjacent orthogonal "leg";
 *  - Rook: any distance along a rank/file, no jumping;
 *  - Cannon: moves like a rook, but captures only by jumping exactly one
 *    screen piece;
 *  - Pawn: forward one; after crossing the river it may also move sideways.
 *  - A move is illegal if it leaves one's own king in check ("flying king"
 *    direct confrontation is also treated as check).
 *  - Checkmate = in check with no legal reply; stalemate = no legal reply
 *    while not in check (scored as a draw here).
 */
#include "xiangqi.h"

#include <string.h>

#define XQ_MAX_MOVES 128U

typedef struct {
    uint8_t fx, fy, tx, ty;
} xq_move_t;

void xq_init(xq_game_t *g)
{
    if (g == NULL) return;
    memset(g, 0, sizeof(*g));
    g->turn = XQ_RED;
    g->winner = XQ_EMPTY;
    g->cursor_x = 4U; g->cursor_y = 9U;
    g->sel_x = XQ_NONE; g->sel_y = XQ_NONE;
    g->last_fx = XQ_NONE; g->last_fy = XQ_NONE;
    g->last_tx = XQ_NONE; g->last_ty = XQ_NONE;
    g->state = XQ_PLAYING;
    g->need_redraw = true;

    /* Back rank (black row 0, red row 9): rook horse elephant advisor king
     * advisor elephant horse rook. */
    static const uint8_t back[XQ_COLS] = {
        XQ_ROOK, XQ_HORSE, XQ_ELEPHANT, XQ_ADVISOR, XQ_KING,
        XQ_ADVISOR, XQ_ELEPHANT, XQ_HORSE, XQ_ROOK,
    };
    for (uint8_t c = 0U; c < XQ_COLS; c++) {
        g->board[0U][c] = XQ_PIECE(XQ_BLACK, back[c]);
        g->board[9U][c] = XQ_PIECE(XQ_RED,   back[c]);
    }
    /* Cannons on row 2 / row 7 at columns 1 and 7. */
    g->board[2U][1U] = XQ_PIECE(XQ_BLACK, XQ_CANNON);
    g->board[2U][7U] = XQ_PIECE(XQ_BLACK, XQ_CANNON);
    g->board[7U][1U] = XQ_PIECE(XQ_RED,   XQ_CANNON);
    g->board[7U][7U] = XQ_PIECE(XQ_RED,   XQ_CANNON);
    /* Pawns on row 3 / row 6 at columns 0,2,4,6,8. */
    static const uint8_t pawn_cols[5] = {0U, 2U, 4U, 6U, 8U};
    for (uint8_t i = 0U; i < 5U; i++) {
        g->board[3U][pawn_cols[i]] = XQ_PIECE(XQ_BLACK, XQ_PAWN);
        g->board[6U][pawn_cols[i]] = XQ_PIECE(XQ_RED,   XQ_PAWN);
    }
}

void xq_reset(xq_game_t *g)
{
    xq_init(g);
}

bool xq_cursor(xq_game_t *g, int dx, int dy)
{
    if (g == NULL) return false;
    int nx = (int)g->cursor_x + dx;
    int ny = (int)g->cursor_y + dy;
    if (nx < 0) nx = 0;
    if (ny < 0) ny = 0;
    if (nx >= (int)XQ_COLS) nx = (int)XQ_COLS - 1;
    if (ny >= (int)XQ_ROWS) ny = (int)XQ_ROWS - 1;
    if ((uint8_t)nx == g->cursor_x && (uint8_t)ny == g->cursor_y) return false;
    g->cursor_x = (uint8_t)nx;
    g->cursor_y = (uint8_t)ny;
    g->need_redraw = true;
    return true;
}

static bool in_palace(uint8_t color, int x, int y)
{
    if (x < 3 || x > 5) return false;
    if (color == XQ_RED)   return y >= 7 && y <= 9;
    return y >= 0 && y <= 2; /* black */
}

static bool own_piece(uint8_t p, uint8_t color)
{
    return p != XQ_EMPTY && XQ_COLOR(p) == color;
}

/* Forward direction in row space: red moves up (decreasing y). */
static int pawn_forward(uint8_t color)
{
    return (color == XQ_RED) ? -1 : 1;
}

static bool crossed_river(uint8_t color, int y)
{
    return (color == XQ_RED) ? (y <= 4) : (y >= 5);
}

/* Collect pseudo-legal destination cells for the piece at (x,y) into out[].
 * Returns the number of destinations (board bounds and own-piece excluded).
 * Captures (enemy piece) are included. */
static int gen_dests(const xq_game_t *g, int x, int y, uint8_t *out, int cap)
{
    uint8_t p = g->board[y][x];
    uint8_t color = XQ_COLOR(p);
    uint8_t type = XQ_TYPE(p);
    int n = 0;

    /* helper via macro: add (cx,cy) if on board and not our own piece */
#define ADD(cx, cy) do {                                                   \
        int ax_ = (cx), ay_ = (cy);                                        \
        if (ax_ >= 0 && ax_ < (int)XQ_COLS && ay_ >= 0 && ay_ < (int)XQ_ROWS) { \
            uint8_t q_ = g->board[ay_][ax_];                               \
            if (!own_piece(q_, color)) {                                   \
                if (n < cap) out[n++] = (uint8_t)(ay_ * XQ_COLS + ax_);     \
            }                                                              \
        }                                                                  \
    } while (0)

    switch (type) {
    case XQ_KING: {
        static const int d[4][2] = {{1,0},{-1,0},{0,1},{0,-1}};
        for (int i = 0; i < 4; i++) {
            int nx = x + d[i][0], ny = y + d[i][1];
            if (in_palace(color, nx, ny)) ADD(nx, ny);
        }
        /* Flying king: capture the opposing king along an open file. */
        int dir = pawn_forward(color);
        for (int ny = y + dir; ny >= 0 && ny < (int)XQ_ROWS; ny += dir) {
            uint8_t q = g->board[ny][x];
            if (q == XQ_EMPTY) continue;
            if (XQ_COLOR(q) != color && XQ_TYPE(q) == XQ_KING) ADD(x, ny);
            break;
        }
        break;
    }
    case XQ_ADVISOR: {
        static const int d[4][2] = {{1,1},{1,-1},{-1,1},{-1,-1}};
        for (int i = 0; i < 4; i++) {
            int nx = x + d[i][0], ny = y + d[i][1];
            if (in_palace(color, nx, ny)) ADD(nx, ny);
        }
        break;
    }
    case XQ_ELEPHANT: {
        static const int d[4][2] = {{2,2},{2,-2},{-2,2},{-2,-2}};
        for (int i = 0; i < 4; i++) {
            int nx = x + d[i][0], ny = y + d[i][1];
            int ex = x + d[i][0] / 2, ey = y + d[i][1] / 2; /* eye */
            if (nx < 0 || nx >= (int)XQ_COLS || ny < 0 || ny >= (int)XQ_ROWS) continue;
            if (crossed_river(color, ny)) continue;          /* cannot cross */
            if (g->board[ey][ex] != XQ_EMPTY) continue;      /* blocked eye */
            ADD(nx, ny);
        }
        break;
    }
    case XQ_HORSE: {
        /* (dx,dy, leg_dx,leg_dy) */
        static const int m[8][4] = {
            { 2, 1, 1, 0}, { 2,-1, 1, 0}, {-2, 1,-1, 0}, {-2,-1,-1, 0},
            { 1, 2, 0, 1}, {-1, 2, 0, 1}, { 1,-2, 0,-1}, {-1,-2, 0,-1},
        };
        for (int i = 0; i < 8; i++) {
            int lx = x + m[i][2], ly = y + m[i][3];
            if (lx < 0 || lx >= (int)XQ_COLS || ly < 0 || ly >= (int)XQ_ROWS) continue;
            if (g->board[ly][lx] != XQ_EMPTY) continue;      /* blocked leg */
            ADD(x + m[i][0], y + m[i][1]);
        }
        break;
    }
    case XQ_ROOK:
    case XQ_CANNON: {
        static const int d[4][2] = {{1,0},{-1,0},{0,1},{0,-1}};
        for (int i = 0; i < 4; i++) {
            int nx = x + d[i][0], ny = y + d[i][1];
            int screen = 0; /* pieces jumped so far */
            while (nx >= 0 && nx < (int)XQ_COLS && ny >= 0 && ny < (int)XQ_ROWS) {
                uint8_t q = g->board[ny][nx];
                if (type == XQ_ROOK) {
                    if (q == XQ_EMPTY) { ADD(nx, ny); }
                    else { if (!own_piece(q, color)) ADD(nx, ny); break; }
                } else { /* cannon */
                    if (screen == 0) {
                        if (q == XQ_EMPTY) ADD(nx, ny);
                        else screen = 1;     /* first piece becomes the screen */
                    } else {
                        if (q != XQ_EMPTY) {
                            if (!own_piece(q, color)) ADD(nx, ny);
                            break;           /* stop at the first piece past screen */
                        }
                    }
                }
                nx += d[i][0]; ny += d[i][1];
            }
        }
        break;
    }
    case XQ_PAWN: {
        int fwd = pawn_forward(color);
        ADD(x, y + fwd);
        if (crossed_river(color, y)) {
            ADD(x - 1, y);
            ADD(x + 1, y);
        }
        break;
    }
    default:
        break;
    }
#undef ADD
    return n;
}

/* Is square (x,y) attacked by any piece of `by_color`? */
static bool square_attacked(const xq_game_t *g, int x, int y, uint8_t by_color)
{
    for (int fy = 0; fy < (int)XQ_ROWS; fy++) {
        for (int fx = 0; fx < (int)XQ_COLS; fx++) {
            uint8_t p = g->board[fy][fx];
            if (!own_piece(p, by_color)) continue;
            /* Generate destinations for the attacker and see if (x,y) is one. */
            uint8_t dests[64];
            int nd = gen_dests(g, fx, fy, dests, (int)(sizeof(dests)));
            for (int i = 0; i < nd; i++) {
                if (dests[i] == (uint8_t)(y * XQ_COLS + x)) return true;
            }
        }
    }
    return false;
}

bool xq_in_check(const xq_game_t *g, uint8_t color)
{
    if (g == NULL) return false;
    int kx = XQ_NONE, ky = XQ_NONE;
    for (int y = 0; y < (int)XQ_ROWS; y++) {
        for (int x = 0; x < (int)XQ_COLS; x++) {
            uint8_t p = g->board[y][x];
            if (XQ_COLOR(p) == color && XQ_TYPE(p) == XQ_KING) {
                kx = x; ky = y; break;
            }
        }
        if (kx != XQ_NONE) break;
    }
    if (kx == XQ_NONE) return true; /* king gone = check */
    return square_attacked(g, kx, ky,
                           (color == XQ_RED) ? XQ_BLACK : XQ_RED);
}

void xq_apply(xq_game_t *g, uint8_t fx, uint8_t fy, uint8_t tx, uint8_t ty,
              uint8_t *captured_out)
{
    uint8_t moving = g->board[fy][fx];
    uint8_t captured = g->board[ty][tx];
    if (captured_out) *captured_out = captured;
    g->board[fy][fx] = XQ_EMPTY;
    g->board[ty][tx] = moving;
}

/* Generate every LEGAL move for `color` into out[] (max cap). */
static int gen_legal_moves(xq_game_t *g, uint8_t color, xq_move_t *out, int cap)
{
    int n = 0;
    for (int y = 0; y < (int)XQ_ROWS && n < cap; y++) {
        for (int x = 0; x < (int)XQ_COLS && n < cap; x++) {
            uint8_t p = g->board[y][x];
            if (!own_piece(p, color)) continue;
            uint8_t dests[64];
            int nd = gen_dests(g, x, y, dests, (int)(sizeof(dests)));
            for (int i = 0; i < nd && n < cap; i++) {
                int tx = dests[i] % XQ_COLS;
                int ty = dests[i] / XQ_COLS;
                uint8_t saving = g->board[ty][tx];
                uint8_t moving = g->board[y][x];
                g->board[y][x] = XQ_EMPTY;
                g->board[ty][tx] = moving;
                bool self_check = xq_in_check(g, color);
                g->board[y][x] = moving;
                g->board[ty][tx] = saving;
                if (!self_check) {
                    out[n].fx = (uint8_t)x; out[n].fy = (uint8_t)y;
                    out[n].tx = (uint8_t)tx; out[n].ty = (uint8_t)ty;
                    n++;
                }
            }
        }
    }
    return n;
}

bool xq_move_legal(const xq_game_t *g, uint8_t fx, uint8_t fy,
                   uint8_t tx, uint8_t ty, uint8_t color)
{
    if (g == NULL || g->state != XQ_PLAYING) return false;
    if (color != XQ_RED && color != XQ_BLACK) return false;
    if (fx >= XQ_COLS || fy >= XQ_ROWS || tx >= XQ_COLS || ty >= XQ_ROWS) return false;
    xq_game_t tmp;
    memcpy(&tmp, g, sizeof(tmp)); /* gen_legal_moves mutates during trial moves */
    if (!own_piece(tmp.board[fy][fx], color)) return false;
    xq_move_t moves[XQ_MAX_MOVES];
    int n = gen_legal_moves(&tmp, color, moves, (int)(XQ_MAX_MOVES));
    for (int i = 0; i < n; i++) {
        if (moves[i].fx == fx && moves[i].fy == fy &&
            moves[i].tx == tx && moves[i].ty == ty) return true;
    }
    return false;
}

bool xq_move(xq_game_t *g, uint8_t fx, uint8_t fy,
             uint8_t tx, uint8_t ty, uint8_t color)
{
    if (g == NULL || g->state != XQ_PLAYING) return false;
    if (color != XQ_RED && color != XQ_BLACK) return false;
    if (fx >= XQ_COLS || fy >= XQ_ROWS || tx >= XQ_COLS || ty >= XQ_ROWS) return false;
    if (!own_piece(g->board[fy][fx], color)) return false;

    /* Validate via the full legal-move generator (handles all rules + check). */
    xq_move_t moves[XQ_MAX_MOVES];
    int n = gen_legal_moves(g, color, moves, (int)(XQ_MAX_MOVES));
    bool found = false;
    for (int i = 0; i < n; i++) {
        if (moves[i].fx == fx && moves[i].fy == fy &&
            moves[i].tx == tx && moves[i].ty == ty) { found = true; break; }
    }
    if (!found) return false;

    uint8_t captured;
    xq_apply(g, fx, fy, tx, ty, &captured);
    /* King captured -> immediate win. */
    if (captured != XQ_EMPTY && XQ_TYPE(captured) == XQ_KING) {
        g->winner = color;
        g->state = XQ_CHECKMATE;
    }
    g->last_fx = fx; g->last_fy = fy; g->last_tx = tx; g->last_ty = ty;
    g->cursor_x = tx; g->cursor_y = ty;
    g->sel_x = XQ_NONE; g->sel_y = XQ_NONE;
    g->move_no++;
    g->need_redraw = true;
    if (g->state == XQ_PLAYING) {
        uint8_t foe = (color == XQ_RED) ? XQ_BLACK : XQ_RED;
        /* Mate / stalemate detection for the opponent. */
        xq_move_t replies[XQ_MAX_MOVES];
        int rn = gen_legal_moves(g, foe, replies, (int)(XQ_MAX_MOVES));
        if (rn == 0) {
            /* Xiangqi (unlike chess) has NO stalemate draw: a side with no
             * legal move LOSES, whether or not its king is in check.  The old
             * stalemate->DRAW rule was why mating the computer sometimes
             * showed "和棋" instead of "你赢了". */
            g->winner = color;
            g->state = XQ_CHECKMATE;
        } else {
            g->turn = foe;
        }
    }
    return true;
}

bool xq_activate(xq_game_t *g)
{
    if (g == NULL || g->state != XQ_PLAYING) return false;
    uint8_t x = g->cursor_x, y = g->cursor_y;
    uint8_t p = g->board[y][x];

    if (g->sel_x == XQ_NONE) {
        if (!own_piece(p, g->turn)) return false;
        g->sel_x = x; g->sel_y = y;
        g->need_redraw = true;
        return true;
    }
    if (g->sel_x == x && g->sel_y == y) {
        g->sel_x = XQ_NONE; g->sel_y = XQ_NONE; /* deselect */
        g->need_redraw = true;
        return true;
    }
    /* Trying a move: if the target holds our own piece, switch selection. */
    if (own_piece(p, g->turn)) {
        g->sel_x = x; g->sel_y = y;
        g->need_redraw = true;
        return true;
    }
    return xq_move(g, g->sel_x, g->sel_y, x, y, g->turn);
}

static const int s_piece_value[8] = {
    0, 10000, 200, 200, 400, 900, 450, 100,  /* KING A E H R C P */
};

/* Look-ahead evaluation of one candidate move:
 *   own material gain  -  the best capture the opponent can answer with
 *   + centre/advance position  +  check bonus  +  mate bonus.
 * This "1.5-ply" search is cheap (one legal-move generation per candidate)
 * yet stops the old 1-ply greed from hanging a rook to win a pawn.
 * gen_legal_moves() itself does trial moves + self-check filtering. */
static int xq_eval_move(const xq_game_t *base, const xq_move_t *mv, uint8_t color)
{
    xq_game_t tmp;
    memcpy(&tmp, base, sizeof(tmp));
    uint8_t moving = tmp.board[mv->fy][mv->fx];
    uint8_t captured = tmp.board[mv->ty][mv->tx];
    uint8_t foe = (color == XQ_RED) ? XQ_BLACK : XQ_RED;

    int score = 0;
    if (captured != XQ_EMPTY) {
        score += s_piece_value[XQ_TYPE(captured)] * 10 / s_piece_value[XQ_TYPE(moving)];
    }
    /* Centre bias and crossing the river. */
    int cx = (int)mv->tx > 4 ? (int)mv->tx - 4 : 4 - (int)mv->tx;
    score += (4 - cx);            /* closer to centre file 4 is better */
    score += ((int)mv->ty >= 3 && (int)mv->ty <= 6) ? 2 : 0;

    /* Apply the move on the local board. */
    tmp.board[mv->fy][mv->fx] = XQ_EMPTY;
    tmp.board[mv->ty][mv->tx] = moving;
    bool gives_check = xq_in_check(&tmp, foe);
    if (gives_check) score += 30;

    /* Opponent's best reply: if it can capture a valuable piece of ours,
     * discount this move heavily.  Also detect checkmate (no legal replies). */
    xq_move_t replies[XQ_MAX_MOVES];
    int rn = gen_legal_moves(&tmp, foe, replies, (int)(XQ_MAX_MOVES));
    if (rn == 0) {
        /* Opponent has no legal move -> mate (Xiangqi: stalemate also loses). */
        score += 10000;
    } else {
        int worst = 0;
        for (int i = 0; i < rn; i++) {
            uint8_t victim = tmp.board[replies[i].ty][replies[i].tx];
            if (victim == XQ_EMPTY) continue;
            int v = s_piece_value[XQ_TYPE(victim)];
            if (v > worst) worst = v;
        }
        /* A hanging KING is impossible (illegal), so worst is a real piece. */
        score -= (worst * 8) / 10; /* 0.8 weight: avoid hanging, still attack */
    }
    (void)gives_check;
    return score;
}

bool xq_ai_pick(const xq_game_t *g, uint8_t color,
                uint8_t *fx, uint8_t *fy, uint8_t *tx, uint8_t *ty)
{
    if (g == NULL || fx == NULL || fy == NULL || tx == NULL || ty == NULL) return false;
    xq_game_t tmp;
    memcpy(&tmp, g, sizeof(tmp)); /* local copy, search without touching board */
    xq_move_t moves[XQ_MAX_MOVES];
    int n = gen_legal_moves(&tmp, color, moves, (int)(XQ_MAX_MOVES));
    if (n == 0) return false;

    int best = -1000000;
    xq_move_t bm = moves[0];
    for (int i = 0; i < n; i++) {
        int score = xq_eval_move(&tmp, &moves[i], color);
        /* Tiny deterministic tie-break by move index for variety-free play. */
        if (score > best) { best = score; bm = moves[i]; }
    }
    *fx = bm.fx; *fy = bm.fy; *tx = bm.tx; *ty = bm.ty;
    return true;
}

const char *xq_piece_glyph(uint8_t piece)
{
    static const char *red[8]   = {"", "帅", "仕", "相", "马", "车", "炮", "兵"};
    static const char *black[8] = {"", "将", "士", "象", "马", "车", "炮", "卒"};
    if (piece == XQ_EMPTY) return "";
    uint8_t t = XQ_TYPE(piece);
    if (t > XQ_PAWN) return "";
    return (XQ_COLOR(piece) == XQ_RED) ? red[t] : black[t];
}

uint16_t xq_serialize_move(const xq_game_t *g,
                           uint8_t fx, uint8_t fy, uint8_t tx, uint8_t ty,
                           uint8_t color, uint8_t *buf, uint16_t cap)
{
    if (buf == NULL || cap < 7U) return 0U;
    buf[0] = fx; buf[1] = fy; buf[2] = tx; buf[3] = ty;
    buf[4] = color;
    buf[5] = (uint8_t)(g->move_no & 0xFFU);
    buf[6] = (uint8_t)((g->move_no >> 8) & 0xFFU);
    return 7U;
}

bool xq_deserialize_move(xq_game_t *g, const uint8_t *buf, uint16_t len)
{
    if (g == NULL || buf == NULL || len < 7U) return false;
    uint16_t mv = (uint16_t)(buf[5] | ((uint16_t)buf[6] << 8));
    if (mv != (uint16_t)(g->move_no + 1U)) return false;
    return xq_move(g, buf[0], buf[1], buf[2], buf[3], buf[4]);
}
