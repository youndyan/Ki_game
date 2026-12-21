/**
 * @file game2048.c
 * @brief 2048 slide/merge logic with random tile spawn and game-over test.
 */
#include "game2048.h"

#include "tal_api.h"

static uint32_t s_rng = 24680U;

void g2048_set_seed(uint32_t seed)
{
    s_rng = seed ? seed : 1U;
}

static uint32_t rnd(void)
{
    s_rng = s_rng * 1103515245U + 12345U;
    return s_rng;
}

static void spawn(g2048_game_t *g)
{
    int empties[G2048_SIZE * G2048_SIZE][2];
    int n = 0;
    for (int r = 0; r < G2048_SIZE; r++) {
        for (int c = 0; c < G2048_SIZE; c++) {
            if (g->cells[r][c] == 0) {
                empties[n][0] = r;
                empties[n][1] = c;
                n++;
            }
        }
    }
    if (n == 0) {
        return;
    }
    int k = (int)(rnd() % (uint32_t)n);
    g->cells[empties[k][0]][empties[k][1]] = (rnd() % 10U == 0U) ? 4U : 2U;
}

void g2048_init(g2048_game_t *g)
{
    g2048_set_seed((uint32_t)tal_system_get_millisecond() | 1U);
    g2048_reset(g);
}

void g2048_reset(g2048_game_t *g)
{
    for (int r = 0; r < G2048_SIZE; r++) {
        for (int c = 0; c < G2048_SIZE; c++) {
            g->cells[r][c] = 0;
        }
    }
    g->score = 0;
    g->best  = 0;
    g->moved = false;
    g->over  = false;
    g->won   = false;
    g->need_redraw = true;
    spawn(g);
    spawn(g);
}

/* Collapse one line of 4 values toward index 0. */
static bool collapse(uint32_t line[G2048_SIZE], uint32_t *score)
{
    uint32_t vals[G2048_SIZE];
    int n = 0;
    for (int i = 0; i < G2048_SIZE; i++) {
        if (line[i] != 0) {
            vals[n++] = line[i];
        }
    }
    uint32_t out[G2048_SIZE] = {0, 0, 0, 0};
    int o = 0;
    for (int i = 0; i < n; i++) {
        if (i + 1 < n && vals[i] == vals[i + 1]) {
            out[o++] = vals[i] * 2;
            *score += vals[i] * 2;
            i++;
        } else {
            out[o++] = vals[i];
        }
    }
    bool changed = false;
    for (int i = 0; i < G2048_SIZE; i++) {
        if (line[i] != out[i]) {
            changed = true;
        }
        line[i] = out[i];
    }
    return changed;
}

static bool can_move(const g2048_game_t *g)
{
    for (int r = 0; r < G2048_SIZE; r++) {
        for (int c = 0; c < G2048_SIZE; c++) {
            if (g->cells[r][c] == 0) {
                return true;
            }
            if (c + 1 < G2048_SIZE && g->cells[r][c] == g->cells[r][c + 1]) {
                return true;
            }
            if (r + 1 < G2048_SIZE && g->cells[r][c] == g->cells[r + 1][c]) {
                return true;
            }
        }
    }
    return false;
}

bool g2048_move(g2048_game_t *g, g2048_dir_t dir)
{
    if (g->over) {
        return false;
    }
    bool changed = false;
    uint32_t line[G2048_SIZE];

    for (int i = 0; i < G2048_SIZE; i++) {
        /* build a line in collapse direction and map it back */
        int idx[G2048_SIZE];
        for (int j = 0; j < G2048_SIZE; j++) {
            switch (dir) {
            case G2048_UP:    idx[j] = j * G2048_SIZE + i; break;
            case G2048_DOWN:  idx[j] = (G2048_SIZE - 1 - j) * G2048_SIZE + i; break;
            case G2048_LEFT:  idx[j] = i * G2048_SIZE + j; break;
            case G2048_RIGHT: idx[j] = i * G2048_SIZE + (G2048_SIZE - 1 - j); break;
            }
            line[j] = g->cells[idx[j] / G2048_SIZE][idx[j] % G2048_SIZE];
        }
        if (collapse(line, &g->score)) {
            changed = true;
        }
        for (int j = 0; j < G2048_SIZE; j++) {
            g->cells[idx[j] / G2048_SIZE][idx[j] % G2048_SIZE] = line[j];
            if (line[j] >= 2048U) {
                g->won = true;
            }
        }
    }

    if (changed) {
        if (g->score > g->best) {
            g->best = g->score;
        }
        spawn(g);
        if (!can_move(g)) {
            g->over = true;
        }
        g->need_redraw = true;
    }
    g->moved = changed;
    return changed;
}
