/**
 * @file gfx.c
 * @brief Frame-buffer drawing. Row bytes are LSB-first per the font8x8 table.
 */
#include "gfx.h"

#include <string.h>

#include "font8x8.h"
#include "font_cn12.h"
#include "font_cn16.h"
#include "tdl_display_draw.h"

static TDL_DISP_FRAME_BUFF_T *s_fb      = NULL;
static bool                   s_is_swap = false;

void kg_gfx_bind(TDL_DISP_FRAME_BUFF_T *fb, bool is_swap)
{
    s_fb      = fb;
    s_is_swap = is_swap;
}

void kg_gfx_clear(uint16_t color)
{
    if (s_fb != NULL) {
        tdl_disp_draw_fill_full(s_fb, color, s_is_swap);
    }
}

void kg_gfx_fill_rect(uint16_t x, uint16_t y, uint16_t w, uint16_t h, uint16_t color)
{
    if (s_fb == NULL || w == 0 || h == 0) {
        return;
    }
    if (x >= s_fb->width || y >= s_fb->height) {
        return;
    }
    if ((uint32_t)x + w > s_fb->width) {
        w = (uint16_t)(s_fb->width - x);
    }
    if ((uint32_t)y + h > s_fb->height) {
        h = (uint16_t)(s_fb->height - y);
    }
    TDL_DISP_RECT_T rect = {
        .x0 = x, .y0 = y, .x1 = (uint16_t)(x + w - 1), .y1 = (uint16_t)(y + h - 1),
    };
    tdl_disp_draw_fill(s_fb, &rect, color, s_is_swap);
}

void kg_gfx_char(uint16_t x, uint16_t y, char c, uint16_t fg, uint16_t bg, uint8_t scale)
{
    uint8_t code = (uint8_t)c;
    if (s_fb == NULL) {
        return;
    }
    if (code >= 128U) {
        code = AK_FONT_MISSING_GLYPH;
    }
    for (uint8_t row = 0; row < AK_FONT_H; row++) {
        uint8_t bits = ak_font8x8[code][row];
        for (uint8_t col = 0; col < AK_FONT_W; col++) {
            uint16_t color = (bits & (1U << col)) ? fg : bg;
            kg_gfx_fill_rect((uint16_t)(x + col * scale), (uint16_t)(y + row * scale), scale, scale, color);
        }
    }
}

void kg_gfx_text(uint16_t x, uint16_t y, const char *s, uint16_t fg, uint16_t bg, uint8_t scale)
{
    uint16_t cx = x;
    if (s == NULL) {
        return;
    }
    for (const char *p = s; *p != '\0'; p++) {
        kg_gfx_char(cx, y, *p, fg, bg, scale);
        cx = (uint16_t)(cx + AK_FONT_W * scale);
    }
}

uint16_t kg_text_width(const char *s, uint8_t scale)
{
    uint16_t n = 0;
    if (s == NULL) {
        return 0;
    }
    for (const char *p = s; *p != '\0'; p++) {
        n++;
    }
    return (uint16_t)(n * AK_FONT_W * scale);
}

/* --------------------------------------------------------------- UTF-8 CJK */

/* Advance width for one code point. The pixel fonts store ASCII glyphs in
 * the left half of a full-width cell (ink cols 0..4 @12px, 1..6 @16px), so
 * their real advance is half width. Using the full CJK cell for English makes
 * every letter drag half a cell of blank space and read as scattered letters.
 * Printable ASCII -> half width so words stay compact; CJK / punctuation /
 * everything else stays full width. */
uint16_t kg_glyph_advance(uint16_t cp, uint8_t font_px)
{
    uint16_t full = (font_px >= 16U) ? (uint16_t)KG_CN16_W : (uint16_t)KG_CN12_W;
    if (cp >= 0x20U && cp <= 0x7EU) {
        return (uint16_t)(full / 2U); /* 6px @12, 8px @16 */
    }
    return full;
}

/* Decode one UTF-8 code point. Returns bytes consumed (1..3) and cp. */
static uint8_t utf8_next(const uint8_t *p, uint16_t *cp)
{
    uint8_t b0 = p[0];
    if (b0 < 0x80U) {
        *cp = b0;
        return 1;
    }
    if ((b0 & 0xE0U) == 0xC0U && p[1] != 0) {
        *cp = (uint16_t)(((uint16_t)(b0 & 0x1FU) << 6) | (uint16_t)(p[1] & 0x3FU));
        return 2;
    }
    if ((b0 & 0xF0U) == 0xE0U && p[1] != 0 && p[2] != 0) {
        *cp = (uint16_t)(((uint16_t)(b0 & 0x0FU) << 12) |
                         ((uint16_t)(p[1] & 0x3FU) << 6) |
                         (uint16_t)(p[2] & 0x3FU));
        return 3;
    }
    *cp = 0xFFFD;
    return 1;
}

/* Binary search the generated codepoint table. */
static const uint8_t *cn_glyph(uint16_t cp)
{
    uint16_t lo = 0;
    uint16_t hi = KG_CN12_COUNT;
    while (lo < hi) {
        uint16_t mid = (uint16_t)((lo + hi) / 2);
        uint16_t v = kg_cn12_codepoints[mid];
        if (v == cp) {
            return &kg_cn12_bitmaps[(uint32_t)mid * KG_CN12_BYTES];
        }
        if (v < cp) {
            lo = (uint16_t)(mid + 1);
        } else {
            hi = mid;
        }
    }
    return NULL;
}

static void kg_gfx_glyph12(uint16_t x, uint16_t y, const uint8_t *g,
                           uint16_t fg, uint16_t bg, uint8_t scale)
{
    for (uint8_t row = 0; row < KG_CN12_H; row++) {
        uint16_t bits = (uint16_t)((uint16_t)(g[row * 2] << 8) | g[row * 2 + 1]);
        for (uint8_t col = 0; col < KG_CN12_W; col++) {
            uint16_t color = (bits & (1U << (15U - col))) ? fg : bg;
            kg_gfx_fill_rect((uint16_t)(x + col * scale), (uint16_t)(y + row * scale),
                             scale, scale, color);
        }
    }
}

/* Solid box used for glyphs missing from the font (better than 8x8 garbage). */
static void kg_gfx_missing12(uint16_t x, uint16_t y, uint16_t fg, uint16_t bg, uint8_t scale)
{
    for (uint8_t row = 0; row < KG_CN12_H; row++) {
        for (uint8_t col = 0; col < KG_CN12_W; col++) {
            bool edge = (row == 0 || row == KG_CN12_H - 1 || col == 0 || col == KG_CN12_W - 1);
            kg_gfx_fill_rect((uint16_t)(x + col * scale), (uint16_t)(y + row * scale),
                             scale, scale, edge ? fg : bg);
        }
    }
}

void kg_gfx_text_utf8(uint16_t x, uint16_t y, const char *s,
                      uint16_t fg, uint16_t bg, uint8_t scale)
{
    uint16_t cx = x;
    const uint8_t *p = (const uint8_t *)s;
    if (s == NULL) {
        return;
    }
    while (*p != 0) {
        uint16_t cp = 0;
        uint8_t n = utf8_next(p, &cp);
        const uint8_t *g = cn_glyph(cp);
        if (g != NULL) {
            kg_gfx_glyph12(cx, y, g, fg, bg, scale);
        } else {
            kg_gfx_missing12(cx, y, fg, bg, scale);
        }
        cx = (uint16_t)(cx + kg_glyph_advance(cp, 12U) * scale);
        p += n;
    }
}

uint16_t kg_text_width_utf8(const char *s, uint8_t scale)
{
    uint16_t width = 0;
    const uint8_t *p = (const uint8_t *)s;
    if (s == NULL) {
        return 0;
    }
    while (*p != 0) {
        uint16_t cp = 0;
        p += utf8_next(p, &cp);
        width = (uint16_t)(width + kg_glyph_advance(cp, 12U) * scale);
    }
    return width;
}

/* ------------------------------------------------- selectable 12/16px font */
static const uint8_t *cn_glyph16(uint16_t cp)
{
    uint16_t lo = 0;
    uint16_t hi = KG_CN16_COUNT;
    while (lo < hi) {
        uint16_t mid = (uint16_t)((lo + hi) / 2);
        uint16_t v = kg_cn16_codepoints[mid];
        if (v == cp) {
            return &kg_cn16_bitmaps[(uint32_t)mid * KG_CN16_BYTES];
        }
        if (v < cp) {
            lo = (uint16_t)(mid + 1);
        } else {
            hi = mid;
        }
    }
    return NULL;
}

static void kg_gfx_glyph16(uint16_t x, uint16_t y, const uint8_t *g,
                           uint16_t fg, uint16_t bg)
{
    for (uint8_t row = 0; row < KG_CN16_H; row++) {
        uint16_t bits = (uint16_t)((uint16_t)(g[row * 2] << 8) | g[row * 2 + 1]);
        for (uint8_t col = 0; col < KG_CN16_W; col++) {
            uint16_t color = (bits & (1U << (15U - col))) ? fg : bg;
            kg_gfx_fill_rect((uint16_t)(x + col), (uint16_t)(y + row), 1, 1, color);
        }
    }
}

static void kg_gfx_missing16(uint16_t x, uint16_t y, uint16_t fg, uint16_t bg)
{
    for (uint8_t row = 0; row < KG_CN16_H; row++) {
        for (uint8_t col = 0; col < KG_CN16_W; col++) {
            bool edge = (row == 0 || row == KG_CN16_H - 1 || col == 0 || col == KG_CN16_W - 1);
            kg_gfx_fill_rect((uint16_t)(x + col), (uint16_t)(y + row), 1, 1, edge ? fg : bg);
        }
    }
}

void kg_gfx_text_utf8_size(uint16_t x, uint16_t y, const char *s,
                           uint16_t fg, uint16_t bg, uint8_t font_px)
{
    if (font_px < 16) {
        kg_gfx_text_utf8(x, y, s, fg, bg, 1);
        return;
    }
    uint16_t cx = x;
    const uint8_t *p = (const uint8_t *)s;
    if (s == NULL) {
        return;
    }
    while (*p != 0) {
        uint16_t cp = 0;
        uint8_t n = utf8_next(p, &cp);
        const uint8_t *g = cn_glyph16(cp);
        if (g != NULL) {
            kg_gfx_glyph16(cx, y, g, fg, bg);
        } else {
            kg_gfx_missing16(cx, y, fg, bg);
        }
        cx = (uint16_t)(cx + kg_glyph_advance(cp, 16U));
        p += n;
    }
}

uint16_t kg_text_width_utf8_size(const char *s, uint8_t font_px)
{
    uint16_t width = 0;
    const uint8_t *p = (const uint8_t *)s;
    if (s == NULL) {
        return 0;
    }
    while (*p != 0) {
        uint16_t cp = 0;
        p += utf8_next(p, &cp);
        width = (uint16_t)(width + kg_glyph_advance(cp, font_px));
    }
    return width;
}

/* ---------------------------------------------------- globally selected UI font */
static uint8_t s_global_font_px = 12;

void kg_gfx_set_font_px(uint8_t font_px)
{
    s_global_font_px = (font_px >= 16U) ? 16U : 12U;
}

uint8_t kg_gfx_font_px(void)
{
    return s_global_font_px;
}

void kg_gfx_text_global(uint16_t x, uint16_t y, const char *s,
                        uint16_t fg, uint16_t bg)
{
    kg_gfx_text_utf8_size(x, y, s, fg, bg, s_global_font_px);
}

uint16_t kg_text_width_global(const char *s)
{
    return kg_text_width_utf8_size(s, s_global_font_px);
}
