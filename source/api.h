#pragma once
#include "image.h"

enum { T_NONE, T_LOADING, T_READY, T_DONE, T_FAIL };

typedef struct {
	int id;
	char rating;          // 's', 'q', 'e'
	char ext[8];
	int width, height, size;
	int score, favs;
	char preview[200], sample[200], file[200];
	char video[200];      // H.264 MP4 (480p sample if there is one), empty if none
	int vwidth, vheight, vsize;
	char uploader[40], artist[64];
	char *tags;           // tags separated by '\n'
	int ntags;
	// thumbnail state, written by the worker thread under the lock
	int tstate;
	Pixels tpx;
} Post;

#define API_BASE "https://e621.net"

// Parses /posts.json. Returns the number of posts (>= 0) or -1 with err filled.
int api_parse_posts(const char *json, size_t len, Post **out, char *err, size_t errlen);
void api_free_posts(Post *p, int n);
// Best-effort error message from an error response body.
void api_error_message(const char *json, size_t len, int http, char *err, size_t errlen);
// Appends s to dst URL-encoded (space becomes '+').
void api_urlencode(char *dst, size_t cap, const char *s);
// The URL to show in the viewer: sample JPEG if present, else a small enough original, else the preview.
const char *api_view_url(const Post *p);
bool api_is_video(const Post *p);

typedef struct { char name[64]; int count; } Suggest;
// Parses a tag autocomplete reply. Returns how many suggestions were filled.
int api_parse_suggest(const char *json, size_t len, Suggest *out, int max);
#define API_SUGGEST_URL API_BASE "/tags/autocomplete.json?expiry=7&search%5Bname_matches%5D="
