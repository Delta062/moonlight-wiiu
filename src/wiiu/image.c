#include "image.h"
#include "font.h"

#include "shaders/font_texture.h"

#include <whb/gfx.h>
#include <gx2/draw.h>
#include <gx2/registers.h>
#include <gx2/utils.h>
#include <gx2r/surface.h>
#include <gx2r/draw.h>
#include <gx2/mem.h>

#include <malloc.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// Only PNG support is needed here, and STBI_NO_STDIO keeps stb_image from
// pulling in its own file-handling path -- we read the file ourselves
// (matches how the rest of this codebase already does file I/O) and hand
// stb_image an in-memory buffer to decode.
#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_PNG
#define STBI_NO_STDIO
#define STBI_NO_THREAD_LOCALS
#include "stb_image.h"

static WHBGfxShaderGroup sImageShader = {};
static bool sImageShaderLoaded = false;

// One shared, GX2-alignment'd vertex buffer reused for every Image_Draw
// call. Draws happen serially on the single render thread, so reuse is
// safe -- this mirrors the exact pattern wiiu.c already uses for its own
// dynamically-positioned video quad (tvAttribs/drcAttribs): a persistent
// memalign'd buffer, written fresh each draw, then GX2Invalidate'd before
// the GPU reads it. A single call's worth of data on the C stack would
// not be safe here, since the GPU may read the buffer after this
// function returns.
#define IMAGE_VERTEX_FLOATS (4 * 4)
static float* sImageVertexBuffer = NULL;

void Image_Init(void)
{
    if (sImageShaderLoaded) {
        return;
    }

    WHBGfxLoadGFDShaderGroup(&sImageShader, 0, font_texture_gsh);
    WHBGfxInitShaderAttribute(&sImageShader, "in_pos", 0, 0, GX2_ATTRIB_FORMAT_FLOAT_32_32);
    WHBGfxInitShaderAttribute(&sImageShader, "in_texCoord", 0, 8, GX2_ATTRIB_FORMAT_FLOAT_32_32);
    WHBGfxInitFetchShader(&sImageShader);

    sImageVertexBuffer = (float*) memalign(GX2_VERTEX_BUFFER_ALIGNMENT, IMAGE_VERTEX_FLOATS * sizeof(float));

    sImageShaderLoaded = true;
}

void Image_Deinit(void)
{
    if (!sImageShaderLoaded) {
        return;
    }

    WHBGfxFreeShaderGroup(&sImageShader);

    if (sImageVertexBuffer) {
        free(sImageVertexBuffer);
        sImageVertexBuffer = NULL;
    }

    sImageShaderLoaded = false;
}

bool Image_Load(Image* img, const char* path)
{
    memset(img, 0, sizeof(*img));

    FILE* f = fopen(path, "rb");
    if (!f) {
        return false;
    }

    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (size <= 0) {
        fclose(f);
        return false;
    }

    uint8_t* fileData = (uint8_t*) malloc((size_t) size);
    if (!fileData) {
        fclose(f);
        return false;
    }

    size_t readBytes = fread(fileData, 1, (size_t) size, f);
    fclose(f);
    if (readBytes != (size_t) size) {
        free(fileData);
        return false;
    }

    int width, height, sourceChannels;
    // Force 4 channels (RGBA) regardless of the source PNG's actual
    // channel count, so the upload path below can always assume RGBA8.
    uint8_t* pixels = stbi_load_from_memory(fileData, (int) size, &width, &height, &sourceChannels, 4);
    free(fileData);

    if (!pixels) {
        return false;
    }

    img->texture.surface.dim = GX2_SURFACE_DIM_TEXTURE_2D;
    img->texture.surface.use = GX2_SURFACE_USE_TEXTURE;
    img->texture.surface.format = GX2_SURFACE_FORMAT_UNORM_R8_G8_B8_A8;
    img->texture.surface.tileMode = GX2_TILE_MODE_LINEAR_ALIGNED;
    img->texture.surface.depth = 1;
    img->texture.surface.width = (uint32_t) width;
    img->texture.surface.height = (uint32_t) height;
    img->texture.surface.mipLevels = 1;
    img->texture.viewNumSlices = 1;
    img->texture.viewNumMips = 1;
    img->texture.compMap = GX2_COMP_MAP(GX2_SQ_SEL_R, GX2_SQ_SEL_G, GX2_SQ_SEL_B, GX2_SQ_SEL_A);

    if (!GX2RCreateSurface(&img->texture.surface,
            GX2R_RESOURCE_BIND_TEXTURE | GX2R_RESOURCE_USAGE_CPU_WRITE | GX2R_RESOURCE_USAGE_GPU_READ)) {
        stbi_image_free(pixels);
        return false;
    }
    GX2InitTextureRegs(&img->texture);

    uint8_t* dst = (uint8_t*) GX2RLockSurfaceEx(&img->texture.surface, 0, GX2R_RESOURCE_BIND_NONE);
    if (!dst) {
        GX2RDestroySurfaceEx(&img->texture.surface, GX2R_RESOURCE_BIND_NONE);
        stbi_image_free(pixels);
        return false;
    }

    // Copy row by row: the GX2R-allocated surface's pitch (bytes per row)
    // can be padded wider than the source image's actual width, so a
    // single flat memcpy of the whole buffer would corrupt every row
    // after the first on any image whose width isn't already aligned to
    // the GPU's tiling requirements.
    uint32_t pitch = img->texture.surface.pitch;
    for (int y = 0; y < height; y++) {
        memcpy(dst + (size_t) y * pitch * 4, pixels + (size_t) y * width * 4, (size_t) width * 4);
    }

    GX2RUnlockSurfaceEx(&img->texture.surface, 0, GX2R_RESOURCE_BIND_NONE);
    stbi_image_free(pixels);

    GX2InitSampler(&img->sampler, GX2_TEX_CLAMP_MODE_CLAMP, GX2_TEX_MIP_FILTER_MODE_LINEAR);

    img->loaded = true;
    return true;
}

void Image_Free(Image* img)
{
    if (!img->loaded) {
        return;
    }

    GX2RDestroySurfaceEx(&img->texture.surface, GX2R_RESOURCE_BIND_NONE);
    img->loaded = false;
}

void Image_Draw(const Image* img, float x, float y, float w, float h)
{
    if (!img->loaded || !sImageShaderLoaded || !sImageVertexBuffer) {
        return;
    }

    // Convert from the 1920x1080 virtual canvas (same space Font_Print
    // uses) into GX2 clip-space NDC (-1..1, Y up, origin center).
    float x0 = (x / FONT_BUFFER_WIDTH) * 2.0f - 1.0f;
    float x1 = ((x + w) / FONT_BUFFER_WIDTH) * 2.0f - 1.0f;
    float y0 = 1.0f - (y / FONT_BUFFER_HEIGHT) * 2.0f;
    float y1 = 1.0f - ((y + h) / FONT_BUFFER_HEIGHT) * 2.0f;

    int i = 0;
    sImageVertexBuffer[i++] = x0; sImageVertexBuffer[i++] = y1; sImageVertexBuffer[i++] = 0.0f; sImageVertexBuffer[i++] = 1.0f;
    sImageVertexBuffer[i++] = x1; sImageVertexBuffer[i++] = y1; sImageVertexBuffer[i++] = 1.0f; sImageVertexBuffer[i++] = 1.0f;
    sImageVertexBuffer[i++] = x1; sImageVertexBuffer[i++] = y0; sImageVertexBuffer[i++] = 1.0f; sImageVertexBuffer[i++] = 0.0f;
    sImageVertexBuffer[i++] = x0; sImageVertexBuffer[i++] = y0; sImageVertexBuffer[i++] = 0.0f; sImageVertexBuffer[i++] = 0.0f;

    GX2Invalidate(GX2_INVALIDATE_MODE_CPU_ATTRIBUTE_BUFFER, sImageVertexBuffer, IMAGE_VERTEX_FLOATS * sizeof(float));

    GX2SetFetchShader(&sImageShader.fetchShader);
    GX2SetVertexShader(sImageShader.vertexShader);
    GX2SetPixelShader(sImageShader.pixelShader);

    GX2SetPixelTexture((GX2Texture*) &img->texture, 0);
    GX2SetPixelSampler(&img->sampler, 0);

    GX2SetAttribBuffer(0, IMAGE_VERTEX_FLOATS * sizeof(float), 4 * sizeof(float), sImageVertexBuffer);
    GX2DrawEx(GX2_PRIMITIVE_MODE_QUADS, 4, 0, 1);
}
