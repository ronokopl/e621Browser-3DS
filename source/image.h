#pragma once
#include <3ds.h>
#include <stdbool.h>
#include <stddef.h>

// Pixels are u32 in the GPU's RGBA8 texel byte order (A, B, G, R in memory).
typedef struct { u32 *px; int w, h; } Pixels;

// Decodes JPEG or PNG; result is at most maxdim on each side.
bool img_decode(const u8 *data, size_t len, int maxdim, Pixels *out);
// Area-averaged copy that fits inside maxw x maxh (never upscales).
bool img_fit(const Pixels *src, int maxw, int maxh, Pixels *out);
void img_free(Pixels *p);
