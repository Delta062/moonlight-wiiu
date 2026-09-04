#pragma once

// A thin C wrapper around nn::swkbd (the Wii U's on-screen software
// keyboard). nn::swkbd is a C++-only API, so the implementation lives in
// keyboard.cpp and this header just exposes plain functions that main.c
// (compiled as C) can call directly.
//
// Typical usage, once per frame while the keyboard is open:
//
//   Keyboard_Open(config.address, "IP address or hostname", 255);
//   ...
//   Keyboard_Update();              // feed fresh VPAD input
//   // draw your own screen contents here (Font_Draw() etc.)
//   Keyboard_DrawTV();               // call inside the TV GX2 render pass
//   Keyboard_DrawDRC();              // call inside the DRC GX2 render pass
//   if (Keyboard_IsDone()) { ... use Keyboard_GetText() ... }
//   if (Keyboard_WasCancelled()) { ... }
//   ...
//   Keyboard_Close();

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

// Allocates work memory, creates the keyboard, and shows the input form.
// initial_text and hint_text may be NULL. Returns false on allocation or
// swkbd failure (caller should not proceed to Update/Draw in that case).
bool Keyboard_Open(const char* initial_text, const char* hint_text, int max_length);

// Feeds the keyboard fresh controller input and advances its internal
// state. Call once per frame, before drawing.
void Keyboard_Update(void);

// Draws the keyboard overlay. Must be called inside an active GX2 render
// pass for the respective screen, after all other content for that screen
// has already been drawn (so the keyboard appears on top).
void Keyboard_DrawTV(void);
void Keyboard_DrawDRC(void);

// True once the user has pressed the keyboard's OK button.
bool Keyboard_IsDone(void);

// True once the user has pressed the keyboard's Cancel button (or B).
bool Keyboard_WasCancelled(void);

// Returns the current input form contents as a UTF-8 C string. Non-ASCII
// characters are replaced with '?' -- fine for IP addresses/hostnames.
// Valid until the next Keyboard_Update() or Keyboard_Close() call.
const char* Keyboard_GetText(void);

// Hides the input form and frees all resources allocated by Keyboard_Open.
void Keyboard_Close(void);

#ifdef __cplusplus
}
#endif
