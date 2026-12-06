#pragma once
#include <3ds.h>
#include <citro2d.h>
#include <stdbool.h>
#include <stddef.h>

typedef struct Gif Gif;

// Starts playing an animated GIF held in memory (takes ownership of data).
// Returns NULL with err filled if it can't be played.
Gif *gif_open(u8 *data, size_t len, char *err, size_t errlen);
// Call once per frame after C3D_FrameBegin: shows the next frame when it is due.
void gif_update(Gif *g);
void gif_draw(Gif *g, float x, float y, float w, float h);
bool gif_has_frame(const Gif *g);
int gif_frames(const Gif *g);   // frames found so far (1 = a still picture)
void gif_close(Gif *g);         // safe with NULL
