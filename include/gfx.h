/**
 * @file gfx.h
 * @brief Minimal RGB565 frame-buffer renderer for the game console.
 */
#ifndef KI_GAME_GFX_H
#define KI_GAME_GFX_H

#include <stdbool.h>
#include <stdint.h>

#include "tdl_display_manage.h"

#define KG_RGB565(r, g, b) ((uint16_t)((((r)&0xF8U) << 8) | (((g)&0xFCU) << 3) | (((b)&0xF8U) >> 3)))

#define KG_BLACK   0x0000U
#define KG_WHITE   0xFFFFU
#define KG_RED     0xF800U
#define KG_GREEN   0x07E0U
#define KG_BLUE    0x001FU
#define KG_YELLOW  0xFFE0U
#define KG_CYAN    0x07FFU
#define KG_MAGENTA 0xF81FU
#define KG_GRAY    0x8410U
#define KG_DKGRAY  0x4208U
#define KG_ORANGE  0xFD20U
#define KG_PURPLE  KG_RGB565(0x8EU, 0x48U, 0xFFU)

#define KG_SCREEN_W 320U
#define KG_SCREEN_H 240U

void kg_gfx_bind(TDL_DISP_FRAME_BUFF_T *fb, bool is_swap);
void kg_gfx_clear(uint16_t color);
void kg_gfx_fill_rect(uint16_t x, uint16_t y, uint16_t w, uint16_t h, uint16_t color);
void kg_gfx_char(uint16_t x, uint16_t y, char c, uint16_t fg, uint16_t bg, uint8_t scale);
void kg_gfx_text(uint16_t x, uint16_t y, const char *s, uint16_t fg, uint16_t bg, uint8_t scale);
uint16_t kg_text_width(const char *s, uint8_t scale);

/** UTF-8 text with 12x12 CJK glyphs (ASCII included). Missing glyphs -> box.
 *  scale=1 fits 26 CJK chars per 320px line. */
void kg_gfx_text_utf8(uint16_t x, uint16_t y, const char *s, uint16_t fg, uint16_t bg, uint8_t scale);
/** Width of UTF-8 string in pixels at given scale (all glyphs are 12px wide). */
uint16_t kg_text_width_utf8(const char *s, uint8_t scale);
/** UTF-8 text using the 12x12 or 16x16 CJK font selected by font_px (12/16).
 *  scale is fixed at 1 here; text is drawn at the font's natural pixel size. */
void kg_gfx_text_utf8_size(uint16_t x, uint16_t y, const char *s,
                           uint16_t fg, uint16_t bg, uint8_t font_px);
uint16_t kg_text_width_utf8_size(const char *s, uint8_t font_px);

/* Advance width of one decoded code point at 12/16 px. Printable ASCII is
 * half-width (6/8 px) so English words stay compact; CJK stays full-width. */
uint16_t kg_glyph_advance(uint16_t cp, uint8_t font_px);

/* Global UI font (12 or 16 px). Settings writes it; all UI text reads it. */
void kg_gfx_set_font_px(uint8_t font_px);
uint8_t kg_gfx_font_px(void);
void kg_gfx_text_global(uint16_t x, uint16_t y, const char *s,
                        uint16_t fg, uint16_t bg);
uint16_t kg_text_width_global(const char *s);

#endif /* KI_GAME_GFX_H */
