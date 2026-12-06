// Minimal ISO-BMFF (MP4) reader: finds the H.264 video track and the AAC audio track and
// builds per-sample offset/size/time tables. Enough for e621's 480p MP4 samples.
#include "mp4.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static u32 be32(const u8 *p) { return (u32)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }
static u16 be16(const u8 *p) { return p[0] << 8 | p[1]; }
static u64 be64(const u8 *p) { return (u64)be32(p) << 32 | be32(p + 4); }

typedef struct {
	u32 handler, timescale;
	u64 duration;
	// stsd
	bool avc, aac;
	int width, height, nal_len;
	const u8 *sps[4], *pps[4];
	u16 sps_len[4], pps_len[4];
	int nsps, npps;
	int a_object, a_rate, a_chans;
	// sample tables (point into the file)
	const u8 *stts, *stsc, *stsz, *stco;
	bool co64;
} Trak;

// Iterates boxes in [p, end); returns the next box or NULL.
static const u8 *box(const u8 *p, const u8 *end, u32 *type, const u8 **body, const u8 **bend)
{
	if (end - p < 8) return NULL;
	u64 size = be32(p);
	*type = be32(p + 4);
	const u8 *b = p + 8;
	if (size == 1) {
		if (end - p < 16) return NULL;
		size = be64(p + 8);
		b = p + 16;
	} else if (size == 0) {
		size = end - p;
	}
	if (size < (u64)(b - p) || size > (u64)(end - p)) return NULL;
	*body = b;
	*bend = p + size;
	return p + size;
}

#define T(a, b, c, d) ((u32)(a) << 24 | (b) << 16 | (c) << 8 | (d))

static int desc_len(const u8 **p, const u8 *end)
{
	int n = 0;
	for (int i = 0; i < 4 && *p < end; i++) {
		u8 c = *(*p)++;
		n = n << 7 | (c & 0x7f);
		if (!(c & 0x80)) break;
	}
	return n;
}

static void parse_esds(const u8 *p, const u8 *end, Trak *t)
{
	p += 4; // version/flags
	while (p + 2 < end) {
		u8 tag = *p++;
		int len = desc_len(&p, end);
		if (tag == 0x03) {        // ES_Descriptor
			if (p + 3 > end) return;
			u8 flags = p[2];
			p += 3;
			if (flags & 0x80) p += 2;
			if (flags & 0x40) p += 1 + (p < end ? *p : 0);
			if (flags & 0x20) p += 2;
			continue;             // children follow
		}
		if (tag == 0x04) {        // DecoderConfigDescriptor
			p += 13;
			continue;
		}
		if (tag == 0x05 && len >= 2 && p + len <= end) { // AudioSpecificConfig
			u32 bits = be16(p);
			int obj = bits >> 11, fi = (bits >> 7) & 15, ch = (bits >> 3) & 15;
			static const int rates[] = { 96000, 88200, 64000, 48000, 44100, 32000, 24000, 22050, 16000, 12000, 11025, 8000, 7350 };
			t->a_object = obj;
			t->a_rate = fi < 13 ? rates[fi] : 0;
			t->a_chans = ch;
			return;
		}
		p += len;
	}
}

static void parse_stsd(const u8 *p, const u8 *end, Trak *t)
{
	if (end - p < 16) return;
	p += 8; // version/flags + entry count
	u32 type;
	const u8 *b, *be;
	if (!box(p, end, &type, &b, &be)) return;
	if (type == T('a', 'v', 'c', '1') || type == T('a', 'v', 'c', '3')) {
		if (be - b < 78) return;
		t->avc = true;
		t->width = be16(b + 24);
		t->height = be16(b + 26);
		const u8 *c = b + 78, *n;
		const u8 *cb, *ce;
		while ((n = box(c, be, &type, &cb, &ce))) {
			if (type == T('a', 'v', 'c', 'C') && ce - cb >= 7) {
				t->nal_len = (cb[4] & 3) + 1;
				int ns = cb[5] & 31;
				const u8 *q = cb + 6;
				for (int i = 0; i < ns && q + 2 <= ce; i++) {
					u16 l = be16(q);
					if (q + 2 + l > ce) break;
					if (t->nsps < 4) { t->sps[t->nsps] = q + 2; t->sps_len[t->nsps++] = l; }
					q += 2 + l;
				}
				if (q < ce) {
					int np = *q++;
					for (int i = 0; i < np && q + 2 <= ce; i++) {
						u16 l = be16(q);
						if (q + 2 + l > ce) break;
						if (t->npps < 4) { t->pps[t->npps] = q + 2; t->pps_len[t->npps++] = l; }
						q += 2 + l;
					}
				}
			}
			c = n;
		}
	} else if (type == T('m', 'p', '4', 'a')) {
		if (be - b < 28) return;
		t->aac = true;
		t->a_chans = be16(b + 16);
		t->a_rate = be16(b + 24);
		const u8 *c = b + 28, *n;
		const u8 *cb, *ce;
		while ((n = box(c, be, &type, &cb, &ce))) {
			if (type == T('e', 's', 'd', 's')) parse_esds(cb, ce, t);
			c = n;
		}
	}
}

static void walk(const u8 *p, const u8 *end, Trak *t)
{
	u32 type;
	const u8 *b, *be, *n;
	while ((n = box(p, end, &type, &b, &be))) {
		switch (type) {
		case T('m', 'd', 'i', 'a'): case T('m', 'i', 'n', 'f'): case T('s', 't', 'b', 'l'):
			walk(b, be, t);
			break;
		case T('m', 'd', 'h', 'd'):
			if (be - b >= 24 && b[0] == 0) { t->timescale = be32(b + 12); t->duration = be32(b + 16); }
			else if (be - b >= 36) { t->timescale = be32(b + 20); t->duration = be64(b + 24); }
			break;
		case T('h', 'd', 'l', 'r'):
			if (be - b >= 12) t->handler = be32(b + 8);
			break;
		case T('s', 't', 's', 'd'): parse_stsd(b, be, t); break;
		case T('s', 't', 't', 's'): t->stts = b; break;
		case T('s', 't', 's', 'c'): t->stsc = b; break;
		case T('s', 't', 's', 'z'): t->stsz = b; break;
		case T('s', 't', 'c', 'o'): t->stco = b; t->co64 = false; break;
		case T('c', 'o', '6', '4'): t->stco = b; t->co64 = true; break;
		}
		p = n;
	}
}

// Builds the sample table. Bounds of the table boxes were checked by box(); counts are
// validated against the file length.
static bool build(const u8 *data, size_t len, const Trak *t, Mp4Track *out)
{
	if (!t->stts || !t->stsc || !t->stsz || !t->stco || !t->timescale) return false;
	u32 fixed = be32(t->stsz + 4), n = be32(t->stsz + 8);
	if (!n || n > 1000000) return false;
	if (!fixed && (size_t)(t->stsz + 12 - data) + (size_t)n * 4 > len) return false;
	out->n = n;
	out->timescale = t->timescale;
	out->off = calloc(n, 4);
	out->size = calloc(n, 4);
	out->dts = calloc(n, 8);
	if (!out->off || !out->size || !out->dts) return false;
	for (u32 i = 0; i < n; i++) out->size[i] = fixed ? fixed : be32(t->stsz + 12 + i * 4);

	// stts -> dts
	u32 ne = be32(t->stts + 4), s = 0;
	u64 time = 0;
	for (u32 e = 0; e < ne && s < n; e++) {
		u32 cnt = be32(t->stts + 8 + e * 8), d = be32(t->stts + 12 + e * 8);
		for (u32 k = 0; k < cnt && s < n; k++) { out->dts[s++] = time; time += d; }
	}
	while (s < n) out->dts[s++] = time;

	// stsc + stco -> offsets
	u32 nchunks = be32(t->stco + 4), nsc = be32(t->stsc + 4);
	s = 0;
	for (u32 e = 0; e < nsc && s < n; e++) {
		u32 first = be32(t->stsc + 8 + e * 12), per = be32(t->stsc + 12 + e * 12);
		u32 last = e + 1 < nsc ? be32(t->stsc + 8 + (e + 1) * 12) - 1 : nchunks;
		for (u32 c = first; c <= last && c >= 1 && c <= nchunks && s < n; c++) {
			u64 off = t->co64 ? be64(t->stco + 8 + (c - 1) * 8) : be32(t->stco + 8 + (c - 1) * 4);
			for (u32 k = 0; k < per && s < n; k++) {
				out->off[s] = (u32)off;
				off += out->size[s];
				s++;
			}
		}
	}
	for (u32 i = 0; i < n; i++)
		if ((u64)out->off[i] + out->size[i] > len) { out->n = i; break; }
	return out->n > 0;
}

static void free_track(Mp4Track *t)
{
	free(t->off); free(t->size); free(t->dts);
	memset(t, 0, sizeof *t);
}

void mp4_free(Mp4 *m)
{
	free_track(&m->v);
	free_track(&m->a);
}

bool mp4_parse(const u8 *data, size_t len, Mp4 *m, char *err, size_t errlen)
{
	memset(m, 0, sizeof *m);
	const u8 *p = data, *end = data + len, *b, *be, *n;
	u32 type;
	const u8 *moov = NULL, *moov_end = NULL;
	while ((n = box(p, end, &type, &b, &be))) {
		if (type == T('m', 'o', 'o', 'v')) { moov = b; moov_end = be; }
		p = n;
	}
	if (!moov) { snprintf(err, errlen, "Not a playable MP4 (no moov)"); return false; }
	p = moov;
	while ((n = box(p, moov_end, &type, &b, &be))) {
		if (type == T('t', 'r', 'a', 'k')) {
			Trak t;
			memset(&t, 0, sizeof t);
			walk(b, be, &t);
			if (t.handler == T('v', 'i', 'd', 'e') && t.avc && !m->has_video && build(data, len, &t, &m->v)) {
				m->has_video = true;
				m->width = t.width; m->height = t.height; m->nal_len = t.nal_len ? t.nal_len : 4;
				memcpy(m->sps, t.sps, sizeof t.sps); memcpy(m->sps_len, t.sps_len, sizeof t.sps_len); m->nsps = t.nsps;
				memcpy(m->pps, t.pps, sizeof t.pps); memcpy(m->pps_len, t.pps_len, sizeof t.pps_len); m->npps = t.npps;
				double d = (double)t.duration / t.timescale;
				if (d > m->duration) m->duration = d;
			} else if (t.handler == T('s', 'o', 'u', 'n') && t.aac && !m->has_audio && build(data, len, &t, &m->a)) {
				m->has_audio = true;
				m->a_object = t.a_object ? t.a_object : 2;
				m->a_rate = t.a_rate; m->a_chans = t.a_chans;
				double d = (double)t.duration / t.timescale;
				if (d > m->duration) m->duration = d;
			}
		}
		p = n;
	}
	if (!m->has_video) { snprintf(err, errlen, "No H.264 video track"); mp4_free(m); return false; }
	return true;
}

size_t mp4_header_need(const u8 *data, size_t have)
{
	size_t off = 0;
	while (off + 8 <= have) {
		u64 size = be32(data + off);
		u32 type = be32(data + off + 4);
		if (size == 1) {
			if (off + 16 > have) return 0;
			size = be64(data + off + 8);
		}
		if (type == T('m', 'o', 'o', 'v')) return size >= 8 ? (size_t)(off + size) : MP4_NEED_ALL;
		if (type == T('m', 'd', 'a', 't') || size < 8) return MP4_NEED_ALL; // index at the end of the file
		off += size;
	}
	return 0;
}
