#ifndef HM_LIVE_H
#define HM_LIVE_H

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define HM_API_KEY_MAX 256
#define HM_LIVE_HOST_MAX 128

typedef enum hm_live_status {
    HM_LIVE_OK = 0,
    HM_LIVE_MISSING = -1,    /* file absent */
    HM_LIVE_EMPTY = -2,      /* file present but no non-space content */
    HM_LIVE_TOO_LONG = -3,   /* key does not fit the caller buffer */
    HM_LIVE_IO_ERROR = -4    /* open/read failure */
} hm_live_status_t;

/*
 * Load a bearer credential from a text file, trimming leading/trailing ASCII
 * whitespace. The credential is never logged. On failure `out` is zeroized.
 * The caller owns `out` and must zeroize it with hm_live_wipe().
 */
hm_live_status_t hm_live_load_api_key(const char *path, char *out, size_t cap);

/* Volatile zeroization that the optimizer may not elide. */
void hm_live_wipe(void *buf, size_t len);

#if defined(__APPLE__) || defined(__linux__)
/*
 * Resolve a host name to a numeric IPv4 string for the socket vtable used by
 * hm_http_tls (which connects to an address, not a name). True on success.
 */
bool hm_live_resolve(const char *host, char *ip_out, size_t cap);
#endif

#ifdef __cplusplus
}
#endif

#endif /* HM_LIVE_H */
