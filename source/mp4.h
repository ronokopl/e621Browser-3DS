#pragma once
#include <3ds.h>
#include <stdbool.h>
#include <stddef.h>

typedef struct {
	u32 n;            // samples
	u32 *off, *size;  // file offset / size of each sample
	u64 *dts;         // decode timestamp in timescale units
	u32 timescale;
} Mp4Track;

typedef struct {
	bool has_video, has_audio;
	Mp4Track v, a;
	int width, height;
	int nal_len;                 // bytes in each NAL length prefix (avcC)
	const u8 *sps[4], *pps[4];   // point into the file data
	u16 sps_len[4], pps_len[4];
	int nsps, npps;
	int a_object, a_rate, a_chans; // from the AudioSpecificConfig
	double duration;             // seconds
} Mp4;

// Parses an in-memory MP4 (moov anywhere). The Mp4 points into data; keep it alive.
bool mp4_parse(const u8 *data, size_t len, Mp4 *m, char *err, size_t errlen);
void mp4_free(Mp4 *m);

#define MP4_NEED_ALL ((size_t)-1)
// How many bytes from the start of a partly downloaded file hold the index (moov):
// 0 = can't tell yet, MP4_NEED_ALL = the index is at the end, so the whole file is needed.
size_t mp4_header_need(const u8 *data, size_t have);
