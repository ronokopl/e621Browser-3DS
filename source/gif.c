// Animated GIF player. A background thread decodes frames (LZW, transparency, disposal
// modes, interlacing) onto a full-size canvas, scales it to fit the top screen and tiles it
// into one of two staging buffers; the main thread copies a staged frame into the texture
// when it is due.
#include "gif.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_PIXELS (2500u * 1000u)
#define END_OF_GIF (-2)
#define BAD_GIF (-1)

typedef struct { u16 prefix[4096]; u8 suffix[4096], stack[4097]; } Lzw;

struct Gif {
	u8 *data;
	size_t len, pos, first;
	int w, h;
	u32 gct[256];
	bool has_gct;
	u32 *canvas, *saved;
	int pdisp, px, py, pw, ph;    // previous frame's disposal and rectangle
	Lzw lzw;

	int dw, dh, texw, texh;       // displayed size, texture size
	u32 *stage[2];
	volatile int ready[2];
	int delay[2];
	int widx, ridx;
	volatile int nframes;
	volatile bool still;          // single frame: decoded once
	volatile bool bad;

	C3D_Tex tex;
	Tex3DS_SubTexture sub;
	C2D_Image img;
	bool tex_ok, have_frame;
	u64 due;

	Thread th;
	volatile bool quit;
	LightEvent ev;
};

static u16 le16(const u8 *p) { return p[0] | p[1] << 8; }
static int pow2(int v) { int p = 8; while (p < v) p <<= 1; return p; }

// ---------------------------------------------------------------- LZW over sub-blocks
typedef struct {
	const u8 *d;
	size_t p, end;
	int left;        // bytes left in the current sub-block
	bool done;
	u32 bits;
	int nbits;
} Rd;

static int rd_byte(Rd *r)
{
	while (!r->left) {
		if (r->done || r->p >= r->end) { r->done = true; return -1; }
		r->left = r->d[r->p++];
		if (!r->left) { r->done = true; return -1; }
	}
	if (r->p >= r->end) { r->done = true; return -1; }
	r->left--;
	return r->d[r->p++];
}

static int rd_code(Rd *r, int size)
{
	while (r->nbits < size) {
		int b = rd_byte(r);
		if (b < 0) return -1;
		r->bits |= (u32)b << r->nbits;
		r->nbits += 8;
	}
	int c = r->bits & ((1u << size) - 1);
	r->bits >>= size;
	r->nbits -= size;
	return c;
}

// Skips what is left of the image data, up to and including the terminating empty sub-block.
static size_t rd_finish(Rd *r)
{
	if (r->done) return r->p;
	r->p += r->left;
	while (r->p < r->end) {
		int n = r->d[r->p++];
		if (!n) break;
		r->p += n;
	}
	return r->p > r->end ? r->end : r->p;
}

// Decodes one image's colour indexes in stream order.
static void lzw(Lzw *t, Rd *r, int min, int npix, u8 *out)
{
	u16 *prefix = t->prefix;
	u8 *suffix = t->suffix, *stack = t->stack;
	if (min < 2 || min > 8) return;
	int clear = 1 << min, eoi = clear + 1;
	int size = min + 1, next = eoi + 1, prev = -1, first = 0, i = 0;
	for (int c = 0; c < clear; c++) { prefix[c] = 0; suffix[c] = c; }
	while (i < npix) {
		int code = rd_code(r, size);
		if (code < 0 || code == eoi) break;
		if (code == clear) { size = min + 1; next = eoi + 1; prev = -1; continue; }
		if (prev < 0) {
			if (code >= clear) break;
			out[i++] = code;
			first = code;
			prev = code;
			continue;
		}
		int in = code, sp = 0;
		if (code >= next) {
			if (code > next) break;
			stack[sp++] = first;
			code = prev;
		}
		while (code >= clear && sp < 4096) { stack[sp++] = suffix[code]; code = prefix[code]; }
		first = code;
		stack[sp++] = first;
		while (sp && i < npix) out[i++] = stack[--sp];
		if (next < 4096) {
			prefix[next] = prev;
			suffix[next] = first;
			next++;
			if (next == (1 << size) && size < 12) size++;
		}
		prev = in;
	}
}

// ---------------------------------------------------------------- frames
static void read_palette(const u8 *p, int n, u32 *pal)
{
	for (int i = 0; i < n; i++)
		pal[i] = (u32)p[i * 3] << 24 | (u32)p[i * 3 + 1] << 16 | (u32)p[i * 3 + 2] << 8 | 0xff;
}

static void clear_rect(Gif *g, int x, int y, int w, int h)
{
	for (int yy = y; yy < y + h && yy < g->h; yy++)
		for (int xx = x; xx < x + w && xx < g->w; xx++)
			g->canvas[yy * g->w + xx] = 0;
}

// Draws the next frame onto the canvas. Returns its delay in ms, END_OF_GIF or BAD_GIF.
static int next_frame(Gif *g)
{
	const u8 *d = g->data;
	size_t end = g->len;
	int disp = 0, delay = 100, transp = -1;
	while (g->pos < end) {
		u8 b = d[g->pos++];
		if (b == 0x3B) return END_OF_GIF;
		if (b == 0x21) {
			if (g->pos >= end) return END_OF_GIF;
			u8 label = d[g->pos++];
			if (label == 0xF9 && g->pos + 5 < end && d[g->pos] >= 4) {
				u8 packed = d[g->pos + 1];
				disp = (packed >> 2) & 7;
				int cs = le16(d + g->pos + 2);
				delay = cs <= 1 ? 100 : cs * 10; // like browsers: 0/1 means 100 ms
				transp = (packed & 1) ? d[g->pos + 4] : -1;
			}
			while (g->pos < end) { // skip sub-blocks
				int n = d[g->pos++];
				if (!n) break;
				g->pos += n;
			}
			continue;
		}
		if (b != 0x2C) return g->nframes ? END_OF_GIF : BAD_GIF;
		if (g->pos + 9 > end) return END_OF_GIF;
		int x = le16(d + g->pos), y = le16(d + g->pos + 2), w = le16(d + g->pos + 4), h = le16(d + g->pos + 6);
		u8 packed = d[g->pos + 8];
		g->pos += 9;
		u32 lct[256];
		const u32 *pal = g->gct;
		if (packed & 0x80) {
			int n = 2 << (packed & 7);
			if (g->pos + n * 3 > end) return END_OF_GIF;
			read_palette(d + g->pos, n, lct);
			for (int i = n; i < 256; i++) lct[i] = 0;
			g->pos += n * 3;
			pal = lct;
		}
		if (g->pos >= end) return END_OF_GIF;
		int min = d[g->pos++];

		// previous frame's disposal
		if (g->pdisp == 2) clear_rect(g, g->px, g->py, g->pw, g->ph);
		else if (g->pdisp == 3 && g->saved) memcpy(g->canvas, g->saved, (size_t)g->w * g->h * 4);
		if (disp == 3) {
			if (!g->saved) g->saved = malloc((size_t)g->w * g->h * 4);
			if (g->saved) memcpy(g->saved, g->canvas, (size_t)g->w * g->h * 4);
		}

		size_t npix = (size_t)w * h;
		u8 *idx = npix && npix <= 4u * MAX_PIXELS ? malloc(npix) : NULL;
		Rd r = { d, g->pos, end, 0, false, 0, 0 };
		if (idx) {
			memset(idx, transp >= 0 ? transp : 0, npix);
			lzw(&g->lzw, &r, min, (int)npix, idx);
			bool interlaced = packed & 0x40;
			int pass_start[4] = { 0, 4, 2, 1 }, pass_step[4] = { 8, 8, 4, 2 };
			int pass = 0, row = 0;
			for (int line = 0; line < h; line++) {
				int yy;
				if (interlaced) {
					while (pass < 4 && pass_start[pass] + row * pass_step[pass] >= h) { pass++; row = 0; }
					if (pass >= 4) break;
					yy = pass_start[pass] + row * pass_step[pass];
					row++;
				} else {
					yy = line;
				}
				int cy = y + yy;
				if (cy < 0 || cy >= g->h) continue;
				const u8 *src = idx + (size_t)line * w;
				u32 *dst = g->canvas + (size_t)cy * g->w;
				for (int xx = 0; xx < w; xx++) {
					int cx = x + xx;
					if (cx >= g->w) break;
					if (src[xx] == transp) continue;
					dst[cx] = pal[src[xx]];
				}
			}
			free(idx);
		}
		g->pos = rd_finish(&r);
		g->pdisp = disp; g->px = x; g->py = y; g->pw = w; g->ph = h;
		return delay;
	}
	return END_OF_GIF;
}

// Scales the canvas into a staging buffer in the texture's tiled layout.
static void stage_frame(Gif *g, u32 *dst)
{
	memset(dst, 0, (size_t)g->texw * g->texh * 4);
	for (int y = 0; y < g->dh; y++) {
		const u32 *row = g->canvas + (size_t)(y * g->h / g->dh) * g->w;
		u32 tile_row = (y >> 3) * (g->texw >> 3);
		for (int x = 0; x < g->dw; x++) {
			u32 m = (x & 1) | ((y & 1) << 1) | ((x & 2) << 1) | ((y & 2) << 2) | ((x & 4) << 2) | ((y & 4) << 3);
			dst[((tile_row + (x >> 3)) << 6) + m] = row[x * g->w / g->dw];
		}
	}
}

static void rewind_gif(Gif *g)
{
	g->pos = g->first;
	g->pdisp = 0;
	memset(g->canvas, 0, (size_t)g->w * g->h * 4);
}

static void decode_thread(void *arg)
{
	Gif *g = arg;
	while (!g->quit) {
		int k = g->widx;
		if (g->ready[k] || g->still) { LightEvent_WaitTimeout(&g->ev, 100 * 1000 * 1000LL); continue; }
		int delay = next_frame(g);
		if (delay == BAD_GIF) { g->bad = true; break; }
		if (delay == END_OF_GIF) {
			if (g->nframes <= 1) { g->still = true; continue; }
			rewind_gif(g);
			continue;
		}
		if (g->nframes < 100000) g->nframes++;
		stage_frame(g, g->stage[k]);
		g->delay[k] = delay;
		__sync_synchronize();
		g->ready[k] = 1;
		g->widx = k ^ 1;
	}
}

Gif *gif_open(u8 *data, size_t len, char *err, size_t errlen)
{
	if (len < 13 || memcmp(data, "GIF8", 4)) { free(data); snprintf(err, errlen, "Not a GIF"); return NULL; }
	Gif *g = calloc(1, sizeof *g);
	if (!g) { free(data); snprintf(err, errlen, "Out of memory"); return NULL; }
	g->data = data;
	g->len = len;
	g->w = le16(data + 6);
	g->h = le16(data + 8);
	u8 packed = data[10];
	g->pos = 13;
	if (packed & 0x80) {
		int n = 2 << (packed & 7);
		if (13 + n * 3 > len) { snprintf(err, errlen, "Broken GIF"); gif_close(g); return NULL; }
		read_palette(data + 13, n, g->gct);
		g->pos += n * 3;
	}
	g->first = g->pos;
	if (g->w <= 0 || g->h <= 0 || (u32)g->w * g->h > MAX_PIXELS) {
		snprintf(err, errlen, "GIF too large to play (%dx%d)", g->w, g->h);
		gif_close(g);
		return NULL;
	}
	g->canvas = calloc((size_t)g->w * g->h, 4);
	// fit the top screen (the GPU scales it up when drawing small GIFs)
	float s = 1;
	if (g->w > 400 || g->h > 240) { s = 400.0f / g->w; if (240.0f / g->h < s) s = 240.0f / g->h; }
	g->dw = (int)(g->w * s + 0.5f); if (g->dw < 1) g->dw = 1;
	g->dh = (int)(g->h * s + 0.5f); if (g->dh < 1) g->dh = 1;
	g->texw = pow2(g->dw);
	g->texh = pow2(g->dh);
	g->stage[0] = malloc((size_t)g->texw * g->texh * 4);
	g->stage[1] = malloc((size_t)g->texw * g->texh * 4);
	if (!g->canvas || !g->stage[0] || !g->stage[1] || !C3D_TexInit(&g->tex, g->texw, g->texh, GPU_RGBA8)) {
		snprintf(err, errlen, "Out of memory for this GIF");
		gif_close(g);
		return NULL;
	}
	g->tex_ok = true;
	C3D_TexSetFilter(&g->tex, GPU_LINEAR, GPU_LINEAR);
	C3D_TexSetWrap(&g->tex, GPU_CLAMP_TO_EDGE, GPU_CLAMP_TO_EDGE);
	g->sub = (Tex3DS_SubTexture){ g->dw, g->dh, 0.0f, 1.0f, (float)g->dw / g->texw, 1.0f - (float)g->dh / g->texh };
	g->img.tex = &g->tex;
	g->img.subtex = &g->sub;
	LightEvent_Init(&g->ev, RESET_ONESHOT);
	s32 prio = 0x30;
	svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
	g->th = threadCreate(decode_thread, g, 32 * 1024, prio + 1, 2, false);
	if (!g->th) g->th = threadCreate(decode_thread, g, 32 * 1024, prio + 1, -2, false);
	if (!g->th) { snprintf(err, errlen, "Can't start the GIF player"); gif_close(g); return NULL; }
	return g;
}

void gif_update(Gif *g)
{
	if (!g) return;
	int k = g->ridx;
	if (!g->ready[k] || osGetTime() < g->due) return;
	__sync_synchronize();
	memcpy(g->tex.data, g->stage[k], (size_t)g->texw * g->texh * 4);
	GSPGPU_FlushDataCache(g->tex.data, g->tex.size);
	g->have_frame = true;
	g->due = osGetTime() + g->delay[k];
	g->ready[k] = 0;
	g->ridx = k ^ 1;
	LightEvent_Signal(&g->ev);
}

void gif_draw(Gif *g, float x, float y, float w, float h)
{
	if (!g || !g->have_frame) return;
	float s = w / g->dw;
	if (h / g->dh < s) s = h / g->dh;
	float dw = g->dw * s, dh = g->dh * s;
	C2D_DrawImageAt(g->img, x + (w - dw) / 2, y + (h - dh) / 2, 0.5f, NULL, s, s);
}

bool gif_has_frame(const Gif *g) { return g && g->have_frame; }
int gif_frames(const Gif *g) { return g ? g->nframes : 0; }

void gif_close(Gif *g)
{
	if (!g) return;
	if (g->th) {
		g->quit = true;
		LightEvent_Signal(&g->ev);
		threadJoin(g->th, U64_MAX);
		threadFree(g->th);
	}
	if (g->tex_ok) C3D_TexDelete(&g->tex);
	free(g->stage[0]);
	free(g->stage[1]);
	free(g->canvas);
	free(g->saved);
	free(g->data);
	free(g);
}
