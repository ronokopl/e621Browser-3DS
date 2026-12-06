#pragma once
#include <3ds.h>
#include <citro2d.h>
#include <stdbool.h>

// A file being downloaded into memory. The downloader fills data[0..have) and sets done/failed;
// the player reads whatever has arrived. Both hold a reference.
typedef struct {
	u8 *data;
	size_t cap;               // full file size
	volatile size_t have;     // bytes downloaded so far
	volatile bool done, failed;
	volatile int refs;
} VStream;

VStream *vstream_new(size_t size);       // refs = 1
void vstream_retain(VStream *s);
void vstream_release(VStream *s);        // frees at 0; safe with NULL

typedef struct Video Video;

bool video_hw_available(void);     // New 3DS (has the MVD H.264 decoder)
void video_audio_init(void);       // ndspInit once at startup (needs sdmc:/3ds/dspfirm.cdc)
void video_audio_exit(void);

// Starts playing a stream as soon as enough of it has arrived (takes a reference).
Video *video_open(VStream *s);
// Call once per frame after C3D_FrameBegin: parses the header, buffers, decodes due frames.
void video_update(Video *v);
void video_draw(Video *v, float x, float y, float w, float h);
bool video_has_frame(const Video *v);
void video_toggle_pause(Video *v);
bool video_paused(const Video *v);
bool video_buffering(const Video *v);    // waiting for more of the file
bool video_failed(const Video *v);       // unplayable; video_status says why
float video_position(const Video *v);
float video_duration(const Video *v);
float video_buffered(const Video *v);    // 0..1 of the file downloaded
const char *video_status(const Video *v); // "" when fine, else a short note (e.g. no sound)
void video_close(Video *v);               // safe with NULL

extern bool video_test_pattern;           // self-test: draw a known pattern when no frame decodes
extern bool video_skip_mvd;               // self-test in emulators whose MVD stub never replies
extern void (*video_log)(const char *msg); // optional diagnostics sink
extern const char *video_log_path;         // step log of the last video, kept on the SD card (overwritten each time)
