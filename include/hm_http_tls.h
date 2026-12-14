#ifndef HM_HTTP_TLS_H
#define HM_HTTP_TLS_H

#include "hm_hal.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Error codes (negative returns from hm_http_tls_post_sse) */
#define HM_TLS_ERR_NO_ENTROPY (-20)   /* no provisioned seed on a fail-closed target */
#define HM_TLS_ERR_BAD_CLOCK  (-21)   /* RTC outside the accepted window */
#define HM_TLS_ERR_IO_TIMEOUT (-22)   /* socket receive timeout */

/* Minimal TCP socket vtable (POSIX on host, libogc net_* on Wii) */
typedef struct hm_sock_ops {
    void *ctx;
    int  (*connect)(void *ctx, const char *host, uint16_t port);
    int  (*send)(void *ctx, int fd, const unsigned char *buf, size_t len);
    int  (*recv)(void *ctx, int fd, unsigned char *buf, size_t len);
    void (*close)(void *ctx, int fd);
    /* Optional: SO_RCVTIMEO-style timeout so a stalled peer cannot spin the
     * blocking BIO forever. NULL = leave the platform default. */
    int  (*set_timeout)(void *ctx, int fd, uint32_t ms);
} hm_sock_ops_t;

typedef struct hm_http_tls_cfg {
    const hm_sock_ops_t *sock;
    uint64_t           (*now_us)(void *ctx);
    void                *clock_ctx;

    const char          *host;        /* TCP connect target (e.g. "127.0.0.1") */
    uint16_t             port;
    const char          *sni_host;    /* TLS SNI + cert hostname verification (e.g. "localhost") */
    const char          *path;        /* e.g. "/v1/chat/completions" */
    const char          *auth_bearer; /* optional Bearer token (NULL for local tests) */

    const unsigned char *ca_pem;      /* NUL-terminated PEM CA bundle */
    size_t               ca_pem_len;  /* strlen(ca_pem) + 1 */

    /*
     * One-shot per-boot seed file (manual provisioning milestone). When set,
     * the file is consumed for the TLS DRBG and TLS fails closed if it is
     * missing or malformed. When NULL, host builds use the OS CSPRNG and
     * Broadway builds fail closed unless built with the loopback test opt-in.
     */
    const char          *seed_path;

    /* Optional socket receive timeout applied after connect (0 = platform default) */
    uint32_t             io_timeout_ms;

    /* Output telemetry from last call */
    const void          *stack_base;         /* optional: &local_in_main for stack depth measurement */
    size_t               last_stack_bytes;
    uint64_t             last_handshake_us;
    uint64_t             last_total_us;
    int                  last_tls_err;
    uint32_t             last_verify_flags;
} hm_http_tls_cfg_t;

/*
 * Perform one HTTPS POST (HTTP/1.1, TLS 1.2+, strict cert+hostname verification)
 * and stream response body (decoding Transfer-Encoding: chunked incrementally)
 * into `feed(feed_ctx, chunk, len)`.
 * Returns HTTP status code (e.g. 200) on success, or negative error code on TLS/net failure.
 */
int hm_http_tls_post_sse(hm_http_tls_cfg_t *cfg,
                         const char *request_json,
                         size_t request_len,
                         hm_sse_feed_fn feed,
                         void *feed_ctx);

#ifdef __cplusplus
}
#endif

#endif /* HM_HTTP_TLS_H */
