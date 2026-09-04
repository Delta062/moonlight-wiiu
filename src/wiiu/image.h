#pragma once

// A small PNG loading + GX2 drawing module, layered on top of the same
// compiled shader font.c already uses (a generic "sample this texture,
// alpha blend" shader -- see shaders/font_texture.h). This reuses that
// shader rather than writing/compiling a new one, since there's no GX2
// shader compiler available in this build environment.
//
// Coordinates for Image_Draw are in the same 1920x1080 virtual canvas
// space Font_Print/Font_Printf use (see FONT_BUFFER_WIDTH/HEIGHT in
// font.h), so images and text line up using the same numbers.

#include <stdbool.h>
#include <gx2/texture.h>
#include <gx2/sampler.h>

typedef struct {
    GX2Texture texture;
    GX2Sampler sampler;
    bool loaded;
} Image;

// Call once at startup, alongside Font_Init().
void Image_Init(void);

// Call once at shutdown, alongside Font_Deinit().
void Image_Deinit(void);

// Decodes a PNG from `path` (e.g. "/vol/content/logo.png") and uploads
// it as a GX2 texture. Returns false on any failure (missing file, bad
// data, out of GPU memory) -- callers should treat that as "skip
// drawing this" rather than a fatal error, since a missing decorative
// asset should never take the whole app down.
bool Image_Load(Image* img, const char* path);

// Frees the GPU texture. Safe to call on an image that failed to load
// or was already freed.
void Image_Free(Image* img);

// Draws img as an alpha-blended quad at (x, y) sized (w, h). No-op if
// the image failed to load or Image_Init() hasn't run.
void Image_Draw(const Image* img, float x, float y, float w, float h);
