#pragma once

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <stdint.h>
#include <stdio.h>

#define GX2_CLEAR_COLOR 0.2f, 0.13f, 0.38f, 1.0f

// The UI canvas matches the Wii U GamePad's actual physical panel
// resolution (854x480, confirmed spec) rather than an arbitrary larger
// size. This means the GamePad gets a pixel-perfect, unscaled render --
// no downscale blur -- at the cost of the TV output now being the one
// that gets upscaled instead. That's the right tradeoff: the GamePad is
// held close to your face where blur is obvious, while a TV is
// typically viewed from across a room where the same softening is far
// less noticeable, and text/UI (vector-rasterized glyphs and flat
// shapes) upscales more gracefully than it downscales anyway.
#define FONT_BUFFER_WIDTH 854
#define FONT_BUFFER_HEIGHT 480

void Font_Init(void);

void Font_Deinit(void);

void Font_Draw(void);

void Font_Draw_TVDRC(void);

void Font_Clear(void);

void Font_Printw(uint32_t x, uint32_t y, const wchar_t* string);

void Font_Print(uint32_t x, uint32_t y, const char* string);

void Font_Printf(uint32_t x, uint32_t y, const char* msg, ...);

void Font_SetColor(uint8_t r, uint8_t g, uint8_t b, uint8_t a);

// Returns the color last set via Font_SetColor(), packed as r,g,b,a via
// the four out-params. Used by anything that needs to temporarily
// change color and restore it afterward (see draw_button_badge in
// main.c) rather than assuming what the caller had set.
void Font_GetColor(uint8_t* r, uint8_t* g, uint8_t* b, uint8_t* a);

void Font_SetSize(uint32_t size);

// Returns the pixel line-height for whatever size was last passed to
// Font_SetSize() -- the same value Font_Printw() uses internally to
// advance the pen on '\n'. Use this to lay out multi-block screens
// (e.g. a header at one size followed by a list at another) instead of
// hand-picking pixel offsets, which is exactly what caused overlapping
// text in the settings screen: the header's actual rendered height
// depends on the font's real metrics, not a guessed constant.
uint32_t Font_GetLineHeight(void);

// Returns the rendered pixel width of `string` at whatever size was
// last passed to Font_SetSize(), for a single line (stops at the first
// '\n', if any). Use this to right-align or center text instead of
// guessing how much horizontal room a string needs -- guessing is what
// let branding-footer text run off the edge of the screen for any
// string longer than expected.
uint32_t Font_GetTextWidth(const char* string);
