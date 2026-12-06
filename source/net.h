#pragma once
#include <3ds.h>
#include <stddef.h>
#include <stdbool.h>

typedef struct { u8 *data; size_t len, cap; } Buf;
typedef struct Net Net;

// Receives downloaded bytes; total is the Content-Length (0 if unknown). Return k to go on, 0 to abort.
typedef size_t (*NetSink)(void *user, const u8 *p, size_t k, u32 total);

bool net_init(volatile bool *quit_flag);
void net_exit(void);

// One per thread: keeps its connection open between requests.
Net *net_new(void);
void net_free(Net *n);

// Blocking HTTPS GET into a sink. Cancels itself when *gen stops being equal to want (gen may be NULL).
// now/total receive download progress (may be NULL).
// Returns the HTTP status, or a negative value on a transport error (err filled).
int net_fetch(Net *n, const char *url, NetSink sink, void *user, volatile int *gen, int want,
              volatile u32 *now, volatile u32 *total, char *err, size_t errlen);
// Same, collecting the body in out (NUL-terminated).
int net_get(Net *n, const char *url, Buf *out, volatile int *gen, int want,
            volatile u32 *now, volatile u32 *total, char *err, size_t errlen);
