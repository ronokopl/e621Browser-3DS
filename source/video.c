// Video playback: H.264 through the New 3DS hardware decoder (MVD), AAC through the Helix
// decoder on a background thread feeding NDSP. Plays while the file is still downloading:
// the MP4 index comes first, then samples are decoded as soon as their bytes have arrived.
// MVD writes RGB565 frames into a linear buffer; they are copied to the texture's row stride
// and a GPU display transfer tiles them into a texture that citro2d draws.
#include "video.h"
#include "mp4.h"
#include "helix/aacdec.h"
#include <malloc.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>

#define INBUF_SIZE (1 << 20)
#define CH 0
#define NBUF 6
#define BUF_FRAMES 4096      // stereo frames per wave buffer
#define AAC_MAX_FRAMES 2048  // per channel per AAC frame (with SBR)
#define AHEAD 2.5            // seconds that must be downloaded before playing

bool video_test_pattern;
bool video_skip_mvd;
void (*video_log)(const char *msg);
static bool ndsp_ok;
static bool mvd_broken; // the decoder hung once: leave it alone until the app restarts

const char *video_log_path;
static u64 log_t0;

// Step-by-step log of the current video (overwritten each time one opens), written line by line
// so that whatever the last line says survives a console freeze. Read it over FTP to see where
// playback stopped.
static void dlog(const char *fmt, ...)
{
	char m[200];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(m, sizeof m, fmt, ap);
	va_end(ap);
	if (video_log) video_log(m);
	if (!video_log_path) return;
	FILE *f = fopen(video_log_path, "a");
	if (!f) return;
	fprintf(f, "%6llu ms  %s\n", (unsigned long long)(osGetTime() - log_t0), m);
	fclose(f);
}

static void logf_(const char *fmt, unsigned a, unsigned b) { dlog(fmt, a, b); }

// ---------------------------------------------------------------- stream
VStream *vstream_new(size_t size)
{
	VStream *s = calloc(1, sizeof *s);
	if (!s) return NULL;
	s->data = malloc(size ? size : 1);
	if (!s->data) { free(s); return NULL; }
	s->cap = size;
	s->refs = 1;
	return s;
}

void vstream_retain(VStream *s) { if (s) __atomic_add_fetch(&s->refs, 1, __ATOMIC_SEQ_CST); }

void vstream_release(VStream *s)
{
	if (s && __atomic_sub_fetch(&s->refs, 1, __ATOMIC_SEQ_CST) == 0) {
		free(s->data);
		free(s);
	}
}

static bool avail(const VStream *s, u32 off, u32 size) { return (u64)off + size <= s->have; }

// ---------------------------------------------------------------- player
enum { V_HEADER, V_BUFFER, V_PLAY, V_FAIL };

struct Video {
	VStream *s;
	Mp4 m;
	bool parsed;
	int state;
	char status[96];

	// video
	bool mvd_ok;
	u8 *inbuf;
	u16 *outbuf, *texbuf;       // MVD output (linear) / tiled staging copy for the texture
	int aw, ah, texw, texh;
	int dw, dh, scale;          // shown size (decoded size / scale; big videos are halved)
	C3D_Tex tex;
	Tex3DS_SubTexture sub;
	C2D_Image img;
	bool tex_ok, have_frame;
	MVDSTD_Config cfg;
	u32 vnext;
	bool need_params, first;
	volatile bool mvd_dead;
	// decoder thread: every MVD call happens there, so a hung decoder can't freeze the app
	Thread dt;
	volatile bool d_quit, d_restart, frame_ready, d_started;
	volatile double target;     // play position (s) the decoder should catch up to
	bool uploaded_once;
	int errors, frames;
	Result last_err;

	// clock (ms): position = now - start while playing
	u64 start, frozen;
	bool paused;

	// audio
	bool audio_ok;
	HAACDecoder dec;
	s16 *pcm;
	ndspWaveBuf wb[NBUF];
	Thread at;
	volatile bool a_quit, a_restart, a_hold;
	volatile u32 anext;
};

bool video_hw_available(void)
{
	bool n3ds = false;
	APT_CheckNew3DS(&n3ds);
	return n3ds;
}

void video_audio_init(void)
{
	ndsp_ok = R_SUCCEEDED(ndspInit());
}

void video_audio_exit(void)
{
	if (ndsp_ok) ndspExit();
	ndsp_ok = false;
}

static int pow2(int v) { int p = 64; while (p < v) p <<= 1; return p; }
static u64 now_ms(void) { return osGetTime(); }

// ---------------------------------------------------------------- audio
static int decode_into(Video *v, s16 *out, int cap_frames)
{
	int frames = 0;
	while (v->anext < v->m.a.n && frames + AAC_MAX_FRAMES <= cap_frames) {
		u32 i = v->anext;
		if (!avail(v->s, v->m.a.off[i], v->m.a.size[i])) break; // not downloaded yet
		v->anext++;
		unsigned char *in = v->s->data + v->m.a.off[i];
		int left = v->m.a.size[i];
		s16 tmp[AAC_MAX_FRAMES * 2];
		if (AACDecode(v->dec, &in, &left, tmp) != 0) continue;
		AACFrameInfo fi;
		AACGetLastFrameInfo(v->dec, &fi);
		int per_ch = fi.nChans ? fi.outputSamps / fi.nChans : 0;
		if (per_ch <= 0 || per_ch > AAC_MAX_FRAMES) continue;
		s16 *o = out + frames * 2;
		if (fi.nChans == 1) for (int k = 0; k < per_ch; k++) o[k * 2] = o[k * 2 + 1] = tmp[k];
		else memcpy(o, tmp, per_ch * 4);
		if (fi.sampRateOut && frames == 0 && i < 2) ndspChnSetRate(CH, fi.sampRateOut);
		frames += per_ch;
	}
	return frames;
}

static void audio_thread(void *arg)
{
	Video *v = arg;
	while (!v->a_quit) {
		if (v->a_restart) {
			ndspChnWaveBufClear(CH);
			AACFlushCodec(v->dec);
			v->anext = 0;
			for (int i = 0; i < NBUF; i++) v->wb[i].status = NDSP_WBUF_DONE;
			v->a_restart = false;
		}
		if (v->a_hold) { svcSleepThread(10 * 1000 * 1000); continue; }
		bool did = false;
		for (int i = 0; i < NBUF && !v->a_restart; i++) {
			ndspWaveBuf *w = &v->wb[i];
			if (w->status == NDSP_WBUF_QUEUED || w->status == NDSP_WBUF_PLAYING) continue;
			int frames = decode_into(v, w->data_pcm16, BUF_FRAMES);
			if (!frames) break;
			w->nsamples = frames;
			DSP_FlushDataCache(w->data_pcm16, frames * 4);
			ndspChnWaveBufAdd(CH, w);
			did = true;
		}
		svcSleepThread((did ? 2 : 8) * 1000 * 1000);
	}
}

static bool audio_start(Video *v)
{
	if (!v->m.has_audio) return false;
	if (!ndsp_ok) { snprintf(v->status, sizeof v->status, "No sound: dump DSP firmware with DSP1"); return false; }
	if (v->m.a_chans > 2 || v->m.a_rate <= 0) { snprintf(v->status, sizeof v->status, "Unsupported sound format"); return false; }
	v->dec = AACInitDecoder();
	if (!v->dec) return false;
	AACFrameInfo fi;
	memset(&fi, 0, sizeof fi);
	fi.nChans = v->m.a_chans ? v->m.a_chans : 2;
	fi.sampRateCore = v->m.a_rate;
	fi.profile = AAC_PROFILE_LC;
	if (AACSetRawBlockParams(v->dec, 0, &fi) != 0) { snprintf(v->status, sizeof v->status, "Unsupported AAC audio"); return false; }
	v->pcm = linearAlloc(NBUF * BUF_FRAMES * 4);
	if (!v->pcm) return false;
	ndspChnReset(CH);
	ndspChnSetInterp(CH, NDSP_INTERP_LINEAR);
	ndspChnSetRate(CH, v->m.a_rate);
	ndspChnSetFormat(CH, NDSP_FORMAT_STEREO_PCM16);
	float mix[12] = { 1.0f, 1.0f };
	ndspChnSetMix(CH, mix);
	ndspChnSetPaused(CH, true); // starts when buffering is done
	memset(v->wb, 0, sizeof v->wb);
	for (int i = 0; i < NBUF; i++) {
		v->wb[i].data_pcm16 = v->pcm + i * BUF_FRAMES * 2;
		v->wb[i].status = NDSP_WBUF_DONE;
	}
	s32 prio = 0x30;
	svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
	v->at = threadCreate(audio_thread, v, 32 * 1024, prio - 1 < 0x18 ? 0x18 : prio - 1, -2, false);
	return v->at != NULL;
}

// ---------------------------------------------------------------- video
// One parameter set (SPS or PPS) per call, with a 00 00 01 start code.
static Result mvd_feed(Video *v, const u8 *nal, u32 len)
{
	if (len + 3 > INBUF_SIZE) return -1;
	v->inbuf[0] = 0; v->inbuf[1] = 0; v->inbuf[2] = 1;
	memcpy(v->inbuf + 3, nal, len);
	GSPGPU_FlushDataCache(v->inbuf, len + 3);
	return mvdstdProcessVideoFrame(v->inbuf, len + 3, 0, NULL);
}

static void feed_params(Video *v)
{
	for (int i = 0; i < v->m.nsps; i++) {
		dlog("dec: SPS %d (%d bytes) -> MVD", i, v->m.sps_len[i]);
		Result r = mvd_feed(v, v->m.sps[i], v->m.sps_len[i]);
		logf_("mvd sps -> 0x%08x (%u)", (unsigned)r, i);
	}
	for (int i = 0; i < v->m.npps; i++) {
		dlog("dec: PPS %d (%d bytes) -> MVD", i, v->m.pps_len[i]);
		Result r = mvd_feed(v, v->m.pps[i], v->m.pps_len[i]);
		logf_("mvd pps -> 0x%08x (%u)", (unsigned)r, i);
	}
	v->need_params = false;
	v->first = true;
}

// Asks MVD to write the decoded frame out, but never waits forever: libctru's own wait loop
// spins without a limit, which locks up the whole console if the decoder stays busy.
static Result render_frame(Video *v)
{
	Result r = mvdstdRenderVideoFrame(&v->cfg, false);
	for (int i = 0; r == MVD_STATUS_BUSY && i < 200; i++) {
		svcSleepThread(250 * 1000);
		r = mvdstdRenderVideoFrame(&v->cfg, false);
	}
	return r;
}

// A whole sample (one picture) goes to MVD in one call: every NAL unit with a 00 00 01 start
// code, back to back. Feeding NAL units one call at a time confuses the decoder's frame
// counter. Only a FRAMEREADY reply means there is a picture to render.
static bool decode_sample(Video *v, u32 idx)
{
	const u8 *p = v->s->data + v->m.v.off[idx];
	u32 left = v->m.v.size[idx];
	int nl = v->m.nal_len;
	u32 len = 0;
	while (left > (u32)nl) {
		u32 n = 0;
		for (int k = 0; k < nl; k++) n = n << 8 | p[k];
		p += nl; left -= nl;
		if (n > left || !n) break;
		if (len + 3 + n > INBUF_SIZE) break;
		v->inbuf[len] = 0; v->inbuf[len + 1] = 0; v->inbuf[len + 2] = 1;
		memcpy(v->inbuf + len + 3, p, n);
		len += 3 + n;
		p += n; left -= n;
	}
	if (!len) return false;
	GSPGPU_FlushDataCache(v->inbuf, len);
	bool talk = idx < 6 || (idx % 300) == 0;
	if (talk) dlog("dec: sample %u (%u bytes) -> MVD", idx, len);
	Result r = mvdstdProcessVideoFrame(v->inbuf, len, 0, NULL);
	if (talk) dlog("dec: sample %u <- 0x%08lX", idx, (unsigned long)r);
	if (v->first) { // the decoder wants the first picture twice (same as ThirdTube)
		r = mvdstdProcessVideoFrame(v->inbuf, len, 0, NULL);
		v->first = false;
	}
	if (!MVD_CHECKNALUPROC_SUCCESS(r)) {
		v->last_err = r;
		if (v->errors++ < 8) logf_("mvd frame err 0x%08x (sample %u)", (unsigned)r, idx);
		if (v->errors > 60 && !v->frames) {
			// it never worked: stop using the decoder rather than keep hammering it
			v->mvd_dead = true;
			snprintf(v->status, sizeof v->status, "Video decoder error (0x%08lX)", (unsigned long)r);
		}
		return false;
	}
	if (r != MVD_STATUS_FRAMEREADY) return false;
	if (talk) dlog("dec: render sample %u", idx);
	Result rr = render_frame(v);
	if (talk) dlog("dec: render <- 0x%08lX", (unsigned long)rr);
	if (rr == MVD_STATUS_OK) return true;
	v->last_err = rr;
	if (v->errors++ < 8) logf_("mvd render err 0x%08x (%u)", (unsigned)rr, 0);
	if (rr == MVD_STATUS_BUSY) {
		v->mvd_dead = true;
		snprintf(v->status, sizeof v->status, "Video decoder stopped responding");
	}
	return false;
}

// MVD output (aw-pixel rows, linear) -> staging buffer in the texture's 8x8-tiled layout
// (same layout the GIF player uses). Done on the decoder thread; the main thread only memcpys
// the result into the texture, so no GPU transfer is needed.
static void stage_frame(Video *v, const u16 *src_frame)
{
	for (int y = 0; y < v->dh; y++) {
		const u16 *row = src_frame + (size_t)y * v->scale * v->aw;
		u32 tile_row = (y >> 3) * (v->texw >> 3);
		u32 ym = ((y & 1) << 1) | ((y & 2) << 2) | ((y & 4) << 3);
		for (int x = 0; x < v->dw; x++) {
			u32 m = (x & 1) | ((x & 2) << 1) | ((x & 4) << 2) | ym;
			v->texbuf[((tile_row + (x >> 3)) << 6) + m] = row[x * v->scale];
		}
	}
}

static void upload_frame(Video *v)
{
	if (!v->uploaded_once) dlog("main: first frame to texture");
	memcpy(v->tex.data, v->texbuf, (size_t)v->texw * v->texh * 2);
	GSPGPU_FlushDataCache(v->tex.data, v->tex.size);
	v->have_frame = true;
	if (!v->uploaded_once) dlog("main: first frame shown");
	v->uploaded_once = true;
}

static void draw_pattern(Video *v)
{
	// top half red, bottom half blue, green bar on the left, white square top-left
	u16 *pat = malloc((size_t)v->aw * v->ah * 2);
	if (!pat) return;
	for (int y = 0; y < v->ah; y++)
		for (int x = 0; x < v->aw; x++) {
			int iy = y / v->scale, ix = x / v->scale;
			u16 c = iy < v->dh / 2 ? 0xF800 : 0x001F;
			if (ix < v->dw / 8) c = 0x07E0;
			if (ix < v->dw / 8 && iy < v->dh / 8) c = 0xFFFF;
			pat[(size_t)y * v->aw + x] = c;
		}
	stage_frame(v, pat);
	free(pat);
	upload_frame(v);
}

static void fail(Video *v, const char *msg)
{
	snprintf(v->status, sizeof v->status, "%s", msg);
	v->state = V_FAIL;
	dlog("fail: %s", msg);
}

static void decoder_thread(void *arg)
{
	Video *v = arg;
	dlog("dec: thread running");
	Result r = -1;
	// bigger videos need a bigger work buffer: take the largest that fits (as ThirdTube does)
	for (int mb = 15; mb >= 5 && !v->d_quit; mb--) {
		dlog("dec: mvdstdInit with %d MB (linear free %u KB)", mb, (unsigned)(linearSpaceFree() >> 10));
		r = mvdstdInit(MVDMODE_VIDEOPROCESSING, MVD_INPUT_H264, MVD_OUTPUT_BGR565, mb * 1000000, NULL);
		dlog("dec: mvdstdInit -> 0x%08lX", (unsigned long)r);
		if (R_SUCCEEDED(r)) break;
	}
	if (R_FAILED(r)) {
		snprintf(v->status, sizeof v->status, "Video decoder unavailable (0x%08lX)", (unsigned long)r);
		return;
	}
	v->mvd_ok = true;
	// output frames at the coded (16-aligned) size; stage_frame crops them
	mvdstdGenerateDefaultConfig(&v->cfg, v->aw, v->ah, v->aw, v->ah, NULL, (u32 *)v->outbuf, (u32 *)v->outbuf);
	v->need_params = true;
	while (!v->d_quit) {
		if (v->d_restart) { v->vnext = 0; v->need_params = true; v->d_restart = false; }
		if (v->mvd_dead) { svcSleepThread(20 * 1000 * 1000); continue; }
		if (v->need_params) feed_params(v);
		bool did = false, got = false;
		int budget = 4;
		double t = v->target;
		while (!v->d_quit && v->vnext < v->m.v.n && budget-- > 0 &&
		       (double)v->m.v.dts[v->vnext] / v->m.v.timescale <= t &&
		       avail(v->s, v->m.v.off[v->vnext], v->m.v.size[v->vnext])) {
			if (decode_sample(v, v->vnext)) { got = true; v->frames++; }
			v->vnext++;
			did = true;
		}
		if (got && !v->frame_ready) {
			GSPGPU_InvalidateDataCache(v->outbuf, v->aw * v->ah * 2);
			stage_frame(v, v->outbuf);
			__sync_synchronize();
			v->frame_ready = true;
			if (v->frames <= 1) dlog("dec: first picture staged");
		}
		svcSleepThread((did ? 1 : 5) * 1000 * 1000);
	}
	if (!v->mvd_dead) {
		dlog("dec: mvdstdExit");
		mvdstdExit();
		dlog("dec: mvdstdExit done");
	}
}

// Header has arrived: set up the decoder and sound.
static void setup(Video *v)
{
	char err[96];
	if (!mp4_parse(v->s->data, v->s->cap, &v->m, err, sizeof err)) { fail(v, err); return; }
	v->parsed = true;
	logf_("mp4 %ux%u", v->m.width, v->m.height);
	logf_("mp4 vsamples=%u asamples=%u", v->m.v.n, v->m.a.n);
	logf_("mp4 audio obj=%u rate=%u", v->m.a_object, v->m.a_rate);
	dlog("mp4 nal_len=%d sps=%d pps=%d", v->m.nal_len, v->m.nsps, v->m.npps);
	if (v->m.width <= 0 || v->m.height <= 0 || v->m.width > 2048 || v->m.height > 2048) {
		snprintf(err, sizeof err, "Video too large (%dx%d)", v->m.width, v->m.height);
		fail(v, err);
		return;
	}
	v->aw = (v->m.width + 15) & ~15;
	v->ah = (v->m.height + 15) & ~15;
	v->scale = v->m.width > 1024 || v->m.height > 1024 ? 2 : 1;
	v->dw = v->m.width / v->scale;
	v->dh = v->m.height / v->scale;
	v->texw = pow2(v->dw);
	v->texh = pow2(v->dh);
	v->inbuf = linearMemAlign(INBUF_SIZE, 0x40);
	v->outbuf = linearMemAlign(v->aw * v->ah * 2, 0x40);
	v->texbuf = calloc((size_t)v->texw * v->texh, 2);
	if (!v->inbuf || !v->outbuf || !v->texbuf || !C3D_TexInit(&v->tex, v->texw, v->texh, GPU_RGB565)) {
		fail(v, "Out of memory for video");
		return;
	}
	v->tex_ok = true;
	memset(v->tex.data, 0, v->tex.size);
	C3D_TexSetFilter(&v->tex, GPU_LINEAR, GPU_LINEAR);
	C3D_TexSetWrap(&v->tex, GPU_CLAMP_TO_EDGE, GPU_CLAMP_TO_EDGE);
	v->sub = (Tex3DS_SubTexture){ v->dw, v->dh, 0.0f, 1.0f,
	                              (float)v->dw / v->texw, 1.0f - (float)v->dh / v->texh };
	v->img.tex = &v->tex;
	v->img.subtex = &v->sub;
	dlog("buffers ok: coded %dx%d, texture %dx%d, linear free %u KB", v->aw, v->ah, v->texw, v->texh, (unsigned)(linearSpaceFree() >> 10));

	if (video_skip_mvd || mvd_broken) {
		snprintf(v->status, sizeof v->status, mvd_broken ? "Video decoder crashed earlier - restart the app" : "Video decoder unavailable (0xFFFFFFFF)");
	} else {
		s32 prio = 0x30;
		svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
		// on the New 3DS's spare core, so even a decoder stuck in a busy loop can't starve the UI
		v->dt = threadCreate(decoder_thread, v, 64 * 1024, prio, 2, false);
		if (!v->dt) v->dt = threadCreate(decoder_thread, v, 64 * 1024, prio + 1, -2, false);
		dlog("decoder thread %s", v->dt ? "started" : "FAILED");
		if (!v->dt) snprintf(v->status, sizeof v->status, "Can't start the video decoder");
	}
	dlog("audio start");
	v->audio_ok = audio_start(v);
	dlog("audio %s", v->audio_ok ? "ok" : "off");
	v->state = V_BUFFER;
	logf_("header parsed at %u KB, duration %u s", (unsigned)(v->s->have >> 10), (unsigned)v->m.duration);
}

// Last sample (index) with time <= t, or -1.
static int sample_at(const Mp4Track *t, double sec)
{
	u64 lim = (u64)(sec * t->timescale);
	int lo = 0, hi = (int)t->n - 1, r = -1;
	while (lo <= hi) {
		int mid = (lo + hi) / 2;
		if (t->dts[mid] <= lim) { r = mid; lo = mid + 1; } else hi = mid - 1;
	}
	return r;
}

// True when everything up to time sec (video and sound) has been downloaded.
static bool ready_until(Video *v, double sec)
{
	if (v->s->done) return true;
	if (sec > v->m.duration) sec = v->m.duration;
	int i = sample_at(&v->m.v, sec);
	if (i >= 0 && !avail(v->s, v->m.v.off[i], v->m.v.size[i])) return false;
	if (v->m.has_audio) {
		int k = sample_at(&v->m.a, sec);
		if (k >= 0 && !avail(v->s, v->m.a.off[k], v->m.a.size[k])) return false;
	}
	return true;
}

Video *video_open(VStream *s)
{
	Video *v = calloc(1, sizeof *v);
	if (!v) return NULL;
	vstream_retain(s);
	v->s = s;
	log_t0 = osGetTime();
	if (video_log_path) { FILE *f = fopen(video_log_path, "w"); if (f) fclose(f); }
	dlog("open: %u KB stream", (unsigned)(s->cap >> 10));
	v->state = V_HEADER;
	v->a_hold = true;
	return v;
}

static double clock_pos(const Video *v)
{
	if (v->state != V_PLAY || v->paused) return v->frozen / 1000.0;
	return (now_ms() - v->start) / 1000.0;
}

static void hold(Video *v)
{
	v->frozen = (u64)(clock_pos(v) * 1000);
	v->a_hold = true;
	if (v->audio_ok) ndspChnSetPaused(CH, true);
}

static void resume(Video *v)
{
	v->start = now_ms() - v->frozen;
	v->a_hold = false;
	if (v->audio_ok) ndspChnSetPaused(CH, false);
}

void video_update(Video *v)
{
	if (!v) return;
	if (v->s->failed && v->state != V_PLAY && !v->s->done) { if (v->state != V_FAIL) fail(v, "Video download failed"); return; }
	if (v->state == V_HEADER) {
		size_t need = mp4_header_need(v->s->data, v->s->have);
		if (need == MP4_NEED_ALL ? v->s->done : (need && v->s->have >= need)) setup(v);
		if (v->state == V_HEADER) return;
	}
	if (v->state == V_FAIL) return;
	if (v->state == V_BUFFER) {
		if (v->paused || !ready_until(v, v->frozen / 1000.0 + AHEAD)) return;
		v->state = V_PLAY;
		logf_("play: have %u KB of %u KB", (unsigned)(v->s->have >> 10), (unsigned)(v->s->cap >> 10));
		resume(v);
	}
	if (v->paused) return;
	double t = clock_pos(v);
	v->target = t;
	if (v->dt) {
		if (!v->s->done && !ready_until(v, t)) {
			// ran out of downloaded video: wait for more
			hold(v);
			v->state = V_BUFFER;
			logf_("buffering at %u s (have %u KB)", (unsigned)t, (unsigned)(v->s->have >> 10));
			return;
		}
		if (v->frame_ready) {
			__sync_synchronize();
			upload_frame(v);
			v->frame_ready = false;
		}
		if (!v->frames && t > 3.0 && !v->status[0] && !v->mvd_dead)
			snprintf(v->status, sizeof v->status, v->mvd_ok ? "Decoder gives no picture (0x%08lX)" : "Starting the video decoder...", (unsigned long)v->last_err);
		if (v->frames && (!strncmp(v->status, "Decoder gives", 13) || !strncmp(v->status, "Starting", 8))) v->status[0] = 0;
	}
	if (video_test_pattern && !v->have_frame && t > 1.0) draw_pattern(v);
	// loop at the end
	if (v->state == V_PLAY && t >= v->m.duration + 0.2 && (v->vnext >= v->m.v.n || !v->mvd_ok)) {
		v->d_restart = true;
		v->start = now_ms();
		if (v->audio_ok) v->a_restart = true;
	}
}

void video_draw(Video *v, float x, float y, float w, float h)
{
	if (!v || !v->have_frame) return;
	float s = w / v->dw;
	if (h / v->dh < s) s = h / v->dh;
	float dw = v->dw * s, dh = v->dh * s;
	C2D_DrawImageAt(v->img, x + (w - dw) / 2, y + (h - dh) / 2, 0.5f, NULL, s, s);
}

bool video_has_frame(const Video *v) { return v && v->have_frame; }

void video_toggle_pause(Video *v)
{
	if (!v || v->state == V_FAIL) return;
	if (!v->paused) {
		if (v->state == V_PLAY) hold(v);
		v->paused = true;
	} else {
		v->paused = false;
		if (v->state == V_PLAY) resume(v);
	}
}

bool video_paused(const Video *v) { return v && v->paused; }
bool video_buffering(const Video *v) { return v && (v->state == V_HEADER || v->state == V_BUFFER); }
bool video_failed(const Video *v) { return v && v->state == V_FAIL; }

float video_position(const Video *v)
{
	if (!v || !v->parsed) return 0;
	float s = clock_pos(v);
	return s > v->m.duration ? v->m.duration : s;
}

float video_duration(const Video *v) { return v && v->parsed ? v->m.duration : 0; }

float video_buffered(const Video *v)
{
	if (!v || !v->s->cap) return 0;
	return v->s->done ? 1.0f : (float)v->s->have / v->s->cap;
}

const char *video_status(const Video *v) { return v ? v->status : ""; }

void video_close(Video *v)
{
	if (!v) return;
	dlog("close");
	if (v->at) {
		v->a_quit = true;
		threadJoin(v->at, U64_MAX);
		threadFree(v->at);
		ndspChnWaveBufClear(CH);
		ndspChnSetPaused(CH, false);
	}
	if (v->dec) AACFreeDecoder(v->dec);
	if (v->pcm) linearFree(v->pcm);
	v->dec = NULL; v->pcm = NULL; v->at = NULL;
	bool stuck = false;
	if (v->dt) {
		v->d_quit = true;
		if (R_FAILED(threadJoin(v->dt, 2000ULL * 1000 * 1000))) {
			// the decoder is stuck inside a system call: leave it (and everything it might touch)
			// alone rather than freeze waiting for it
			dlog("decoder thread stuck - leaving it");
			stuck = true;
		} else threadFree(v->dt);
	}
	if (v->mvd_dead || stuck) mvd_broken = true;
	if (v->tex_ok) C3D_TexDelete(&v->tex);
	if (stuck) return;
	if (v->inbuf) linearFree(v->inbuf);
	if (v->outbuf) linearFree(v->outbuf);
	free(v->texbuf);
	mp4_free(&v->m);
	vstream_release(v->s);
	free(v);
	dlog("closed");
}
