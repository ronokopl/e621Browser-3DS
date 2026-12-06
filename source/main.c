// e621 Browser for Nintendo 3DS: a native client for the e621 API.
// Top screen: thumbnail grid / image viewer. Bottom screen: post info, tags and touch buttons.
#include <3ds.h>
#include <citro2d.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <sys/stat.h>
#include <unistd.h>
#include "api.h"
#include "image.h"
#include "net.h"
#include "video.h"
#include "update.h"
#include "gif.h"

#define COLS 5
#define ROWS 3
#define PER_PAGE (COLS * ROWS)
#define CELL 80
#define THUMB 74
#define SETTINGS_DIR "sdmc:/3ds/e621browser"
#define SETTINGS_FILE SETTINGS_DIR "/settings.txt"

// ---------------------------------------------------------------- colours / text
static u32 C_BG, C_PANEL, C_PANEL2, C_GOLD, C_TEXT, C_DIM, C_LINK, C_RED, C_GREEN, C_SHADE;
static C2D_TextBuf g_tb;
static C3D_RenderTarget *g_target; // target of the scene being drawn
static bool g_autotest;
static void at_log(const char *fmt, const char *a);

static void text(float x, float y, float s, u32 col, u32 flags, const char *str)
{
	C2D_Text t;
	C2D_TextParse(&t, g_tb, str);
	C2D_DrawText(&t, C2D_WithColor | flags, x, y, 0.5f, s, s, col);
}

static float text_w(float s, const char *str)
{
	C2D_Text t;
	float w, h;
	C2D_TextParse(&t, g_tb, str);
	C2D_TextGetDimensions(&t, s, s, &w, &h);
	return w;
}

// Draws str shortened with "..." to fit maxw.
static void text_fit(float x, float y, float s, u32 col, u32 flags, float maxw, const char *str)
{
	char buf[160];
	snprintf(buf, sizeof buf, "%s", str);
	if (text_w(s, buf) > maxw) {
		size_t n = strlen(buf);
		while (n > 1) {
			buf[--n] = 0;
			char tmp[168];
			snprintf(tmp, sizeof tmp, "%s...", buf);
			if (text_w(s, tmp) <= maxw) { strcpy(buf, tmp); break; }
		}
	}
	text(x, y, s, col, flags, buf);
}

static void rect(float x, float y, float w, float h, u32 c) { C2D_DrawRectSolid(x, y, 0.5f, w, h, c); }
static void frame(float x, float y, float w, float h, float t, u32 c)
{
	rect(x, y, w, t, c); rect(x, y + h - t, w, t, c);
	rect(x, y, t, h, c); rect(x + w - t, y, t, h, c);
}

// ---------------------------------------------------------------- textures
typedef struct { C3D_Tex tex; Tex3DS_SubTexture sub; C2D_Image img; bool ok; } GTex;

static void gtex_free(GTex *t)
{
	if (t->ok) C3D_TexDelete(&t->tex);
	t->ok = false;
}

static int pow2(int v) { int p = 8; while (p < v) p <<= 1; return p; }

static bool gtex_load(GTex *t, const Pixels *p)
{
	gtex_free(t);
	if (!p->px) return false;
	int tw = pow2(p->w), th = pow2(p->h);
	if (tw > 1024 || th > 1024) return false;
	if (!C3D_TexInit(&t->tex, tw, th, GPU_RGBA8)) return false;
	C3D_TexSetFilter(&t->tex, GPU_LINEAR, GPU_LINEAR);
	C3D_TexSetWrap(&t->tex, GPU_CLAMP_TO_EDGE, GPU_CLAMP_TO_EDGE);
	u32 *dst = t->tex.data;
	memset(dst, 0, t->tex.size);
	for (int y = 0; y < p->h; y++) {
		const u32 *row = p->px + (size_t)y * p->w;
		u32 tile_row = (y >> 3) * (tw >> 3);
		for (int x = 0; x < p->w; x++) {
			u32 m = (x & 1) | ((y & 1) << 1) | ((x & 2) << 1) | ((y & 2) << 2) | ((x & 4) << 2) | ((y & 4) << 3);
			dst[((tile_row + (x >> 3)) << 6) + m] = row[x];
		}
	}
	GSPGPU_FlushDataCache(t->tex.data, t->tex.size);
	t->sub = (Tex3DS_SubTexture){ p->w, p->h, 0.0f, 1.0f, (float)p->w / tw, 1.0f - (float)p->h / th };
	t->img.tex = &t->tex;
	t->img.subtex = &t->sub;
	t->ok = true;
	return true;
}

static void gtex_draw_fit(const GTex *t, float x, float y, float w, float h)
{
	float s = w / t->sub.width;
	if (h / t->sub.height < s) s = h / t->sub.height;
	float dw = t->sub.width * s, dh = t->sub.height * s;
	C2D_DrawImageAt(t->img, x + (w - dw) / 2, y + (h - dh) / 2, 0.5f, NULL, s, s);
}

// ---------------------------------------------------------------- shared state (workers <-> main)
// Threads: one for searches / pictures / GIFs / suggestions, THUMB_THREADS for thumbnails and
// one that streams videos. Each has its own connection, so a big download never blocks the rest.
#define THUMB_THREADS 3
static LightLock L;
static LightEvent wake, twake, vwake;
static volatile bool quitting;

static volatile int search_gen;
static bool search_pending;
static char search_url[2048];
static Post *res_posts;
static int res_count, res_gen = -1;
static bool res_ready;
static char res_err[128];

static Post *posts;          // current page; freed only by main under the lock
static int nposts;
static volatile int view_gen;

static volatile int full_gen;
static bool full_pending, full_ready, full_ok;
static char full_url[256], full_err[96];
static int full_res_gen = -1;
static Pixels full_px, fit_px;
static volatile u32 dl_now, dl_total;

// the next post's picture, fetched while you look at the current one
static volatile int pre_gen;
static char pre_want[256], pre_url[256];
static Pixels pre_full, pre_fit;
static bool pre_ok;

static volatile int gif_gen;
static bool gif_pending, gif_ready;
static char gif_url[256], gif_err[96];
static u8 *gif_data;
static size_t gif_len;
static int gif_res_gen = -1;
static volatile u32 gif_now, gif_total;

static volatile int vid_gen;
static bool vid_pending, vid_fail;
static char vid_url[256], vid_err[96];
static size_t vid_expect;
static VStream *vid_stream;  // handed from the video thread to main
static int vid_stream_gen = -1;
static volatile u32 vid_now, vid_total;

#define SUG_WORDS 4
#define SUG_MAX 8
static volatile int sug_gen;
static bool sug_pending, sug_ready;
static int sug_nwords;
static char sug_word[SUG_WORDS][64];
static Suggest sug[SUG_WORDS][SUG_MAX];
static int sug_n[SUG_WORDS];

static bool decode_view(const Buf *b, Pixels *full, Pixels *fit, char *err, size_t errlen)
{
	if (!img_decode(b->data, b->len, 1024, full)) { snprintf(err, errlen, "Can't show this file type"); return false; }
	return img_fit(full, 400, 240, fit);
}

static void worker(void *arg)
{
	(void)arg;
	Net *net = net_new();
	Buf b = { 0 };
	char err[128];
	while (!quitting) {
		LightLock_Lock(&L);
		if (search_pending) {
			int g = search_gen;
			char url[2048];
			strcpy(url, search_url);
			search_pending = false;
			LightLock_Unlock(&L);

			Post *ps = NULL;
			int n = -1;
			err[0] = 0;
			int code = net_get(net, url, &b, &search_gen, g, NULL, NULL, err, sizeof err);
			if (code == 200) n = api_parse_posts((char *)b.data, b.len, &ps, err, sizeof err);
			else if (code > 0) api_error_message((char *)b.data, b.len, code, err, sizeof err);
			if (g_autotest) {
				char m[200];
				snprintf(m, sizeof m, "search http=%d posts=%d err=%s", code, n, err);
				at_log("%s", m);
			}

			LightLock_Lock(&L);
			if (g == search_gen) {
				api_free_posts(res_posts, res_count);
				res_posts = ps;
				res_count = n < 0 ? 0 : n;
				res_gen = g;
				snprintf(res_err, sizeof res_err, "%s", n < 0 ? err : "");
				res_ready = true;
				ps = NULL;
			}
			LightLock_Unlock(&L);
			api_free_posts(ps, n);
			continue;
		}
		if (full_pending) {
			int g = full_gen;
			char url[256];
			strcpy(url, full_url);
			full_pending = false;
			LightLock_Unlock(&L);

			Pixels full = { 0 }, fit = { 0 };
			bool ok = false;
			err[0] = 0;
			int code = net_get(net, url, &b, &full_gen, g, &dl_now, &dl_total, err, sizeof err);
			if (code == 200) ok = decode_view(&b, &full, &fit, err, sizeof err);
			else if (code > 0) snprintf(err, sizeof err, "Download failed (HTTP %d)", code);
			LightLock_Lock(&L);
			if (g == full_gen) {
				img_free(&full_px); img_free(&fit_px);
				full_px = full; fit_px = fit;
				full = (Pixels){ 0 }; fit = (Pixels){ 0 };
				full_ok = ok;
				full_ready = true;
				full_res_gen = g;
				snprintf(full_err, sizeof full_err, "%s", err);
			}
			LightLock_Unlock(&L);
			img_free(&full); img_free(&fit);
			continue;
		}
		if (sug_pending) {
			int g = sug_gen, nw = sug_nwords;
			char words[SUG_WORDS][64];
			memcpy(words, sug_word, sizeof words);
			sug_pending = false;
			LightLock_Unlock(&L);

			static Suggest tmp[SUG_WORDS][SUG_MAX];
			int tn[SUG_WORDS] = { 0 };
			for (int w = 0; w < nw && g == sug_gen; w++) {
				char url[512] = API_SUGGEST_URL;
				api_urlencode(url, sizeof url, words[w]);
				if (net_get(net, url, &b, &sug_gen, g, NULL, NULL, err, sizeof err) == 200)
					tn[w] = api_parse_suggest((char *)b.data, b.len, tmp[w], SUG_MAX);
			}
			LightLock_Lock(&L);
			if (g == sug_gen) {
				memcpy(sug, tmp, sizeof sug);
				memcpy(sug_n, tn, sizeof sug_n);
				sug_ready = true;
			}
			LightLock_Unlock(&L);
			continue;
		}
		if (gif_pending) {
			int g = gif_gen;
			char url[256];
			strcpy(url, gif_url);
			gif_pending = false;
			LightLock_Unlock(&L);

			err[0] = 0;
			u8 *data = NULL;
			size_t len = 0;
			int code = net_get(net, url, &b, &gif_gen, g, &gif_now, &gif_total, err, sizeof err);
			if (code == 200 && b.len) { data = b.data; len = b.len; b = (Buf){ 0 }; }
			else if (code > 0) snprintf(err, sizeof err, "GIF download failed (HTTP %d)", code);
			LightLock_Lock(&L);
			if (g == gif_gen) {
				free(gif_data);
				gif_data = data; gif_len = len; data = NULL;
				gif_ready = true;
				gif_res_gen = g;
				snprintf(gif_err, sizeof gif_err, "%s", err);
			}
			LightLock_Unlock(&L);
			free(data);
			continue;
		}
		if (pre_want[0] && strcmp(pre_want, pre_url)) {
			int g = pre_gen;
			char url[256];
			strcpy(url, pre_want);
			LightLock_Unlock(&L);

			Pixels full = { 0 }, fit = { 0 };
			bool ok = false;
			if (net_get(net, url, &b, &pre_gen, g, NULL, NULL, err, sizeof err) == 200)
				ok = decode_view(&b, &full, &fit, err, sizeof err);
			LightLock_Lock(&L);
			if (g == pre_gen) {
				img_free(&pre_full); img_free(&pre_fit);
				pre_full = full; pre_fit = fit;
				full = (Pixels){ 0 }; fit = (Pixels){ 0 };
				pre_ok = ok;
				strcpy(pre_url, url);
			}
			LightLock_Unlock(&L);
			img_free(&full); img_free(&fit);
			continue;
		}
		LightLock_Unlock(&L);
		LightEvent_WaitTimeout(&wake, 200 * 1000 * 1000LL);
	}
	free(b.data);
	net_free(net);
}

static void thumb_worker(void *arg)
{
	(void)arg;
	Net *net = net_new();
	Buf b = { 0 };
	char err[128];
	while (!quitting) {
		LightLock_Lock(&L);
		int idx = -1, vg = view_gen;
		char url[200];
		for (int i = 0; i < nposts; i++) {
			if (posts[i].tstate != T_NONE) continue;
			if (!posts[i].preview[0]) { posts[i].tstate = T_FAIL; continue; }
			idx = i;
			posts[i].tstate = T_LOADING;
			strcpy(url, posts[i].preview);
			break;
		}
		LightLock_Unlock(&L);
		if (idx < 0) {
			LightEvent_WaitTimeout(&twake, 100 * 1000 * 1000LL);
			continue;
		}
		Pixels p = { 0 }, t = { 0 };
		bool ok = false;
		if (net_get(net, url, &b, &view_gen, vg, NULL, NULL, err, sizeof err) == 200 && img_decode(b.data, b.len, 256, &p))
			ok = img_fit(&p, THUMB, THUMB, &t);
		img_free(&p);
		LightLock_Lock(&L);
		if (vg == view_gen && idx < nposts) {
			posts[idx].tpx = t;
			t = (Pixels){ 0 };
			posts[idx].tstate = ok ? T_READY : T_FAIL;
		}
		LightLock_Unlock(&L);
		img_free(&t);
	}
	free(b.data);
	net_free(net);
}

typedef struct { VStream *s; int g; size_t expect; bool nomem; } VSink;

static size_t vid_sink(void *user, const u8 *p, size_t k, u32 total)
{
	VSink *vs = user;
	if (!vs->s) {
		size_t size = total ? total : vs->expect;
		if (!size) return 0;
		vs->s = vstream_new(size);
		if (!vs->s) { vs->nomem = true; return 0; }
		LightLock_Lock(&L);
		if (vs->g == vid_gen) {
			vstream_release(vid_stream);
			vstream_retain(vs->s);
			vid_stream = vs->s;
			vid_stream_gen = vs->g;
		}
		LightLock_Unlock(&L);
	}
	VStream *s = vs->s;
	if (s->have + k > s->cap) return 0;
	memcpy(s->data + s->have, p, k);
	__sync_synchronize(); // the bytes are in place before the player sees the new length
	s->have += k;
	return k;
}

static void video_worker(void *arg)
{
	(void)arg;
	Net *net = net_new();
	char err[96];
	while (!quitting) {
		LightLock_Lock(&L);
		if (!vid_pending) {
			LightLock_Unlock(&L);
			LightEvent_WaitTimeout(&vwake, 200 * 1000 * 1000LL);
			continue;
		}
		int g = vid_gen;
		char url[256];
		strcpy(url, vid_url);
		VSink vs = { NULL, g, vid_expect, false };
		vid_pending = false;
		LightLock_Unlock(&L);

		err[0] = 0;
		int code = net_fetch(net, url, vid_sink, &vs, &vid_gen, g, &vid_now, &vid_total, err, sizeof err);
		bool ok = code == 200 && vs.s && vs.s->have == vs.s->cap;
		if (vs.s) {
			if (ok) vs.s->done = true;
			else vs.s->failed = true;
		}
		if (!ok) {
			LightLock_Lock(&L);
			if (g == vid_gen) {
				vid_fail = true;
				if (vs.nomem) snprintf(vid_err, sizeof vid_err, "Video is too big for the 3DS's memory");
				else if (code > 0) snprintf(vid_err, sizeof vid_err, "Video download failed (HTTP %d)", code);
				else snprintf(vid_err, sizeof vid_err, "Video download failed: %s", err);
			}
			LightLock_Unlock(&L);
		}
		vstream_release(vs.s);
	}
	net_free(net);
}

// ---------------------------------------------------------------- app state (main thread)
static const char *RATING_NAME[] = { "All", "Safe", "Questionable", "Explicit" };
static const char *RATING_TAG[] = { "", "rating:s", "rating:q", "rating:e" };
static const char *SORT_NAME[] = { "Newest", "Top score", "Most faved", "Hot" };
static const char *SORT_TAG[] = { "", "order:score", "order:favcount", "order:rank" };

static char query[256];
static int rating_mode, sort_mode, page = 1;
static int sel;
static bool loading;
static char ui_err[128];
static GTex thumbs[PER_PAGE];
static int open_after_load = -1; // viewer index to open once the next page arrives

enum { MODE_GRID, MODE_VIEW, MODE_TAGS };
static int mode = MODE_GRID;

// viewer
static int vsel;
static GTex full_tex, fit_tex;
static bool view_loading, view_failed;
static char view_err[96];
static bool fit_mode = true;
static float zoom = 1, cx, cy;
static int tag_scroll;
typedef struct { const char *s; int len; float x, w; int row; } TagBox;
static TagBox tagbox[512];
static int ntagbox, tag_rows;
#define TAG_TOP 78
#define TAG_ROW_H 15
#define TAG_VISIBLE 8
static bool tmenu;            // tag menu open over the viewer
static char tmenu_tag[96];
static void draw_tag_menu(void);

// ---------------------------------------------------------------- my tags: saved tags that can be switched on as filters
enum { MT_OFF, MT_ON, MT_NOT }; // off / must have / must not have
typedef struct { char t[64]; int st; } MyTag;
#define MAX_MYTAGS 64
static MyTag mytags[MAX_MYTAGS];
static int nmytags;
static bool sug_show;            // "did you mean" panel on the grid
static bool suggest_on = true;   // show it after typing a search

static int mytag_find(const char *t)
{
	for (int i = 0; i < nmytags; i++) if (!strcmp(mytags[i].t, t)) return i;
	return -1;
}

// Adds a tag (or updates its state if already saved). st < 0 keeps an existing tag's state (new ones start off).
static void mytag_add(const char *t, int st)
{
	char clean[64];
	snprintf(clean, sizeof clean, "%s", t);
	for (char *c = clean; *c; c++) if (*c >= 'A' && *c <= 'Z') *c += 32;
	if (!clean[0]) return;
	int i = mytag_find(clean);
	if (i < 0) {
		if (nmytags >= MAX_MYTAGS) return;
		i = nmytags++;
		snprintf(mytags[i].t, sizeof mytags[i].t, "%s", clean);
		mytags[i].st = MT_OFF;
	}
	if (st >= 0) mytags[i].st = st;
}

static void mytag_remove(int i)
{
	if (i < 0 || i >= nmytags) return;
	memmove(&mytags[i], &mytags[i + 1], (nmytags - i - 1) * sizeof(MyTag));
	nmytags--;
}

static int mytags_active(void)
{
	int n = 0;
	for (int i = 0; i < nmytags; i++) if (mytags[i].st != MT_OFF) n++;
	return n;
}

static void save_settings(void)
{
	mkdir("sdmc:/3ds", 0777);
	mkdir(SETTINGS_DIR, 0777);
	FILE *f = fopen(SETTINGS_FILE, "w");
	if (!f) return;
	fprintf(f, "rating=%d\nsort=%d\nquery=%s\n", rating_mode, sort_mode, query);
	fprintf(f, "suggest=%d\n", suggest_on);
	for (int i = 0; i < nmytags; i++) fprintf(f, "tag=%d:%s\n", mytags[i].st, mytags[i].t);
	fclose(f);
}

static void load_settings(void)
{
	FILE *f = fopen(SETTINGS_FILE, "r");
	if (!f) return;
	char line[300];
	while (fgets(line, sizeof line, f)) {
		line[strcspn(line, "\r\n")] = 0;
		if (!strncmp(line, "rating=", 7)) rating_mode = atoi(line + 7) & 3;
		else if (!strncmp(line, "sort=", 5)) sort_mode = atoi(line + 5) & 3;
		else if (!strncmp(line, "query=", 6)) snprintf(query, sizeof query, "%s", line + 6);
		else if (!strncmp(line, "suggest=", 8)) suggest_on = atoi(line + 8) != 0;
		else if (!strncmp(line, "tag=", 4) && line[4] && line[5] == ':') mytag_add(line + 6, (line[4] - '0') % 3);
	}
	fclose(f);
}

// The typed query plus the switched-on saved tags.
static void build_tags(char *tags, size_t cap)
{
	snprintf(tags, cap, "%s", query);
	for (int i = 0; i < nmytags; i++) {
		if (mytags[i].st == MT_OFF) continue;
		size_t n = strlen(tags);
		snprintf(tags + n, cap - n, "%s%s%s", n ? " " : "", mytags[i].st == MT_NOT ? "-" : "", mytags[i].t);
	}
}

static void request_search(void)
{
	char tags[1024];
	build_tags(tags, 900);
	if (RATING_TAG[rating_mode][0] && !strstr(tags, "rating:")) {
		strcat(tags, " ");
		strcat(tags, RATING_TAG[rating_mode]);
	}
	if (SORT_TAG[sort_mode][0] && !strstr(tags, "order:")) {
		strcat(tags, " ");
		strcat(tags, SORT_TAG[sort_mode]);
	}
	char url[2048];
	snprintf(url, sizeof url, API_BASE "/posts.json?limit=%d&page=%d&tags=", PER_PAGE, page);
	api_urlencode(url, sizeof url, tags);
	LightLock_Lock(&L);
	search_gen++;
	strcpy(search_url, url);
	search_pending = true;
	LightLock_Unlock(&L);
	LightEvent_Signal(&wake);
	loading = true;
	ui_err[0] = 0;
}

static void new_search(const char *q)
{
	snprintf(query, sizeof query, "%s", q);
	page = 1;
	sel = 0;
	save_settings();
	request_search();
}

static void layout_tags(const Post *p)
{
	ntagbox = 0;
	tag_rows = 0;
	tag_scroll = 0;
	if (!p->tags) return;
	float x = 4, maxw = 312;
	int row = 0;
	const char *s = p->tags;
	while (*s && ntagbox < 512) {
		const char *e = strchr(s, '\n');
		int len = e ? (int)(e - s) : (int)strlen(s);
		char tmp[96];
		snprintf(tmp, sizeof tmp, "%.*s", len > 90 ? 90 : len, s);
		float w = text_w(0.45f, tmp) + 8;
		if (w > maxw) w = maxw;
		if (x + w > 4 + maxw && x > 4) { row++; x = 4; }
		tagbox[ntagbox++] = (TagBox){ s, len, x, w, row };
		x += w + 4;
		s += len + (e ? 1 : 0);
		if (!e) break;
	}
	tag_rows = row + 1;
}

static Video *video;
static bool vid_loading;
static char vid_msg[96];
static Gif *gif;
static bool gif_loading;
static char gif_msg[96];

static bool post_has_video(const Post *p) { return api_is_video(p) && p->video[0]; }
static bool post_is_gif(const Post *p) { return !strcmp(p->ext, "gif") && p->file[0]; }

static void stop_media(void)
{
	LightLock_Lock(&L);
	vid_gen++;
	vid_pending = false;
	vstream_release(vid_stream);
	vid_stream = NULL;
	vid_fail = false;
	gif_gen++;
	gif_pending = false;
	LightLock_Unlock(&L);
	video_close(video);
	video = NULL;
	vid_loading = false;
	gif_close(gif);
	gif = NULL;
	gif_loading = false;
	vid_msg[0] = 0;
	gif_msg[0] = 0;
}

static void start_video(void)
{
	const Post *p = &posts[vsel];
	vid_msg[0] = 0;
	if (!post_has_video(p)) { snprintf(vid_msg, sizeof vid_msg, "No playable MP4 for this post"); return; }
	if (!video_hw_available()) { snprintf(vid_msg, sizeof vid_msg, "Video playback needs a New 3DS / 2DS"); return; }
	if (p->vsize > 80 * 1024 * 1024) { snprintf(vid_msg, sizeof vid_msg, "Video is too big to play here (%d MB)", p->vsize >> 20); return; }
	LightLock_Lock(&L);
	vid_gen++;
	snprintf(vid_url, sizeof vid_url, "%s", p->video);
	vid_expect = p->vsize > 0 ? (size_t)p->vsize : 0;
	vid_pending = true;
	vid_fail = false;
	LightLock_Unlock(&L);
	LightEvent_Signal(&vwake);
	vid_loading = true;
}

static void start_gif(void)
{
	const Post *p = &posts[vsel];
	if (p->size > 40 * 1024 * 1024) { snprintf(gif_msg, sizeof gif_msg, "GIF is too big to animate here (%d MB)", p->size >> 20); return; }
	LightLock_Lock(&L);
	gif_gen++;
	snprintf(gif_url, sizeof gif_url, "%s", p->file);
	gif_pending = true;
	LightLock_Unlock(&L);
	LightEvent_Signal(&wake);
	gif_loading = true;
}

// Fetch the next post's picture in the background, so it shows at once.
static void want_prefetch(void)
{
	const char *u = vsel + 1 < nposts ? api_view_url(&posts[vsel + 1]) : "";
	LightLock_Lock(&L);
	if (strcmp(pre_want, u)) {
		pre_gen++;
		snprintf(pre_want, sizeof pre_want, "%s", u);
	}
	LightLock_Unlock(&L);
	LightEvent_Signal(&wake);
}

static void open_viewer(int i)
{
	stop_media();
	tmenu = false;
	if (i < 0 || i >= nposts) return;
	vsel = i;
	mode = MODE_VIEW;
	fit_mode = true;
	view_failed = false;
	view_err[0] = 0;
	gtex_free(&full_tex);
	gtex_free(&fit_tex);
	const Post *p = &posts[i];
	const char *u = api_view_url(p);
	LightLock_Lock(&L);
	full_gen++;
	full_ready = false;
	full_pending = u[0] != 0;
	snprintf(full_url, sizeof full_url, "%s", u);
	if (u[0] && pre_ok && !strcmp(pre_url, u)) {
		// already fetched in the background
		img_free(&full_px); img_free(&fit_px);
		full_px = pre_full; fit_px = pre_fit;
		pre_full = (Pixels){ 0 }; pre_fit = (Pixels){ 0 };
		pre_ok = false;
		full_ok = true;
		full_ready = true;
		full_res_gen = full_gen;
		full_pending = false;
	}
	LightLock_Unlock(&L);
	LightEvent_Signal(&wake);
	view_loading = u[0] != 0;
	if (!u[0]) { view_failed = true; snprintf(view_err, sizeof view_err, "This post is hidden for guests"); }
	layout_tags(p);
	// videos and GIFs start loading (and then play) straight away; the still picture shows meanwhile
	if (post_has_video(p) && video_hw_available()) start_video();
	else if (post_is_gif(p)) start_gif();
	want_prefetch();
}

static void close_viewer(void)
{
	stop_media();
	tmenu = false;
	LightLock_Lock(&L);
	full_gen++;
	full_pending = false;
	LightLock_Unlock(&L);
	gtex_free(&full_tex);
	gtex_free(&fit_tex);
	mode = MODE_GRID;
	sel = vsel;
}

static void change_page(int d)
{
	if (page + d < 1) return;
	page += d;
	request_search();
}

// Runs right after C3D_FrameBegin (previous frame finished, so textures can be freed safely).
static void sync_with_worker(void)
{
	LightLock_Lock(&L);
	if (res_ready && res_gen == search_gen) {
		for (int i = 0; i < PER_PAGE; i++) gtex_free(&thumbs[i]);
		api_free_posts(posts, nposts);
		posts = res_posts;
		nposts = res_count > PER_PAGE ? PER_PAGE : res_count;
		res_posts = NULL;
		res_count = 0;
		res_ready = false;
		view_gen++;
		snprintf(ui_err, sizeof ui_err, "%s", res_err);
		loading = false;
		if (sel >= nposts) sel = nposts ? nposts - 1 : 0;
		if (open_after_load >= 0 && nposts) {
			int i = open_after_load < nposts ? open_after_load : nposts - 1;
			open_after_load = -1;
			LightLock_Unlock(&L);
			open_viewer(i);
			LightLock_Lock(&L);
		} else if (mode == MODE_VIEW) {
			mode = MODE_GRID;
		}
		open_after_load = -1;
		LightEvent_Signal(&wake);
		LightEvent_Pulse(&twake);
	}
	int uploads = 0;
	for (int i = 0; i < nposts && uploads < 4; i++) {
		if (posts[i].tstate == T_READY) {
			gtex_load(&thumbs[i], &posts[i].tpx);
			img_free(&posts[i].tpx);
			posts[i].tstate = T_DONE;
			uploads++;
		}
	}
	if (sug_ready) {
		sug_ready = false;
		sug_show = false;
		for (int w = 0; w < sug_nwords; w++)
			if (sug_n[w] > 1 || (sug_n[w] == 1 && strcmp(sug[w][0].name, sug_word[w]))) sug_show = true;
	}
	if (full_ready && full_res_gen == full_gen) {
		if (full_ok) {
			gtex_load(&full_tex, &full_px);
			gtex_load(&fit_tex, &fit_px);
		} else {
			view_failed = true;
			snprintf(view_err, sizeof view_err, "%s", full_err);
		}
		img_free(&full_px);
		img_free(&fit_px);
		full_ready = false;
		view_loading = false;
	}
	VStream *ns = NULL;
	if (vid_stream && vid_stream_gen == vid_gen) { ns = vid_stream; vid_stream = NULL; }
	bool vfail = vid_fail;
	vid_fail = false;
	char vferr[96];
	snprintf(vferr, sizeof vferr, "%s", vid_err);
	u8 *gdata = NULL;
	size_t glen = 0;
	bool gdone = false;
	if (gif_ready && gif_res_gen == gif_gen) {
		gdata = gif_data; glen = gif_len; gif_data = NULL;
		gif_ready = false;
		gdone = true;
		if (!gdata) snprintf(gif_msg, sizeof gif_msg, "%s", gif_err[0] ? gif_err : "GIF download failed");
	}
	LightLock_Unlock(&L);
	if (ns) {
		if (mode == MODE_VIEW && !video) video = video_open(ns);
		vstream_release(ns);
		vid_loading = false;
	}
	if (vfail && !video) {
		vid_loading = false;
		snprintf(vid_msg, sizeof vid_msg, "%s", vferr);
	}
	if (gdone) {
		gif_loading = false;
		if (gdata && mode == MODE_VIEW) {
			char err[96];
			gif = gif_open(gdata, glen, err, sizeof err);
			if (!gif) snprintf(gif_msg, sizeof gif_msg, "%s", err);
		} else {
			free(gdata);
		}
	}
}

// ---------------------------------------------------------------- input helpers
typedef struct { float x, y, w, h; } Rect;
static bool hit(Rect r, touchPosition t) { return t.px >= r.x && t.px < r.x + r.w && t.py >= r.y && t.py < r.y + r.h; }

static void button(Rect r, const char *key, const char *label, bool active)
{
	rect(r.x, r.y, r.w, r.h, active ? C_GOLD : C_PANEL2);
	frame(r.x, r.y, r.w, r.h, 1, C_SHADE);
	char buf[64];
	if (key && key[0]) snprintf(buf, sizeof buf, "%s %s", key, label);
	else snprintf(buf, sizeof buf, "%s", label);
	text_fit(r.x + r.w / 2, r.y + (r.h - 14) / 2, 0.48f, active ? C_BG : C_TEXT, C2D_AlignCenter, r.w - 6, buf);
}

// ---------------------------------------------------------------- "did you mean" tag suggestions
typedef struct { float x, y, w; int word, idx; } SugBox;
static SugBox sugbox[SUG_WORDS * SUG_MAX];
static int nsugbox;
static Rect B_SCLOSE = { 250, 25, 66, 20 };
#define SUG_TOP 26
#define SUG_BOTTOM 166

// Looks up tags like each word typed in a search (in the background).
static void request_suggest(const char *q)
{
	sug_show = false;
	if (!suggest_on) return;
	char buf[256], *save = NULL;
	snprintf(buf, sizeof buf, "%s", q);
	LightLock_Lock(&L);
	sug_gen++;
	sug_nwords = 0;
	for (char *t = strtok_r(buf, " ", &save); t && sug_nwords < SUG_WORDS; t = strtok_r(NULL, " ", &save)) {
		if (*t == '-' || *t == '~' || strchr(t, ':') || strchr(t, '*') || strlen(t) < 3) continue;
		snprintf(sug_word[sug_nwords++], 64, "%s", t);
	}
	sug_pending = sug_nwords > 0;
	LightLock_Unlock(&L);
	LightEvent_Signal(&wake);
}

static void count_str(char *out, size_t cap, int n)
{
	if (n >= 1000000) snprintf(out, cap, "%.1fM", n / 1e6f);
	else if (n >= 10000) snprintf(out, cap, "%dk", n / 1000);
	else if (n >= 1000) snprintf(out, cap, "%.1fk", n / 1e3f);
	else snprintf(out, cap, "%d", n);
}

static void draw_suggestions(void)
{
	rect(0, 22, 320, SUG_BOTTOM - 22, C_BG);
	text(6, 26, 0.5f, C_GOLD, 0, "Did you mean...");
	button(B_SCLOSE, "B", "Close", false);
	nsugbox = 0;
	float y = 50;
	for (int w = 0; w < sug_nwords && y < SUG_BOTTOM - 16; w++) {
		if (!sug_n[w]) continue;
		char label[80];
		snprintf(label, sizeof label, "%s:", sug_word[w]);
		text(6, y, 0.45f, C_DIM, 0, label);
		float x = 8 + text_w(0.45f, label);
		for (int i = 0; i < sug_n[w]; i++) {
			char c[16], chip[96];
			count_str(c, sizeof c, sug[w][i].count);
			snprintf(chip, sizeof chip, "%s %s", sug[w][i].name, c);
			float cw = text_w(0.45f, chip) + 10;
			if (cw > 308) cw = 308;
			if (x + cw > 316) { x = 6; y += 17; }
			if (y >= SUG_BOTTOM - 16) break;
			bool same = !strcmp(sug[w][i].name, sug_word[w]);
			rect(x, y, cw, 15, same ? C_PANEL2 : C_PANEL);
			text_fit(x + 5, y - 1, 0.45f, same ? C_GOLD : C_LINK, 0, cw - 6, chip);
			sugbox[nsugbox++] = (SugBox){ x, y, cw, w, i };
			x += cw + 4;
		}
		y += 21;
	}
	text(160, SUG_BOTTOM - 13, 0.4f, C_DIM, C2D_AlignCenter, "Tap one to search for it.  Turn this off in My Tags.");
}

// Searches again with the tapped suggestion in place of the word it was found for.
static void pick_suggestion(int w, int i)
{
	char out[256] = "", buf[256], *save = NULL;
	bool done = false;
	snprintf(buf, sizeof buf, "%s", query);
	for (char *t = strtok_r(buf, " ", &save); t; t = strtok_r(NULL, " ", &save)) {
		const char *put = t;
		if (!done && !strcmp(t, sug_word[w])) { put = sug[w][i].name; done = true; }
		size_t n = strlen(out);
		snprintf(out + n, sizeof out - n, "%s%s", n ? " " : "", put);
	}
	sug_show = false;
	new_search(out);
}

static bool suggestions_touch(touchPosition tp)
{
	if (hit(B_SCLOSE, tp)) { sug_show = false; return true; }
	for (int k = 0; k < nsugbox; k++) {
		SugBox *s = &sugbox[k];
		if (tp.px >= s->x && tp.px < s->x + s->w && tp.py >= s->y && tp.py < s->y + 15) {
			pick_suggestion(s->word, s->idx);
			return true;
		}
	}
	return tp.py >= 22 && tp.py < SUG_BOTTOM; // swallow taps on the panel
}

static void open_keyboard(void)
{
	SwkbdState kb;
	char out[256];
	swkbdInit(&kb, SWKBD_TYPE_WESTERN, 2, sizeof out - 1);
	swkbdSetHintText(&kb, "Tags, e.g. wolf solo  (blank = everything)");
	swkbdSetInitialText(&kb, query);
	swkbdSetFeatures(&kb, SWKBD_PREDICTIVE_INPUT);
	if (swkbdInputText(&kb, out, sizeof out) == SWKBD_BUTTON_CONFIRM) {
		for (char *c = out; *c; c++) if (*c >= 'A' && *c <= 'Z') *c += 32; // e621 tags are lowercase
		new_search(out);
		request_suggest(out);
	}
}

static void open_in_browser(int id)
{
	static char param[0x400];
	memset(param, 0, sizeof param);
	snprintf(param, sizeof param, API_BASE "/posts/%d", id);
	aptLaunchSystemApplet(APPID_WEB, param, sizeof param, 0);
}

static const char *rating_word(char r)
{
	return r == 's' ? "Safe" : r == 'q' ? "Questionable" : r == 'e' ? "Explicit" : "?";
}

static u32 rating_col(char r) { return r == 's' ? C_GREEN : r == 'q' ? C_GOLD : C_RED; }

static void post_info(const Post *p, float y)
{
	char line[160];
	char size[24];
	if (p->size >= 1024 * 1024) snprintf(size, sizeof size, "%.1f MB", p->size / 1048576.0f);
	else snprintf(size, sizeof size, "%d KB", p->size / 1024);
	text(6, y, 0.5f, rating_col(p->rating), 0, rating_word(p->rating));
	snprintf(line, sizeof line, "%s  %dx%d  %s", p->ext[0] ? p->ext : "?", p->width, p->height, size);
	for (char *c = line; *c && *c != ' '; c++) if (*c >= 'a' && *c <= 'z') *c -= 32;
	text(110, y, 0.5f, C_TEXT, 0, line);
	snprintf(line, sizeof line, "Score %d   Favs %d", p->score, p->favs);
	text(6, y + 17, 0.5f, C_TEXT, 0, line);
	if (p->artist[0]) snprintf(line, sizeof line, "Artist: %s", p->artist);
	else snprintf(line, sizeof line, "Uploaded by %s", p->uploader[0] ? p->uploader : "?");
	text_fit(6, y + 34, 0.5f, C_LINK, 0, 308, line);
}

// ---------------------------------------------------------------- drawing
static void draw_top_grid(void)
{
	C2D_TargetClear(g_target, C_BG);
	for (int i = 0; i < nposts; i++) {
		float x = (i % COLS) * CELL, y = (i / COLS) * CELL;
		rect(x + 2, y + 2, CELL - 4, CELL - 4, C_PANEL);
		if (thumbs[i].ok) gtex_draw_fit(&thumbs[i], x + 3, y + 3, THUMB, THUMB);
		else if (posts[i].tstate == T_FAIL) text(x + CELL / 2, y + 30, 0.45f, C_DIM, C2D_AlignCenter, posts[i].preview[0] ? "error" : "hidden");
		else text(x + CELL / 2, y + 30, 0.6f, C_DIM, C2D_AlignCenter, "...");
		if (api_is_video(&posts[i]) || !strcmp(posts[i].ext, "gif")) {
			const char *b = !strcmp(posts[i].ext, "gif") ? "GIF" : !strcmp(posts[i].ext, "swf") ? "SWF" : "VIDEO";
			float w = text_w(0.38f, b) + 6;
			rect(x + 4, y + CELL - 17, w, 13, C_GOLD);
			text(x + 7, y + CELL - 17, 0.38f, C_BG, 0, b);
		}
		rect(x + CELL - 9, y + 4, 5, 5, rating_col(posts[i].rating));
		if (i == sel) { frame(x + 1, y + 1, CELL - 2, CELL - 2, 3, C_GOLD); }
	}
	if (loading) {
		rect(130, 100, 140, 40, C_SHADE);
		text(200, 110, 0.6f, C_GOLD, C2D_AlignCenter, "Loading...");
	} else if (!nposts) {
		text(200, 100, 0.6f, C_TEXT, C2D_AlignCenter, ui_err[0] ? "Couldn't load posts" : "No posts found");
		if (ui_err[0]) text_fit(200, 125, 0.45f, C_DIM, C2D_AlignCenter, 390, ui_err);
	}
}

static Rect B_SEARCH = { 4, 170, 102, 30 }, B_RATING = { 109, 170, 102, 30 }, B_SORT = { 214, 170, 102, 30 };
static Rect B_PREV = { 4, 205, 102, 30 }, B_OPEN = { 109, 205, 102, 30 }, B_NEXT = { 214, 205, 102, 30 };
static Rect B_TAGS = { 4, 136, 312, 30 };

// ---------------------------------------------------------------- updates (icon in the grid header)
static bool upd_open;
static Rect B_UPD = { 290, 0, 30, 22 };
static Rect B_U_GO = { 24, 150, 134, 34 }, B_U_CLOSE = { 162, 150, 134, 34 };

static void draw_update_icon(void)
{
	bool avail = update_state() == UP_AVAILABLE || update_state() == UP_DONE;
	u32 c = avail ? C_GOLD : C_TEXT;
	float x = B_UPD.x + 15, y = 4;
	rect(x - 2, y, 4, 7, c);                                           // arrow stem
	C2D_DrawTriangle(x - 6, y + 7, c, x + 6, y + 7, c, x, y + 13, c, 0.5f); // arrow head
	rect(x - 8, y + 14, 16, 2, c);                                     // tray
	if (avail) C2D_DrawCircleSolid(B_UPD.x + 26, 4, 0.5f, 3.5f, C_RED);
}

static void open_update(void)
{
	upd_open = true;
	UpState st = update_state();
	if (st == UP_IDLE || st == UP_FAIL || st == UP_NONE) update_check();
}

static void draw_update(void)
{
	rect(0, 0, 320, 240, C_SHADE);
	rect(16, 30, 288, 166, C_PANEL);
	frame(16, 30, 288, 166, 2, C_GOLD);
	text(160, 38, 0.6f, C_GOLD, C2D_AlignCenter, "Updates");
	char buf[96];
	snprintf(buf, sizeof buf, "This version: %s", update_current());
	text(160, 62, 0.48f, C_DIM, C2D_AlignCenter, buf);
	UpState st = update_state();
	const char *m = st == UP_CHECKING ? "Checking GitHub for a new version..." : update_message();
	text_fit(160, 86, 0.48f, st == UP_FAIL ? C_RED : C_TEXT, C2D_AlignCenter, 276, m);
	if (st == UP_INSTALLING) {
		float f = update_progress();
		if (f > 1) f = 1;
		rect(32, 112, 256, 12, C_PANEL2);
		rect(32, 112, 256 * f, 12, C_GOLD);
		snprintf(buf, sizeof buf, "Downloading and installing... %d%%", (int)(f * 100));
		text(160, 128, 0.45f, C_DIM, C2D_AlignCenter, buf);
	} else if (st == UP_DONE) {
	}
	if (st == UP_AVAILABLE) button(B_U_GO, "A", "Install", true);
	else if (st == UP_DONE) button(B_U_GO, "A", "Restart now", true);
	else if (st == UP_NONE || st == UP_FAIL) button(B_U_GO, "A", "Check again", false);
	if (st != UP_INSTALLING) button(B_U_CLOSE, "B", "Close", false);
}

// Buttons on the update panel. Returns true when the app should restart into the new version.
static bool update_input(u32 down, touchPosition tp)
{
	UpState st = update_state();
	bool go = (down & KEY_A) || ((down & KEY_TOUCH) && hit(B_U_GO, tp));
	bool close = (down & KEY_B) || ((down & KEY_TOUCH) && hit(B_U_CLOSE, tp));
	if (st == UP_INSTALLING) return false; // can't stop half way
	if (st == UP_DONE && go) { update_relaunch_on_exit(); return true; }
	if (go && st == UP_AVAILABLE) update_install();
	else if (go && (st == UP_NONE || st == UP_FAIL)) update_check();
	else if (close) upd_open = false;
	return false;
}

static void draw_header(const char *right)
{
	rect(0, 0, 320, 22, C_PANEL2);
	text(5, 3, 0.55f, C_GOLD, 0, "e621");
	char q[300];
	int act = mytags_active();
	if (act) snprintf(q, sizeof q, "%s%s[+%d my tag%s]", query, query[0] ? "  " : "", act, act == 1 ? "" : "s");
	else snprintf(q, sizeof q, "%s", query[0] ? query : "(everything)");
	text_fit(46, 4, 0.48f, query[0] || act ? C_TEXT : C_DIM, 0, 200, q);
	text(286, 4, 0.48f, C_TEXT, C2D_AlignRight, right);
	draw_update_icon();
}

static void draw_bottom_grid(void)
{
	C2D_TargetClear(g_target, C_BG);
	char buf[64];
	snprintf(buf, sizeof buf, "Page %d", page);
	draw_header(buf);
	if (nposts && sel < nposts) {
		const Post *p = &posts[sel];
		snprintf(buf, sizeof buf, "#%d", p->id);
		text(6, 26, 0.5f, C_DIM, 0, buf);
		post_info(p, 44);
		// first few tags as a preview
		char line[200] = "";
		const char *s = p->tags ? p->tags : "";
		float y = 100;
		while (*s && y < 130) {
			const char *e = strchr(s, '\n');
			int len = e ? (int)(e - s) : (int)strlen(s);
			char tag[96];
			snprintf(tag, sizeof tag, "%.*s", len > 90 ? 90 : len, s);
			char cand[300];
			snprintf(cand, sizeof cand, "%s%s%s", line, line[0] ? "  " : "", tag);
			if (text_w(0.45f, cand) > 308 && line[0]) {
				text(6, y, 0.45f, C_LINK, 0, line);
				y += 15;
				snprintf(line, sizeof line, "%s", tag);
			} else {
				snprintf(line, sizeof line, "%s", cand);
			}
			s += len + (e ? 1 : 0);
			if (!e) break;
		}
		if (line[0] && y < 130) text(6, y, 0.45f, C_LINK, 0, line);
	} else if (!loading) {
		text(160, 80, 0.5f, C_DIM, C2D_AlignCenter, "Press Y to search tags");
	}
	int act = mytags_active();
	if (act) snprintf(buf, sizeof buf, "My Tags  (%d on)", act);
	else snprintf(buf, sizeof buf, "My Tags  (filters)");
	button(B_TAGS, "B", buf, act > 0);
	button(B_SEARCH, "Y", "Search", false);
	snprintf(buf, sizeof buf, "%s", RATING_NAME[rating_mode]);
	button(B_RATING, "X", rating_mode == 2 ? "Quest." : buf, rating_mode != 0);
	button(B_SORT, "SEL", SORT_NAME[sort_mode], sort_mode != 0);
	button(B_PREV, "L", "< Prev", false);
	button(B_OPEN, "A", "Open", false);
	button(B_NEXT, "R", "Next >", false);
	if (sug_show) draw_suggestions();
}

static void clamp_view(float fw, float fh)
{
	float hw = 200 / zoom, hh = 120 / zoom;
	if (fw * zoom <= 400) cx = fw / 2;
	else { if (cx < hw) cx = hw; if (cx > fw - hw) cx = fw - hw; }
	if (fh * zoom <= 240) cy = fh / 2;
	else { if (cy < hh) cy = hh; if (cy > fh - hh) cy = fh - hh; }
}

static float fit_scale(void)
{
	float s = 400.0f / full_tex.sub.width;
	if (240.0f / full_tex.sub.height < s) s = 240.0f / full_tex.sub.height;
	return s;
}

static void draw_top_view(void)
{
	C2D_TargetClear(g_target, C_BG);
	const Post *p = &posts[vsel];
	if (video_has_frame(video)) {
		video_draw(video, 0, 0, 400, 240);
	} else if (gif_has_frame(gif)) {
		gif_draw(gif, 0, 0, 400, 240);
	} else if (full_tex.ok) {
		if (fit_mode && fit_tex.ok) {
			gtex_draw_fit(&fit_tex, 0, 0, 400, 240);
		} else {
			C2D_DrawImageAt(full_tex.img, 200 - cx * zoom, 120 - cy * zoom, 0.5f, NULL, zoom, zoom);
		}
	} else if (thumbs[vsel].ok) {
		gtex_draw_fit(&thumbs[vsel], 0, 0, 400, 240);
	}
	bool media_bar = post_has_video(p) || api_is_video(p) || post_is_gif(p);
	if (view_loading && !video_has_frame(video) && !gif_has_frame(gif)) {
		char buf[64];
		if (dl_total) snprintf(buf, sizeof buf, "Loading %u%%", (unsigned)(dl_now * 100ull / dl_total));
		else snprintf(buf, sizeof buf, "Loading...");
		float y = media_bar ? 192 : 206;
		rect(140, y, 120, 26, C_SHADE);
		text(200, y + 4, 0.5f, C_GOLD, C2D_AlignCenter, buf);
	} else if (view_failed && !video_has_frame(video) && !gif_has_frame(gif)) {
		rect(40, 100, 320, 40, C_SHADE);
		text_fit(200, 112, 0.5f, C_TEXT, C2D_AlignCenter, 310, view_err);
	}
	if (!media_bar) return;
	char buf[128];
	float buffered = 0, played = 0;
	if (post_is_gif(p)) {
		if (gif_loading) {
			if (gif_total) snprintf(buf, sizeof buf, "Loading GIF %u%%  (%.1f MB)", (unsigned)(gif_now * 100ull / gif_total), gif_total / 1048576.0f);
			else snprintf(buf, sizeof buf, "Loading GIF...");
			buffered = gif_total ? (float)gif_now / gif_total : 0;
		} else if (gif_msg[0]) {
			snprintf(buf, sizeof buf, "%s", gif_msg);
		} else {
			return; // playing: nothing to show
		}
	} else if (video) {
		buffered = video_buffered(video);
		float dur = video_duration(video);
		if (video_failed(video)) {
			snprintf(buf, sizeof buf, "%s", video_status(video));
		} else if (video_buffering(video) && !video_paused(video)) {
			snprintf(buf, sizeof buf, "Buffering %u%%  (%.1f MB video)", (unsigned)(buffered * 100), vid_total / 1048576.0f);
			if (dur > 0) played = video_position(video) / dur;
		} else {
			int pos = (int)video_position(video), d = (int)(dur + 0.5f);
			const char *st = video_status(video);
			snprintf(buf, sizeof buf, "%s%d:%02d / %d:%02d%s%s", video_paused(video) ? "Paused  " : "", pos / 60, pos % 60, d / 60, d % 60,
			         st[0] ? "  -  " : "", st);
			if (dur > 0) played = video_position(video) / dur;
		}
	} else if (vid_loading) {
		snprintf(buf, sizeof buf, "Starting video...");
	} else if (vid_msg[0]) {
		snprintf(buf, sizeof buf, "%s", vid_msg);
	} else {
		snprintf(buf, sizeof buf, post_has_video(p) ? "Video - press A to play" : "Video - SELECT opens it in the browser");
	}
	rect(0, 222, 400, 18, C_SHADE);
	if (buffered > 0) rect(0, 238, 400 * buffered, 2, C_DIM);
	if (played > 0) rect(0, 238, 400 * played, 2, C_GOLD);
	text_fit(200, 223, 0.45f, C_GOLD, C2D_AlignCenter, 390, buf);
}

static Rect B_BACK = { 4, 205, 76, 30 }, B_FIT = { 84, 205, 76, 30 }, B_WEB = { 164, 205, 76, 30 }, B_VSEARCH = { 244, 205, 72, 30 };

static void draw_bottom_view(void)
{
	C2D_TargetClear(g_target, C_BG);
	const Post *p = &posts[vsel];
	char buf[64];
	snprintf(buf, sizeof buf, "#%d  (%d/%d)", p->id, vsel + 1, nposts);
	rect(0, 0, 320, 22, C_PANEL2);
	text(5, 3, 0.55f, C_GOLD, 0, "e621");
	text(315, 4, 0.48f, C_TEXT, C2D_AlignRight, buf);
	post_info(p, 25);
	rect(0, TAG_TOP - 3, 320, 1, C_PANEL2);
	for (int i = 0; i < ntagbox; i++) {
		int r = tagbox[i].row - tag_scroll;
		if (r < 0 || r >= TAG_VISIBLE) continue;
		float y = TAG_TOP + r * TAG_ROW_H;
		char tag[96];
		snprintf(tag, sizeof tag, "%.*s", tagbox[i].len > 90 ? 90 : tagbox[i].len, tagbox[i].s);
		rect(tagbox[i].x, y, tagbox[i].w, TAG_ROW_H - 2, C_PANEL);
		text_fit(tagbox[i].x + 4, y - 1, 0.45f, C_LINK, 0, tagbox[i].w - 6, tag);
	}
	if (tag_rows > TAG_VISIBLE) {
		float h = TAG_VISIBLE * TAG_ROW_H;
		float bh = h * TAG_VISIBLE / tag_rows;
		float by = TAG_TOP + (h - bh) * tag_scroll / (tag_rows - TAG_VISIBLE);
		rect(316, by, 3, bh, C_DIM);
	}
	button(B_BACK, "B", "Back", false);
	if (post_has_video(p)) button(B_FIT, "A", video && !video_paused(video) ? "Pause" : "Play", video != NULL);
	else button(B_FIT, "A", fit_mode ? "1:1" : "Fit", false);
	button(B_WEB, "SEL", "Web", false);
	button(B_VSEARCH, "Y", "Search", false);
	if (tmenu) draw_tag_menu();
}

// ---------------------------------------------------------------- My Tags screen
#define MT_TOP 44
#define MT_ROW_H 19
#define MT_VISIBLE 6
static int tsel, tscroll, mt_rows;
static bool tdel, tags_changed;
static float mt_x[MAX_MYTAGS], mt_w[MAX_MYTAGS];
static int mt_row[MAX_MYTAGS];
static Rect B_TOFF = { 4, 170, 102, 30 }, B_TDEL = { 109, 170, 102, 30 }, B_TSUG = { 214, 170, 102, 30 };
static Rect B_TDONE = { 4, 205, 102, 30 }, B_TADD = { 109, 205, 102, 30 }, B_TTOG = { 214, 205, 102, 30 };

static void mytag_label(int i, char *buf, size_t cap)
{
	snprintf(buf, cap, "%s%s", mytags[i].st == MT_ON ? "+" : mytags[i].st == MT_NOT ? "-" : "", mytags[i].t);
}

static void layout_mytags(void)
{
	float x = 4;
	int row = 0;
	for (int i = 0; i < nmytags; i++) {
		char b[80];
		mytag_label(i, b, sizeof b);
		float w = text_w(0.5f, b) + 12;
		if (w > 308) w = 308;
		if (x + w > 312 && x > 4) { row++; x = 4; }
		mt_x[i] = x; mt_w[i] = w; mt_row[i] = row;
		x += w + 4;
	}
	mt_rows = nmytags ? row + 1 : 0;
	if (tsel >= nmytags) tsel = nmytags - 1;
	if (tsel < 0) tsel = 0;
	int maxs = mt_rows > MT_VISIBLE ? mt_rows - MT_VISIBLE : 0;
	if (tscroll > maxs) tscroll = maxs;
}

static void mytags_scroll_to_sel(void)
{
	if (!nmytags) { tscroll = 0; return; }
	int r = mt_row[tsel];
	if (r < tscroll) tscroll = r;
	if (r >= tscroll + MT_VISIBLE) tscroll = r - MT_VISIBLE + 1;
}

static void open_tags(void)
{
	mode = MODE_TAGS;
	tdel = false;
	tags_changed = false;
	tsel = 0;
	tscroll = 0;
}

static void close_tags(void)
{
	mode = MODE_GRID;
	tdel = false;
	save_settings();
	if (tags_changed) { page = 1; sel = 0; request_search(); }
}

static void mytag_activate(int i)
{
	if (i < 0 || i >= nmytags) return;
	if (tdel) mytag_remove(i);
	else mytags[i].st = (mytags[i].st + 1) % 3;
	tags_changed = true;
}

static void add_tags_keyboard(void)
{
	SwkbdState kb;
	char out[256];
	swkbdInit(&kb, SWKBD_TYPE_WESTERN, 2, sizeof out - 1);
	swkbdSetHintText(&kb, "Tags to add, e.g. wolf solo -feline");
	swkbdSetFeatures(&kb, SWKBD_PREDICTIVE_INPUT);
	if (swkbdInputText(&kb, out, sizeof out) != SWKBD_BUTTON_CONFIRM) return;
	char *save = NULL;
	for (char *t = strtok_r(out, " ", &save); t; t = strtok_r(NULL, " ", &save)) {
		int st = MT_ON;
		if (*t == '-') { st = MT_NOT; t++; }
		mytag_add(t, st);
	}
	tags_changed = true;
	save_settings();
}

static void draw_top_tags(void)
{
	draw_top_grid();
	char tags[1024], line[1100];
	build_tags(tags, sizeof tags);
	snprintf(line, sizeof line, "Searches: %s", tags[0] ? tags : "(everything)");
	rect(0, 214, 400, 26, C_SHADE);
	text_fit(200, 218, 0.48f, tags_changed ? C_GOLD : C_TEXT, C2D_AlignCenter, 392, line);
}

static void draw_bottom_tags(void)
{
	C2D_TargetClear(g_target, C_BG);
	layout_mytags();
	char buf[96];
	rect(0, 0, 320, 22, C_PANEL2);
	text(5, 3, 0.55f, C_GOLD, 0, "My Tags");
	snprintf(buf, sizeof buf, "%d saved, %d on", nmytags, mytags_active());
	text(315, 4, 0.48f, C_TEXT, C2D_AlignRight, buf);
	if (tdel) text(160, 25, 0.45f, C_RED, C2D_AlignCenter, "Delete mode: tap a tag to remove it");
	else text(160, 25, 0.45f, C_DIM, C2D_AlignCenter, "Tap a tag:  off  >  +must have  >  -hide");
	if (!nmytags) {
		text(160, 70, 0.5f, C_TEXT, C2D_AlignCenter, "No saved tags yet");
		text(160, 95, 0.45f, C_DIM, C2D_AlignCenter, "Press Y to add some, or open a post");
		text(160, 110, 0.45f, C_DIM, C2D_AlignCenter, "and tap one of its tags to save it.");
	}
	for (int i = 0; i < nmytags; i++) {
		int r = mt_row[i] - tscroll;
		if (r < 0 || r >= MT_VISIBLE) continue;
		float y = MT_TOP + r * MT_ROW_H;
		int st = mytags[i].st;
		rect(mt_x[i], y, mt_w[i], MT_ROW_H - 3, st == MT_ON ? C_GREEN : st == MT_NOT ? C_RED : C_PANEL);
		if (i == tsel) frame(mt_x[i] - 2, y - 2, mt_w[i] + 4, MT_ROW_H + 1, 2, tdel ? C_TEXT : C_GOLD);
		mytag_label(i, buf, sizeof buf);
		text_fit(mt_x[i] + 6, y, 0.5f, st == MT_OFF ? C_LINK : C_TEXT, 0, mt_w[i] - 8, buf);
	}
	if (mt_rows > MT_VISIBLE) {
		float h = MT_VISIBLE * MT_ROW_H;
		float bh = h * MT_VISIBLE / mt_rows;
		float by = MT_TOP + (h - bh) * tscroll / (mt_rows - MT_VISIBLE);
		rect(316, by, 3, bh, C_DIM);
	}
	button(B_TOFF, "L", "All off", false);
	button(B_TDEL, "X", tdel ? "Deleting" : "Delete", tdel);
	button(B_TSUG, "", suggest_on ? "Hints: On" : "Hints: Off", suggest_on);
	button(B_TDONE, "B", "Done", false);
	button(B_TADD, "Y", "Add tags", false);
	button(B_TTOG, "A", tdel ? "Remove" : "Switch", false);
}

// ---------------------------------------------------------------- tag menu (tap a tag in the viewer)
static Rect B_M_ONLY = { 24, 66, 134, 38 }, B_M_ADD = { 162, 66, 134, 38 };
static Rect B_M_HIDE = { 24, 110, 134, 38 }, B_M_SAVE = { 162, 110, 134, 38 };
static Rect B_M_CANCEL = { 24, 156, 272, 30 };

static void draw_tag_menu(void)
{
	rect(0, 0, 320, 240, C_SHADE);
	rect(16, 30, 288, 166, C_PANEL);
	frame(16, 30, 288, 166, 2, C_GOLD);
	text_fit(160, 38, 0.55f, C_GOLD, C2D_AlignCenter, 276, tmenu_tag);
	button(B_M_ONLY, "", "Search this", false);
	button(B_M_ADD, "", "+ Must have", false);
	button(B_M_HIDE, "", "- Hide these", false);
	bool saved = mytag_find(tmenu_tag) >= 0;
	button(B_M_SAVE, "", saved ? "In My Tags" : "Save to My Tags", saved);
	button(B_M_CANCEL, "B", "Cancel", false);
}

// ---------------------------------------------------------------- self-test (only when SETTINGS_DIR/autotest exists)
// Saves framebuffer dumps + a log to the SD card so the app can be checked without a person at the controls.
static void at_log(const char *fmt, const char *a)
{
	FILE *f = fopen(SETTINGS_DIR "/autotest_log.txt", "a");
	if (!f) return;
	fprintf(f, fmt, a);
	fputc(10, f);
	fclose(f);
}

static void at_dump(const char *name)
{
	static const gfxScreen_t scr[2] = { GFX_TOP, GFX_BOTTOM };
	static const char *suffix[2] = { "top", "bottom" };
	for (int i = 0; i < 2; i++) {
		u16 w, h;
		u8 *fb = gfxGetFramebuffer(scr[i], GFX_LEFT, &w, &h);
		GSPGPU_InvalidateDataCache(fb, (u32)w * h * 3);
		char path[128];
		snprintf(path, sizeof path, SETTINGS_DIR "/shot_%s_%s.raw", name, suffix[i]);
		FILE *f = fopen(path, "wb");
		if (!f) continue;
		fwrite(&w, 2, 1, f);
		fwrite(&h, 2, 1, f);
		fwrite(fb, 1, (size_t)w * h * 3, f);
		fclose(f);
	}
	at_log("dumped %s", name);
}

static void at_vlog(const char *m) { at_log("%s", m); }

// ---------------------------------------------------------------- main
int main(void)
{
	gfxInitDefault();
	romfsInit();
	osSetSpeedupEnable(true);
	C3D_Init(C3D_DEFAULT_CMDBUF_SIZE);
	C2D_Init(C2D_DEFAULT_MAX_OBJECTS * 2);
	C2D_Prepare();
	C3D_RenderTarget *top = C2D_CreateScreenTarget(GFX_TOP, GFX_LEFT);
	C3D_RenderTarget *bot = C2D_CreateScreenTarget(GFX_BOTTOM, GFX_LEFT);
	g_tb = C2D_TextBufNew(8192);

	C_BG = C2D_Color32(0x01, 0x2e, 0x57, 0xff);
	C_PANEL = C2D_Color32(0x1f, 0x3c, 0x67, 0xff);
	C_PANEL2 = C2D_Color32(0x28, 0x4a, 0x81, 0xff);
	C_GOLD = C2D_Color32(0xfc, 0xb3, 0x28, 0xff);
	C_TEXT = C2D_Color32(0xff, 0xff, 0xff, 0xff);
	C_DIM = C2D_Color32(0x8f, 0xa6, 0xc4, 0xff);
	C_LINK = C2D_Color32(0xb4, 0xc7, 0xd9, 0xff);
	C_RED = C2D_Color32(0xe4, 0x50, 0x50, 0xff);
	C_GREEN = C2D_Color32(0x3e, 0xc0, 0x5a, 0xff);
	C_SHADE = C2D_Color32(0x00, 0x10, 0x24, 0xd0);

	LightLock_Init(&L);
	LightEvent_Init(&wake, RESET_ONESHOT);
	LightEvent_Init(&twake, RESET_ONESHOT);
	LightEvent_Init(&vwake, RESET_ONESHOT);
	bool net_ok = net_init(&quitting);
	video_audio_init();

	s32 prio = 0x30;
	svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
	// network threads on the New 3DS's spare core when there is one
	Thread th = threadCreate(worker, NULL, 256 * 1024, prio + 1, 2, false);
	if (!th) th = threadCreate(worker, NULL, 256 * 1024, prio + 1, -2, false);
	Thread tth[THUMB_THREADS], vth;
	for (int i = 0; i < THUMB_THREADS; i++) {
		tth[i] = threadCreate(thumb_worker, NULL, 128 * 1024, prio + 1, 2, false);
		if (!tth[i]) tth[i] = threadCreate(thumb_worker, NULL, 128 * 1024, prio + 1, -2, false);
	}
	vth = threadCreate(video_worker, NULL, 64 * 1024, prio + 1, 2, false);
	if (!vth) vth = threadCreate(video_worker, NULL, 64 * 1024, prio + 1, -2, false);

	load_settings();
	video_log_path = SETTINGS_DIR "/video_log.txt";
	if (access(SETTINGS_DIR "/autotest", F_OK) == 0 && !nmytags) {
		mytag_add("solo", MT_ON); mytag_add("canine", MT_OFF); mytag_add("comic", MT_NOT); mytag_add("feline", MT_OFF);
	}
	if (net_ok) { request_search(); update_check(); }
	else snprintf(ui_err, sizeof ui_err, "Network init failed");

	FILE *atf = fopen(SETTINGS_DIR "/autotest", "r");
	bool autotest = atf != NULL;
	g_autotest = autotest;
	if (atf) fclose(atf);
	int at_step = 0, at_frames = 0;
	bool at_update = false;
	if (autotest) {
		gfxSetDoubleBuffering(GFX_TOP, false);
		gfxSetDoubleBuffering(GFX_BOTTOM, false);
		remove(SETTINGS_DIR "/autotest_log.txt");
		at_log("autotest start, net=%s", net_ok ? "ok" : "FAIL");
		video_test_pattern = true;
		FILE *nm = fopen(SETTINGS_DIR "/autotest_nomvd", "r");
		if (nm) { video_skip_mvd = true; fclose(nm); }
		at_update = access(SETTINGS_DIR "/autotest_update", F_OK) == 0;
		video_log = at_vlog;
	}

	hidSetRepeatParameters(18, 5);
	touchPosition last_touch = { 0 };
	bool dragging = false;
	int drag_start_y = 0, drag_start_scroll = 0;

	while (aptMainLoop()) {
		hidScanInput();
		u32 down = hidKeysDown(), rep = hidKeysDownRepeat(), held = hidKeysHeld(), up = hidKeysUp();
		touchPosition tp;
		hidTouchRead(&tp);
		if ((down & KEY_START) && update_state() != UP_INSTALLING) break; // never cut an install short

		// begin the frame first: it waits for the GPU, so input handlers may free textures safely
		C3D_FrameBegin(C3D_FRAME_SYNCDRAW);
		if (autotest) {
			at_frames++;
			bool thumbs_done = !loading && nposts > 0;
			for (int i = 0; i < nposts; i++) if (posts[i].tstate == T_NONE || posts[i].tstate == T_LOADING || posts[i].tstate == T_READY) thumbs_done = false;
			if (at_update) {
				// updater check: open the panel, install whatever is offered, dump the result
				UpState us = update_state();
				if (at_step == 0 && at_frames > 30) { open_update(); at_step = 30; at_frames = 0; }
				else if (at_step == 30 && us != UP_CHECKING && us != UP_IDLE && at_frames > 10) {
					at_log("update check: %s", update_message());
					at_dump("update_check");
					if (us == UP_AVAILABLE) { update_install(); at_step = 31; } else { at_log("done%s", ""); C3D_FrameEnd(0); break; }
					at_frames = 0;
				} else if (at_step == 31 && at_frames == 60 * 3) at_dump("update_progress");
				else if (at_step == 31 && (us == UP_DONE || us == UP_FAIL) && at_frames > 10) {
					at_log("update install: %s", update_message());
					at_dump("update_done");
					at_log("done%s", "");
					C3D_FrameEnd(0);
					break;
				}
			} else if (at_step == 0 && (thumbs_done || (!loading && !nposts) || at_frames > 60 * 90)) {
				at_log("grid: err='%s'", ui_err);
				at_dump("grid");
				if (!nposts) { C3D_FrameEnd(0); break; }
				request_suggest("alien wolf");
				at_step = 12; at_frames = 0;
			} else if (at_step == 12 && (sug_show || at_frames > 60 * 20)) {
				at_log("suggest: show=%s", sug_show ? "yes" : "no");
				at_dump("suggest");
				sug_show = false;
				open_tags();
				tsel = 1;
				at_step = 10; at_frames = 0;
			} else if (at_step == 10 && at_frames > 3) {
				at_dump("tags");
				mode = MODE_GRID;
				sel = 1;
				open_viewer(0);
				if (ntagbox) { snprintf(tmenu_tag, sizeof tmenu_tag, "%.*s", tagbox[0].len, tagbox[0].s); tmenu = true; }
				at_step = 11; at_frames = 0;
			} else if (at_step == 11 && at_frames > 3) {
				at_dump("tagmenu");
				tmenu = false;
				at_step = 1; at_frames = 0;
			} else if (at_step == 1 && at_frames > 2) {
				at_dump("view_loading");
				at_step = 2; at_frames = 0;
			} else if (at_step == 2 && (!view_loading || at_frames > 60 * 90)) {
				if (at_frames > 3) {
					at_log("view: err='%s'", view_err);
					at_dump("view");
					if (full_tex.ok) { fit_mode = false; zoom = 1; cx = full_tex.sub.width / 2.0f; cy = full_tex.sub.height / 2.0f; clamp_view(full_tex.sub.width, full_tex.sub.height); }
					at_step = 3; at_frames = 0;
				}
			} else if (at_step == 3 && at_frames > 3) {
				at_dump("zoom");
				int gi = -1;
				for (int i = 0; i < nposts; i++) if (post_is_gif(&posts[i])) { gi = i; break; }
				if (gi >= 0) { open_viewer(gi); at_log("gif: post %s", posts[gi].file); }
				else at_log("no gif post on this page%s", "");
				at_step = gi >= 0 ? 5 : 6; at_frames = 0;
			} else if (at_step == 5 && ((gif && gif_frames(gif) > 2 && at_frames > 60 * 2) || (!gif && !gif_loading) || at_frames > 60 * 120)) {
				char m[160];
				snprintf(m, sizeof m, "gif: frames=%d msg='%s'", gif_frames(gif), gif_msg);
				at_log("%s", m);
				at_dump("gif");
				at_step = 6; at_frames = 0;
			} else if (at_step == 6) {
				int vi = -1;
				for (int i = 0; i < nposts; i++) if (post_has_video(&posts[i])) { vi = i; break; }
				if (vi < 0) { at_log("no video post on this page%s", ""); at_log("done%s", ""); C3D_FrameEnd(0); break; }
				open_viewer(vi);
				start_video();
				at_log("video: start msg='%s'", vid_msg);
				at_step = 4; at_frames = 0;
			} else if (at_step == 4 && at_frames == 60 * 2 && video) {
				at_dump("video_buffering");
				char m[160];
				snprintf(m, sizeof m, "video: buffered=%d%% buffering=%d", (int)(video_buffered(video) * 100), video_buffering(video));
				at_log("%s", m);
			} else if (at_step == 4 && ((video && !video_buffering(video) && at_frames > 60 * 4) || video_failed(video) || (!video && !vid_loading) || at_frames > 60 * 120)) {
				char m[200];
				snprintf(m, sizeof m, "video: msg='%s' status='%s' buffered=%d%% pos=%.1f", vid_msg, video_status(video), (int)(video_buffered(video) * 100), video_position(video));
				at_log("%s", m);
				at_dump("video");
				at_log("done%s", "");
				C3D_FrameEnd(0);
				break;
			}
		}
		bool want_restart = false, want_keyboard = false, want_web = false, want_tag_kb = false;

		if (upd_open) {
			want_restart = update_input(down, tp);
		} else if (mode == MODE_TAGS) {
			layout_mytags();
			bool moved = false;
			if (nmytags) {
				if ((rep & KEY_RIGHT) && tsel + 1 < nmytags) { tsel++; moved = true; }
				if ((rep & KEY_LEFT) && tsel > 0) { tsel--; moved = true; }
				if (rep & (KEY_UP | KEY_DOWN)) {
					int target = mt_row[tsel] + ((rep & KEY_DOWN) ? 1 : -1), best = -1;
					float mid = mt_x[tsel] + mt_w[tsel] / 2, bd = 1e9f;
					for (int i = 0; i < nmytags; i++) {
						if (mt_row[i] != target) continue;
						float d = fabsf(mt_x[i] + mt_w[i] / 2 - mid);
						if (d < bd) { bd = d; best = i; }
					}
					if (best >= 0) { tsel = best; moved = true; }
				}
				if (down & KEY_A) mytag_activate(tsel);
			}
			if (moved) mytags_scroll_to_sel();
			if (down & KEY_X) tdel = !tdel;
			if (down & KEY_L) { for (int i = 0; i < nmytags; i++) mytags[i].st = MT_OFF; tags_changed = true; }
			if (down & KEY_Y) want_tag_kb = true;
			if (down & KEY_B) close_tags();
			else if (down & KEY_TOUCH) {
				if (hit(B_TOFF, tp)) { for (int i = 0; i < nmytags; i++) mytags[i].st = MT_OFF; tags_changed = true; }
				else if (hit(B_TDEL, tp)) tdel = !tdel;
				else if (hit(B_TSUG, tp)) { suggest_on = !suggest_on; save_settings(); }
				else if (hit(B_TDONE, tp)) close_tags();
				else if (hit(B_TADD, tp)) want_tag_kb = true;
				else if (hit(B_TTOG, tp)) mytag_activate(tsel);
				else if (tp.py >= MT_TOP && tp.py < MT_TOP + MT_VISIBLE * MT_ROW_H) {
					dragging = true;
					drag_start_y = tp.py;
					drag_start_scroll = tscroll;
				}
				last_touch = tp;
			}
			if (dragging && (held & KEY_TOUCH)) {
				int maxs = mt_rows > MT_VISIBLE ? mt_rows - MT_VISIBLE : 0;
				int ns = drag_start_scroll - (tp.py - drag_start_y) / MT_ROW_H;
				tscroll = ns < 0 ? 0 : ns > maxs ? maxs : ns;
				last_touch = tp;
			}
			if (dragging && (up & KEY_TOUCH)) {
				dragging = false;
				// a tap (not a drag) on a tag switches it (or deletes it in delete mode)
				if (abs(last_touch.py - drag_start_y) < 6 && tscroll == drag_start_scroll) {
					int r = (last_touch.py - MT_TOP) / MT_ROW_H + tscroll;
					for (int i = 0; i < nmytags; i++) {
						if (mt_row[i] == r && last_touch.px >= mt_x[i] && last_touch.px < mt_x[i] + mt_w[i]) {
							tsel = i;
							mytag_activate(i);
							break;
						}
					}
				}
			}
		} else if (mode == MODE_GRID) {
			if (nposts) {
				if (rep & KEY_RIGHT && sel + 1 < nposts) sel++;
				if (rep & KEY_LEFT && sel > 0) sel--;
				if (rep & KEY_DOWN && sel + COLS < nposts) sel += COLS;
				if (rep & KEY_UP && sel - COLS >= 0) sel -= COLS;
				if (down & KEY_A) open_viewer(sel);
			}
			if (down & KEY_Y) want_keyboard = true;
			if (down & KEY_B) { if (sug_show) sug_show = false; else open_tags(); }
			if (down & KEY_X) { rating_mode = (rating_mode + 1) & 3; page = 1; save_settings(); request_search(); }
			if (down & KEY_SELECT) { sort_mode = (sort_mode + 1) & 3; page = 1; save_settings(); request_search(); }
			if (down & KEY_L) change_page(-1);
			if (down & KEY_R) change_page(+1);
			if (down & KEY_TOUCH) {
				if (hit(B_UPD, tp)) open_update();
				else if (sug_show && suggestions_touch(tp)) {}
				else if (hit(B_SEARCH, tp)) want_keyboard = true;
				else if (hit(B_TAGS, tp)) open_tags();
				else if (hit(B_RATING, tp)) { rating_mode = (rating_mode + 1) & 3; page = 1; save_settings(); request_search(); }
				else if (hit(B_SORT, tp)) { sort_mode = (sort_mode + 1) & 3; page = 1; save_settings(); request_search(); }
				else if (hit(B_PREV, tp)) change_page(-1);
				else if (hit(B_NEXT, tp)) change_page(+1);
				else if (hit(B_OPEN, tp) && nposts) open_viewer(sel);
			}
		} else if (tmenu) {
			// tag menu over the viewer
			if (down & KEY_B) tmenu = false;
			else if (down & KEY_TOUCH) {
				if (hit(B_M_ONLY, tp)) { close_viewer(); new_search(tmenu_tag); }
				else if (hit(B_M_ADD, tp) || hit(B_M_HIDE, tp)) {
					mytag_add(tmenu_tag, hit(B_M_ADD, tp) ? MT_ON : MT_NOT);
					close_viewer();
					page = 1; sel = 0;
					save_settings();
					request_search();
				}
				else if (hit(B_M_SAVE, tp)) { mytag_add(tmenu_tag, -1); save_settings(); tmenu = false; }
				else if (hit(B_M_CANCEL, tp)) tmenu = false;
			}
		} else {
			if (down & KEY_B) close_viewer();
			else {
				// D-pad only: the circle pad is for moving a zoomed picture around
				if (rep & KEY_DRIGHT) {
					if (vsel + 1 < nposts) open_viewer(vsel + 1);
					else if (nposts == PER_PAGE && !loading) { open_after_load = 0; sel = 0; change_page(+1); }
				}
				if (rep & KEY_DLEFT) {
					if (vsel > 0) open_viewer(vsel - 1);
					else if (page > 1 && !loading) { open_after_load = PER_PAGE - 1; sel = PER_PAGE - 1; change_page(-1); }
				}
				if (rep & KEY_DDOWN && tag_scroll + TAG_VISIBLE < tag_rows) tag_scroll++;
				if (rep & KEY_DUP && tag_scroll > 0) tag_scroll--;
				bool vpost = post_has_video(&posts[vsel]);
				if (vpost && ((down & KEY_A) || ((down & KEY_TOUCH) && hit(B_FIT, tp)))) {
					if (video) video_toggle_pause(video);
					else if (!vid_loading) start_video();
				}
				if (full_tex.ok && !vpost && !video) {
					float fs = fit_scale();
					if (down & KEY_A) {
						if (fit_mode) { fit_mode = false; zoom = fs < 1 ? 1 : fs * 2; cx = full_tex.sub.width / 2.0f; cy = full_tex.sub.height / 2.0f; }
						else fit_mode = true;
					}
					if (rep & KEY_R) {
						if (fit_mode) { fit_mode = false; zoom = fs * 1.25f; cx = full_tex.sub.width / 2.0f; cy = full_tex.sub.height / 2.0f; }
						else if (zoom < 4) zoom *= 1.25f;
					}
					if (rep & KEY_L && !fit_mode) {
						zoom /= 1.25f;
						if (zoom <= fs * 1.01f) fit_mode = true;
					}
					if (!fit_mode) {
						circlePosition cp;
						hidCircleRead(&cp);
						if (abs(cp.dx) > 15) cx += cp.dx / 156.0f * 7 / zoom;
						if (abs(cp.dy) > 15) cy -= cp.dy / 156.0f * 7 / zoom;
						clamp_view(full_tex.sub.width, full_tex.sub.height);
					}
				}
				if (down & KEY_Y) want_keyboard = true;
				if (down & KEY_SELECT) want_web = true;
				if (down & KEY_TOUCH) {
					if (hit(B_BACK, tp)) close_viewer();
					else if (hit(B_FIT, tp) && full_tex.ok && !vpost) { fit_mode = !fit_mode; if (!fit_mode) { zoom = 1; cx = full_tex.sub.width / 2.0f; cy = full_tex.sub.height / 2.0f; clamp_view(full_tex.sub.width, full_tex.sub.height); } }
					else if (hit(B_WEB, tp)) want_web = true;
					else if (hit(B_VSEARCH, tp)) want_keyboard = true;
					else if (tp.py >= TAG_TOP && tp.py < TAG_TOP + TAG_VISIBLE * TAG_ROW_H) {
						dragging = true;
						drag_start_y = tp.py;
						drag_start_scroll = tag_scroll;
					}
					last_touch = tp;
				}
				if (dragging && (held & KEY_TOUCH)) {
					int ns = drag_start_scroll - (tp.py - drag_start_y) / TAG_ROW_H;
					if (ns > tag_rows - TAG_VISIBLE) ns = tag_rows - TAG_VISIBLE;
					if (ns < 0) ns = 0;
					tag_scroll = ns;
					last_touch = tp;
				}
				if (dragging && (up & KEY_TOUCH)) {
					dragging = false;
					// a tap (not a drag) on a tag opens the tag menu
					if (abs(last_touch.py - drag_start_y) < 6 && tag_scroll == drag_start_scroll) {
						int r = (last_touch.py - TAG_TOP) / TAG_ROW_H + tag_scroll;
						for (int i = 0; i < ntagbox; i++) {
							if (tagbox[i].row == r && last_touch.px >= tagbox[i].x && last_touch.px < tagbox[i].x + tagbox[i].w) {
								snprintf(tmenu_tag, sizeof tmenu_tag, "%.*s", tagbox[i].len > 90 ? 90 : tagbox[i].len, tagbox[i].s);
								tmenu = true;
								break;
							}
						}
					}
				}
			}
		}

		sync_with_worker();
		video_update(video);
		gif_update(gif);
		C2D_TextBufClear(g_tb);
		C2D_SceneBegin(top);
		g_target = top;
		if (mode == MODE_VIEW && vsel < nposts) draw_top_view(); else if (mode == MODE_TAGS) draw_top_tags(); else draw_top_grid();
		C2D_SceneBegin(bot);
		g_target = bot;
		if (mode == MODE_VIEW && vsel < nposts) draw_bottom_view(); else if (mode == MODE_TAGS) draw_bottom_tags(); else draw_bottom_grid();
		if (upd_open) draw_update();
		C3D_FrameEnd(0);

		if (want_restart) break;
		if (want_tag_kb) add_tags_keyboard();
		if (want_keyboard) {
			if (mode == MODE_VIEW) close_viewer();
			open_keyboard();
		}
		if (want_web && mode == MODE_VIEW && vsel < nposts) open_in_browser(posts[vsel].id);
	}

	quitting = true;
	LightLock_Lock(&L);
	search_gen++; full_gen++; view_gen++; vid_gen++; gif_gen++; sug_gen++; pre_gen++;
	LightLock_Unlock(&L);
	LightEvent_Signal(&wake);
	LightEvent_Pulse(&twake);
	LightEvent_Signal(&vwake);
	video_close(video);
	video = NULL;
	gif_close(gif);
	gif = NULL;
	if (th) { threadJoin(th, U64_MAX); threadFree(th); }
	for (int i = 0; i < THUMB_THREADS; i++) if (tth[i]) { threadJoin(tth[i], U64_MAX); threadFree(tth[i]); }
	if (vth) { threadJoin(vth, U64_MAX); threadFree(vth); }
	vstream_release(vid_stream);
	free(gif_data);
	img_free(&pre_full);
	img_free(&pre_fit);
	update_exit();
	net_exit();
	video_audio_exit();

	for (int i = 0; i < PER_PAGE; i++) gtex_free(&thumbs[i]);
	gtex_free(&full_tex);
	gtex_free(&fit_tex);
	api_free_posts(posts, nposts);
	api_free_posts(res_posts, res_count);
	img_free(&full_px);
	img_free(&fit_px);
	C2D_TextBufDelete(g_tb);
	C2D_Fini();
	C3D_Fini();
	romfsExit();
	gfxExit();
	return 0;
}
