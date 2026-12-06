#include "image.h"
#include <png.h>
#include <stdlib.h>
#include <string.h>
#include <turbojpeg.h>

void img_free(Pixels *p)
{
	free(p->px);
	p->px = NULL;
	p->w = p->h = 0;
}

static bool downscale(const u32 *src, int sw, int sh, int dw, int dh, Pixels *out)
{
	u32 *dst = malloc((size_t)dw * dh * 4);
	if (!dst) return false;
	for (int y = 0; y < dh; y++) {
		int y0 = y * sh / dh, y1 = (y + 1) * sh / dh;
		if (y1 <= y0) y1 = y0 + 1;
		for (int x = 0; x < dw; x++) {
			int x0 = x * sw / dw, x1 = (x + 1) * sw / dw;
			if (x1 <= x0) x1 = x0 + 1;
			u32 a = 0, b = 0, g = 0, r = 0, n = 0;
			for (int yy = y0; yy < y1; yy++) {
				const u8 *p = (const u8 *)(src + (size_t)yy * sw + x0);
				for (int xx = x0; xx < x1; xx++, p += 4) {
					a += p[0]; b += p[1]; g += p[2]; r += p[3]; n++;
				}
			}
			u8 *d = (u8 *)(dst + (size_t)y * dw + x);
			d[0] = a / n; d[1] = b / n; d[2] = g / n; d[3] = r / n;
		}
	}
	out->px = dst; out->w = dw; out->h = dh;
	return true;
}

bool img_fit(const Pixels *src, int maxw, int maxh, Pixels *out)
{
	int w = src->w, h = src->h;
	if (w > maxw || h > maxh) {
		float s = (float)maxw / w;
		if ((float)maxh / h < s) s = (float)maxh / h;
		w = (int)(src->w * s + 0.5f); h = (int)(src->h * s + 0.5f);
		if (w < 1) w = 1;
		if (h < 1) h = 1;
		return downscale(src->px, src->w, src->h, w, h, out);
	}
	out->px = malloc((size_t)w * h * 4);
	if (!out->px) return false;
	memcpy(out->px, src->px, (size_t)w * h * 4);
	out->w = w; out->h = h;
	return true;
}

static bool shrink_to(Pixels *p, int maxdim)
{
	if (p->w <= maxdim && p->h <= maxdim) return true;
	Pixels s;
	if (!img_fit(p, maxdim, maxdim, &s)) return false;
	img_free(p);
	*p = s;
	return true;
}

static bool decode_jpeg(const u8 *data, size_t len, int maxdim, Pixels *out)
{
	tjhandle tj = tjInitDecompress();
	if (!tj) return false;
	int w, h, ss, cs;
	bool ok = false;
	if (tjDecompressHeader3(tj, data, len, &w, &h, &ss, &cs) == 0 && w > 0 && h > 0) {
		int n;
		tjscalingfactor *sf = tjGetScalingFactors(&n);
		int bw = TJSCALED(w, sf[n - 1]), bh = TJSCALED(h, sf[n - 1]); // smallest
		for (int i = 0; i < n; i++) {
			if (sf[i].num > sf[i].denom) continue;
			int sw = TJSCALED(w, sf[i]), sh = TJSCALED(h, sf[i]);
			if (sw <= maxdim && sh <= maxdim && sw * sh > bw * bh) { bw = sw; bh = sh; }
		}
		if ((size_t)bw * bh <= 4u * 1024 * 1024) {
			u32 *px = malloc((size_t)bw * bh * 4);
			if (px && tjDecompress2(tj, data, len, (u8 *)px, bw, 0, bh, TJPF_ABGR,
			                        TJFLAG_FASTDCT | TJFLAG_FASTUPSAMPLE) == 0) {
				out->px = px; out->w = bw; out->h = bh;
				ok = shrink_to(out, maxdim);
			} else {
				free(px);
			}
		}
	}
	tjDestroy(tj);
	return ok;
}

static bool decode_png(const u8 *data, size_t len, int maxdim, Pixels *out)
{
	png_image im;
	memset(&im, 0, sizeof im);
	im.version = PNG_IMAGE_VERSION;
	if (!png_image_begin_read_from_memory(&im, data, len)) return false;
	if ((size_t)im.width * im.height > 3u * 1024 * 1024) { png_image_free(&im); return false; }
	im.format = PNG_FORMAT_ABGR;
	u32 *px = malloc(PNG_IMAGE_SIZE(im));
	if (!px) { png_image_free(&im); return false; }
	if (!png_image_finish_read(&im, NULL, px, 0, NULL)) { free(px); return false; }
	out->px = px; out->w = im.width; out->h = im.height;
	return shrink_to(out, maxdim);
}

bool img_decode(const u8 *data, size_t len, int maxdim, Pixels *out)
{
	memset(out, 0, sizeof *out);
	if (len > 3 && data[0] == 0xFF && data[1] == 0xD8) return decode_jpeg(data, len, maxdim, out);
	if (len > 8 && !memcmp(data, "\x89PNG", 4)) return decode_png(data, len, maxdim, out);
	return false;
}
