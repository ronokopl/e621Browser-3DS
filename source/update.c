// In-app updates: asks GitHub for the latest release of this app's repo and, when it is newer
// than this build, streams its .cia straight into the system installer (AM). Nothing is saved
// on the SD card on the way; the new version replaces this one the next time the app starts.
#include "update.h"
#include "net.h"
#include <jansson.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef APP_VERSION
#define APP_VERSION "0.0.0"
#endif
#ifndef UPDATE_REPO
#error "build with -DUPDATE_REPO=\"owner/repo\""
#endif

static volatile int state = UP_IDLE;
static char msg[128], latest[32], cia_url[512];
static u32 cia_size;
static volatile u32 got, total;
static Thread th;
static volatile bool want_install;
static LightEvent go;
static volatile bool quit;

const char *update_current(void) { return APP_VERSION; }
UpState update_state(void) { return (UpState)state; }
const char *update_message(void) { return msg; }
const char *update_latest(void) { return latest; }
float update_progress(void)
{
	u32 t = total ? total : cia_size;
	return t ? (float)got / t : 0;
}

// "v1.2.10" -> comparable number
static u32 vnum(const char *s)
{
	while (*s && (*s < '0' || *s > '9')) s++;
	unsigned a = 0, b = 0, c = 0;
	sscanf(s, "%u.%u.%u", &a, &b, &c);
	return a << 20 | b << 10 | c;
}

static void check(Net *n)
{
	Buf b = { 0 };
	char err[128];
	int code = net_get(n, "https://api.github.com/repos/" UPDATE_REPO "/releases/latest", &b, NULL, 0, NULL, NULL, err, sizeof err);
	if (code != 200) {
		if (code == 404) snprintf(msg, sizeof msg, "No releases published yet");
		else if (code < 0) snprintf(msg, sizeof msg, "Can't reach GitHub: %s", err);
		else snprintf(msg, sizeof msg, "GitHub answered HTTP %d", code);
		free(b.data);
		state = UP_FAIL;
		return;
	}
	json_t *root = json_loadb((const char *)b.data, b.len, 0, NULL);
	free(b.data);
	json_t *tag = json_object_get(root, "tag_name");
	snprintf(latest, sizeof latest, "%s", json_is_string(tag) ? json_string_value(tag) : "?");
	cia_url[0] = 0;
	size_t i;
	json_t *a;
	json_array_foreach(json_object_get(root, "assets"), i, a) {
		json_t *name = json_object_get(a, "name"), *url = json_object_get(a, "browser_download_url");
		const char *nm = json_is_string(name) ? json_string_value(name) : "";
		size_t L = strlen(nm);
		if (L > 4 && !strcmp(nm + L - 4, ".cia") && json_is_string(url)) {
			snprintf(cia_url, sizeof cia_url, "%s", json_string_value(url));
			cia_size = (u32)json_integer_value(json_object_get(a, "size"));
			break;
		}
	}
	if (root) json_decref(root);
	if (!cia_url[0]) { snprintf(msg, sizeof msg, "The latest release has no .cia file"); state = UP_FAIL; return; }
	if (vnum(latest) > vnum(APP_VERSION)) {
		snprintf(msg, sizeof msg, "Version %s is available (you have %s)", latest, APP_VERSION);
		state = UP_AVAILABLE;
	} else {
		snprintf(msg, sizeof msg, "You have the latest version (%s)", APP_VERSION);
		state = UP_NONE;
	}
}

typedef struct { Handle h; bool started; u64 off; Result err; } Inst;

static size_t inst_sink(void *user, const u8 *p, size_t k, u32 t)
{
	Inst *in = user;
	(void)t;
	if (quit) return 0;
	if (!in->started) {
		// a CIA starts with its header size 0x2020; anything else is an error page
		if (k < 4 || p[0] != 0x20 || p[1] != 0x20 || p[2] || p[3]) { in->err = -2; return 0; }
		in->err = AM_StartCiaInstall(MEDIATYPE_SD, &in->h);
		if (R_FAILED(in->err)) return 0;
		in->started = true;
	}
	u32 w = 0;
	in->err = FSFILE_Write(in->h, &w, in->off, p, k, 0);
	if (R_FAILED(in->err) || w != k) { if (!R_FAILED(in->err)) in->err = -3; return 0; }
	in->off += k;
	got = (u32)in->off;
	return k;
}

static void install(Net *n)
{
	char err[128];
	Inst in = { 0 };
	got = total = 0;
	if (R_FAILED(amInit())) { snprintf(msg, sizeof msg, "Can't open the installer service"); state = UP_FAIL; return; }
	int code = net_fetch(n, cia_url, inst_sink, &in, NULL, 0, NULL, &total, err, sizeof err);
	bool ok = code == 200 && in.started && (!cia_size || in.off == cia_size);
	if (ok) {
		Result r = AM_FinishCiaInstall(in.h);
		if (R_FAILED(r)) { ok = false; snprintf(msg, sizeof msg, "Install failed (0x%08lX)", (unsigned long)r); }
	} else {
		if (in.started) AM_CancelCIAInstall(in.h);
		if (in.err == -2) snprintf(msg, sizeof msg, "Download wasn't a CIA (HTTP %d)", code);
		else if (R_FAILED(in.err)) snprintf(msg, sizeof msg, "Install failed (0x%08lX)", (unsigned long)in.err);
		else if (code < 0) snprintf(msg, sizeof msg, "Download failed: %s", err);
		else snprintf(msg, sizeof msg, "Download failed (HTTP %d)", code);
	}
	amExit();
	if (ok) {
		snprintf(msg, sizeof msg, "Installed %s. Restart to use it.", latest);
		state = UP_DONE;
	} else state = UP_FAIL;
}

static void thread_main(void *arg)
{
	(void)arg;
	Net *n = net_new();
	while (!quit) {
		LightEvent_Wait(&go);
		if (quit) break;
		if (want_install) { want_install = false; state = UP_INSTALLING; install(n); }
		else { state = UP_CHECKING; msg[0] = 0; check(n); }
	}
	net_free(n);
}

static void kick(void)
{
	if (!th) {
		LightEvent_Init(&go, RESET_ONESHOT);
		s32 prio = 0x30;
		svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
		th = threadCreate(thread_main, NULL, 64 * 1024, prio + 1, -2, false);
		if (!th) { snprintf(msg, sizeof msg, "Can't start the updater"); state = UP_FAIL; return; }
	}
	LightEvent_Signal(&go);
}

void update_check(void)
{
	if (state == UP_CHECKING || state == UP_INSTALLING || state == UP_DONE) return;
	state = UP_CHECKING;
	kick();
}

void update_install(void)
{
	if (state != UP_AVAILABLE) return;
	want_install = true;
	state = UP_INSTALLING;
	kick();
}

void update_exit(void)
{
	if (!th) return;
	quit = true;
	LightEvent_Signal(&go);
	threadJoin(th, U64_MAX);
	threadFree(th);
	th = NULL;
}

// Makes the system start this title again (the freshly installed version) when the app exits.
void update_relaunch_on_exit(void)
{
	u64 id = 0;
	if (R_SUCCEEDED(APT_GetProgramID(&id)) && id) aptSetChainloader(id, MEDIATYPE_SD);
}
