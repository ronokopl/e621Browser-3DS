// libcurl + mbedTLS over the 3DS socket service. The console's own SSL module can't talk
// to e621's image server (it only offers modern ECDSA/GCM TLS), so TLS is done in-app.
// Each thread that downloads gets its own Net (curl handle), so the connection (and its
// TLS session) is kept open between requests and several downloads can run at once.
#include "net.h"
#include <curl/curl.h>
#include <malloc.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SOC_SIZE 0x200000
#define USER_AGENT "e621-3ds-browser/1.0 (Nintendo 3DS homebrew client)"
#define MAX_BODY (40u << 20)

struct Net { CURL *h; };

static u32 *soc_buf;
static volatile bool *quitp;
static CURLSH *share;
static LightLock share_lock[CURL_LOCK_DATA_LAST];

typedef struct {
	volatile int *gen; int want; volatile u32 *now, *total;
	NetSink sink; void *user; CURL *h; bool got_total;
} Prog;

static void lock_cb(CURL *h, curl_lock_data d, curl_lock_access a, void *u) { (void)h; (void)a; (void)u; LightLock_Lock(&share_lock[d]); }
static void unlock_cb(CURL *h, curl_lock_data d, void *u) { (void)h; (void)u; LightLock_Unlock(&share_lock[d]); }

bool net_init(volatile bool *quit_flag)
{
	quitp = quit_flag;
	soc_buf = memalign(0x1000, SOC_SIZE);
	if (!soc_buf || R_FAILED(socInit(soc_buf, SOC_SIZE)))
		return false;
	sslcInit(0); // mbedTLS gets its entropy from sslcGenerateRandomData
	if (curl_global_init(CURL_GLOBAL_DEFAULT) != CURLE_OK) return false;
	// share DNS results and TLS sessions between the handles (TLS resumption skips most of a handshake)
	for (int i = 0; i < CURL_LOCK_DATA_LAST; i++) LightLock_Init(&share_lock[i]);
	share = curl_share_init();
	if (share) {
		curl_share_setopt(share, CURLSHOPT_LOCKFUNC, lock_cb);
		curl_share_setopt(share, CURLSHOPT_UNLOCKFUNC, unlock_cb);
		curl_share_setopt(share, CURLSHOPT_SHARE, CURL_LOCK_DATA_DNS);
		curl_share_setopt(share, CURLSHOPT_SHARE, CURL_LOCK_DATA_SSL_SESSION);
	}
	return true;
}

void net_exit(void)
{
	if (share) curl_share_cleanup(share);
	share = NULL;
	curl_global_cleanup();
	sslcExit();
	socExit();
	free(soc_buf);
}

static size_t on_write(char *p, size_t sz, size_t n, void *user)
{
	Prog *pr = user;
	size_t k = sz * n;
	if (!pr->got_total && pr->total) {
		curl_off_t cl = -1;
		curl_easy_getinfo(pr->h, CURLINFO_CONTENT_LENGTH_DOWNLOAD_T, &cl);
		if (cl > 0) *pr->total = (u32)cl;
		pr->got_total = true;
	}
	if (pr->gen && *pr->gen != pr->want) return 0;
	return pr->sink(pr->user, (const u8 *)p, k, pr->total ? *pr->total : 0) == k ? k : 0;
}

static int on_progress(void *user, curl_off_t dltotal, curl_off_t dlnow, curl_off_t ut, curl_off_t un)
{
	Prog *p = user;
	(void)ut; (void)un;
	if (p->now) { *p->now = (u32)dlnow; if (dltotal > 0) *p->total = (u32)dltotal; }
	if (quitp && *quitp) return 1;
	if (p->gen && *p->gen != p->want) return 1;
	return 0;
}

Net *net_new(void)
{
	Net *n = calloc(1, sizeof *n);
	if (!n) return NULL;
	CURL *h = n->h = curl_easy_init();
	if (!h) { free(n); return NULL; }
	curl_easy_setopt(h, CURLOPT_USERAGENT, USER_AGENT);
	curl_easy_setopt(h, CURLOPT_FOLLOWLOCATION, 1L);
	curl_easy_setopt(h, CURLOPT_MAXREDIRS, 5L);
	curl_easy_setopt(h, CURLOPT_CAINFO, "romfs:/cacert.pem");
	curl_easy_setopt(h, CURLOPT_ACCEPT_ENCODING, "");
	curl_easy_setopt(h, CURLOPT_CONNECTTIMEOUT, 20L);
	curl_easy_setopt(h, CURLOPT_LOW_SPEED_LIMIT, 64L);
	curl_easy_setopt(h, CURLOPT_LOW_SPEED_TIME, 30L);
	curl_easy_setopt(h, CURLOPT_BUFFERSIZE, 256L * 1024);
	curl_easy_setopt(h, CURLOPT_TCP_NODELAY, 1L);
	curl_easy_setopt(h, CURLOPT_TCP_KEEPALIVE, 1L);
	curl_easy_setopt(h, CURLOPT_DNS_CACHE_TIMEOUT, 3600L);
	curl_easy_setopt(h, CURLOPT_NOSIGNAL, 1L);
	curl_easy_setopt(h, CURLOPT_NOPROGRESS, 0L);
	curl_easy_setopt(h, CURLOPT_XFERINFOFUNCTION, on_progress);
	curl_easy_setopt(h, CURLOPT_WRITEFUNCTION, on_write);
	if (share) curl_easy_setopt(h, CURLOPT_SHARE, share);
	return n;
}

void net_free(Net *n)
{
	if (!n) return;
	curl_easy_cleanup(n->h);
	free(n);
}

int net_fetch(Net *n, const char *url, NetSink sink, void *user, volatile int *gen, int want,
              volatile u32 *now, volatile u32 *total, char *err, size_t errlen)
{
	if (!n) { snprintf(err, errlen, "curl init failed"); return -1; }
	u32 dummy_now = 0, dummy_total = 0;
	Prog prog = { gen, want, now ? now : &dummy_now, total ? total : &dummy_total, sink, user, n->h, false };
	*prog.now = 0; *prog.total = 0;
	curl_easy_setopt(n->h, CURLOPT_URL, url);
	curl_easy_setopt(n->h, CURLOPT_WRITEDATA, &prog);
	curl_easy_setopt(n->h, CURLOPT_XFERINFODATA, &prog);
	CURLcode rc = curl_easy_perform(n->h);
	if (rc != CURLE_OK) {
		bool cancelled = rc == CURLE_ABORTED_BY_CALLBACK || (rc == CURLE_WRITE_ERROR && gen && *gen != want);
		snprintf(err, errlen, "%s", cancelled ? "cancelled" : rc == CURLE_WRITE_ERROR ? "Not enough memory" : curl_easy_strerror(rc));
		return -(int)rc;
	}
	long code = 0;
	curl_easy_getinfo(n->h, CURLINFO_RESPONSE_CODE, &code);
	return (int)code;
}

static size_t buf_sink(void *user, const u8 *p, size_t k, u32 total)
{
	Buf *b = user;
	(void)total;
	if (b->len + k + 1 > b->cap) {
		size_t nc = b->cap ? b->cap : 64 * 1024;
		while (nc < b->len + k + 1) nc *= 2;
		if (nc > MAX_BODY) return 0;
		u8 *nb = realloc(b->data, nc);
		if (!nb) return 0;
		b->data = nb;
		b->cap = nc;
	}
	memcpy(b->data + b->len, p, k);
	b->len += k;
	b->data[b->len] = 0;
	return k;
}

int net_get(Net *n, const char *url, Buf *out, volatile int *gen, int want,
            volatile u32 *now, volatile u32 *total, char *err, size_t errlen)
{
	out->len = 0;
	if (out->data) out->data[0] = 0;
	int code = net_fetch(n, url, buf_sink, out, gen, want, now, total, err, errlen);
	// error bodies (e.g. an API's JSON message) are kept for the caller
	return code;
}
