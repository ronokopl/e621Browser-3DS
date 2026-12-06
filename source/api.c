#include "api.h"
#include <jansson.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// Walks "a.b.c" through nested objects.
static json_t *jpath(json_t *o, const char *path)
{
	char key[64];
	while (o && *path) {
		const char *dot = strchr(path, '.');
		size_t n = dot ? (size_t)(dot - path) : strlen(path);
		if (n >= sizeof key) return NULL;
		memcpy(key, path, n);
		key[n] = 0;
		o = json_is_object(o) ? json_object_get(o, key) : NULL;
		path += n + (dot ? 1 : 0);
	}
	return o;
}

static const char *jstr(json_t *o, const char *a, const char *b)
{
	json_t *v = jpath(o, a);
	if (!json_is_string(v) && b) v = jpath(o, b);
	return json_is_string(v) ? json_string_value(v) : "";
}

static int jint(json_t *o, const char *a, const char *b)
{
	json_t *v = jpath(o, a);
	if (!json_is_number(v) && b) v = jpath(o, b);
	return json_is_number(v) ? (int)json_number_value(v) : 0;
}

static void copy(char *dst, size_t cap, const char *s)
{
	snprintf(dst, cap, "%s", s ? s : "");
}

// Tags are either a flat array (current API) or {category: [..]} (classic API).
static void parse_tags(json_t *tags, Post *p)
{
	size_t total = 1;
	json_t *v, *t;
	size_t i;
	const char *k;
	static const char *order[] = { "artist", "copyright", "character", "species", "general", "meta", "lore", "invalid", NULL };

	if (json_is_array(tags)) {
		json_array_foreach(tags, i, t) if (json_is_string(t)) total += strlen(json_string_value(t)) + 1;
	} else if (json_is_object(tags)) {
		json_object_foreach(tags, k, v) json_array_foreach(v, i, t) if (json_is_string(t)) total += strlen(json_string_value(t)) + 1;
	}
	p->tags = malloc(total);
	if (!p->tags) return;
	char *w = p->tags;
	*w = 0;
#define ADD(str) do { size_t L = strlen(str); memcpy(w, str, L); w[L] = '\n'; w += L + 1; *w = 0; p->ntags++; } while (0)
	if (json_is_array(tags)) {
		json_array_foreach(tags, i, t) if (json_is_string(t)) ADD(json_string_value(t));
	} else if (json_is_object(tags)) {
		for (int c = 0; order[c]; c++) {
			json_t *arr = json_object_get(tags, order[c]);
			json_array_foreach(arr, i, t) if (json_is_string(t)) ADD(json_string_value(t));
		}
		json_t *art = json_array_get(json_object_get(tags, "artist"), 0);
		if (json_is_string(art)) copy(p->artist, sizeof p->artist, json_string_value(art));
	}
#undef ADD
}

// Picks an H.264 MP4: the 480p sample, else the full-size MP4 variant (current API), or the
// classic API's sample.alternates["480p"].urls.
static void parse_video(json_t *o, Post *p)
{
	static const char *paths[][4] = {
		{ "files.video.samples.480p.url", "files.video.samples.480p.width", "files.video.samples.480p.height", "files.video.samples.480p.size" },
		{ "files.video.variants.mp4.url", "files.video.variants.mp4.width", "files.video.variants.mp4.height", "files.video.variants.mp4.size" },
	};
	for (int i = 0; i < 2; i++) {
		const char *u = jstr(o, paths[i][0], NULL);
		if (!u[0]) continue;
		copy(p->video, sizeof p->video, u);
		p->vwidth = jint(o, paths[i][1], NULL);
		p->vheight = jint(o, paths[i][2], NULL);
		p->vsize = jint(o, paths[i][3], NULL);
		return;
	}
	json_t *alt = jpath(o, "sample.alternates.480p");
	json_t *urls = json_object_get(alt, "urls");
	size_t k;
	json_t *u;
	json_array_foreach(urls, k, u) {
		const char *s = json_is_string(u) ? json_string_value(u) : "";
		size_t L = strlen(s);
		if (L > 4 && !strcmp(s + L - 4, ".mp4")) {
			copy(p->video, sizeof p->video, s);
			p->vwidth = jint(alt, "width", NULL);
			p->vheight = jint(alt, "height", NULL);
			return;
		}
	}
}

int api_parse_posts(const char *json, size_t len, Post **out, char *err, size_t errlen)
{
	json_error_t je;
	json_t *root = json_loadb(json, len, 0, &je);
	*out = NULL;
	if (!root) { snprintf(err, errlen, "Bad reply from e621 (%.40s)", je.text); return -1; }
	json_t *arr = json_is_array(root) ? root : json_object_get(root, "posts");
	if (!json_is_array(arr)) {
		api_error_message(json, len, 200, err, errlen);
		json_decref(root);
		return -1;
	}
	int n = (int)json_array_size(arr);
	Post *ps = calloc(n ? n : 1, sizeof(Post));
	if (!ps) { json_decref(root); snprintf(err, errlen, "Out of memory"); return -1; }
	for (int i = 0; i < n; i++) {
		json_t *o = json_array_get(arr, i);
		Post *p = &ps[i];
		p->id = jint(o, "id", NULL);
		const char *r = jstr(o, "rating", NULL);
		p->rating = r[0] ? r[0] : '?';
		copy(p->ext, sizeof p->ext, jstr(o, "files.meta.ext", "file.ext"));
		p->width = jint(o, "files.original.width", "file.width");
		p->height = jint(o, "files.original.height", "file.height");
		p->size = jint(o, "files.meta.size", "file.size");
		p->score = jint(o, "stats.score.total", "score.total");
		p->favs = jint(o, "stats.fav_count", "fav_count");
		copy(p->preview, sizeof p->preview, jstr(o, "files.preview.jpg", "preview.url"));
		copy(p->sample, sizeof p->sample, jstr(o, "files.sample.jpg", "sample.url"));
		copy(p->file, sizeof p->file, jstr(o, "files.original.url", "file.url"));
		parse_video(o, p);
		copy(p->uploader, sizeof p->uploader, jstr(o, "uploader_name", NULL));
		parse_tags(json_object_get(o, "tags"), p);
		p->tstate = T_NONE;
	}
	json_decref(root);
	*out = ps;
	return n;
}

void api_free_posts(Post *p, int n)
{
	if (!p) return;
	for (int i = 0; i < n; i++) {
		free(p[i].tags);
		img_free(&p[i].tpx);
	}
	free(p);
}

void api_error_message(const char *json, size_t len, int http, char *err, size_t errlen)
{
	json_t *root = json_loadb(json, len, 0, NULL);
	const char *m = root ? jstr(root, "message", "reason") : "";
	if (m[0]) snprintf(err, errlen, "e621: %s", m);
	else if (http == 403) snprintf(err, errlen, "e621 refused the request (HTTP 403)");
	else if (http == 429 || http == 503) snprintf(err, errlen, "e621 is busy, try again (HTTP %d)", http);
	else snprintf(err, errlen, "Unexpected reply (HTTP %d)", http);
	if (root) json_decref(root);
}

void api_urlencode(char *dst, size_t cap, const char *s)
{
	size_t n = strlen(dst);
	static const char hex[] = "0123456789ABCDEF";
	for (; *s && n + 4 < cap; s++) {
		unsigned char c = *s;
		if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || strchr("-_.~", c))
			dst[n++] = c;
		else if (c == ' ')
			dst[n++] = '+';
		else {
			dst[n++] = '%'; dst[n++] = hex[c >> 4]; dst[n++] = hex[c & 15];
		}
	}
	dst[n] = 0;
}

bool api_is_video(const Post *p)
{
	return !strcmp(p->ext, "webm") || !strcmp(p->ext, "mp4") || !strcmp(p->ext, "swf");
}

const char *api_view_url(const Post *p)
{
	if (p->sample[0]) {
		size_t n = strlen(p->sample);
		// a GIF's "sample" may be the GIF itself: show the preview until the animation is loaded
		if (!(n > 4 && !strcmp(p->sample + n - 4, ".gif"))) return p->sample;
	}
	if (!strcmp(p->ext, "gif")) return p->preview;
	if ((!strcmp(p->ext, "jpg") || !strcmp(p->ext, "png")) && p->file[0] && p->size < 8 * 1024 * 1024)
		return p->file;
	return p->preview;
}

// Tag autocomplete: e621's [{name, post_count, antecedent_name}] or rule34's [{label: "tag (123)", value}].
int api_parse_suggest(const char *json, size_t len, Suggest *out, int max)
{
	json_t *root = json_loadb(json, len, 0, NULL);
	if (!json_is_array(root)) { if (root) json_decref(root); return 0; }
	int n = 0;
	size_t i;
	json_t *o;
	json_array_foreach(root, i, o) {
		if (n >= max) break;
		const char *name = jstr(o, "name", "value");
		if (!name[0]) continue;
		json_t *alias = json_object_get(o, "antecedent_name");
		if (json_is_string(alias)) continue; // "x is an alias of y": y shows up on its own
		int count = jint(o, "post_count", NULL);
		const char *label = jstr(o, "label", NULL);
		const char *paren = strrchr(label, '(');
		if (!count && paren) count = atoi(paren + 1);
		copy(out[n].name, sizeof out[n].name, name);
		out[n].count = count;
		n++;
	}
	json_decref(root);
	return n;
}
