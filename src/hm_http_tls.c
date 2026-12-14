#include "hm_http_tls.h"
#include "hm_seed.h"
#include "mbedtls/ctr_drbg.h"
#include "mbedtls/entropy.h"
#include "mbedtls/error.h"
#include "mbedtls/hmac_drbg.h"
#include "mbedtls/platform_time.h"
#include "mbedtls/ssl.h"
#include "mbedtls/x509_crt.h"
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* Portable mbedtls_ms_time() for newlib/Wii (MBEDTLS_PLATFORM_MS_TIME_ALT) */
static uint64_t g_ms_counter = 0;
mbedtls_ms_time_t mbedtls_ms_time(void) {
    return (mbedtls_ms_time_t)(++g_ms_counter);
}

/*
 * Cryptographically secure entropy source for mbedTLS.
 * - macOS (__APPLE__): verified kernel CSPRNG via arc4random_buf().
 * - Wii Broadway (GEKKO): stock IOS58 does NOT expose IOSC_GenerateRand to PPC
 *   and Broadway has no hardware TRNG instruction. Fails closed by default
 *   (MBEDTLS_ERR_ENTROPY_SOURCE_FAILED). Only local-loopback Phase 1A test builds
 *   explicitly passing -DHM_ALLOW_UNSAFE_TEST_ENTROPY may use the test stub.
 */
#if defined(__APPLE__)
#include <stdlib.h>
int mbedtls_hardware_poll(void *data, unsigned char *output, size_t len, size_t *olen) {
    (void)data;
    if (!output || !olen) return MBEDTLS_ERR_ENTROPY_SOURCE_FAILED;
    arc4random_buf(output, len);
    *olen = len;
    return 0;
}
#elif defined(HM_ALLOW_UNSAFE_TEST_ENTROPY)
static uint64_t g_test_entropy_state = 0x9e3779b97f4a7c15ULL;
int mbedtls_hardware_poll(void *data, unsigned char *output, size_t len, size_t *olen) {
    (void)data;
    for (size_t i = 0; i < len; i++) {
        g_test_entropy_state += 0x9e3779b97f4a7c15ULL;
        uint64_t z = g_test_entropy_state;
        z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
        z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
        z = z ^ (z >> 31);
        output[i] = (unsigned char)(z & 0xFFu);
    }
    *olen = len;
    return 0;
}
#else
int mbedtls_hardware_poll(void *data, unsigned char *output, size_t len, size_t *olen) {
    (void)data;
    (void)output;
    (void)len;
    if (olen) *olen = 0;
    return MBEDTLS_ERR_ENTROPY_SOURCE_FAILED;
}
#endif

typedef struct bio_ctx {
    const hm_sock_ops_t *sock;
    int                  fd;
} bio_ctx_t;

static int bio_send(void *ctx, const unsigned char *buf, size_t len) {
    bio_ctx_t *b = (bio_ctx_t *)ctx;
    int r = b->sock->send(b->sock->ctx, b->fd, buf, len);
    if (r < 0) return MBEDTLS_ERR_SSL_INTERNAL_ERROR;
    return r;
}

static int bio_recv(void *ctx, unsigned char *buf, size_t len) {
    bio_ctx_t *b = (bio_ctx_t *)ctx;
    int r = b->sock->recv(b->sock->ctx, b->fd, buf, len);
    if (r < 0) return MBEDTLS_ERR_SSL_INTERNAL_ERROR;
    return r;
}

static int ssl_write_all(mbedtls_ssl_context *ssl, const unsigned char *buf, size_t len) {
    size_t off = 0;
    while (off < len) {
        int r = mbedtls_ssl_write(ssl, buf + off, len - off);
        if (r == MBEDTLS_ERR_SSL_WANT_READ || r == MBEDTLS_ERR_SSL_WANT_WRITE) continue;
        if (r <= 0) return r;
        off += (size_t)r;
    }
    return 0;
}

/* Case-insensitive substring search for HTTP headers */
static bool header_contains_ci(const char *hay, const char *needle) {
    size_t nlen = strlen(needle);
    for (const char *p = hay; *p; p++) {
        size_t i = 0;
        while (i < nlen && p[i] &&
               tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i])) {
            i++;
        }
        if (i == nlen) return true;
    }
    return false;
}

/* Incremental HTTP/1.1 chunked transfer decoder */
typedef struct chunk_dec {
    int            state;     /* 0=size_line, 1=data, 2=data_cr, 3=data_lf, 4=done */
    size_t         remaining;
    char           hex_buf[32];
    size_t         hex_len;
    hm_sse_feed_fn feed;
    void          *feed_ctx;
} chunk_dec_t;

static int chunk_dec_feed(chunk_dec_t *d, const char *buf, size_t len) {
    size_t i = 0;
    while (i < len && d->state != 4) {
        if (d->state == 0) {
            char c = buf[i++];
            if (c == '\n') {
                d->hex_buf[d->hex_len] = '\0';
                size_t sz = 0;
                for (size_t k = 0; k < d->hex_len; k++) {
                    char h = d->hex_buf[k];
                    if (h == ';' || h == '\r' || h == ' ') break;
                    sz <<= 4;
                    if (h >= '0' && h <= '9') sz |= (size_t)(h - '0');
                    else if (h >= 'a' && h <= 'f') sz |= (size_t)(h - 'a' + 10);
                    else if (h >= 'A' && h <= 'F') sz |= (size_t)(h - 'A' + 10);
                }
                d->hex_len = 0;
                if (sz == 0) {
                    d->state = 4;
                } else {
                    d->remaining = sz;
                    d->state = 1;
                }
            } else if (d->hex_len + 1 < sizeof(d->hex_buf)) {
                d->hex_buf[d->hex_len++] = c;
            }
        } else if (d->state == 1) {
            size_t avail = len - i;
            size_t take = (avail < d->remaining) ? avail : d->remaining;
            if (d->feed(d->feed_ctx, buf + i, take) != 0) return -1;
            i += take;
            d->remaining -= take;
            if (d->remaining == 0) d->state = 2;
        } else if (d->state == 2) {
            char c = buf[i++];
            if (c == '\r') d->state = 3;
            else if (c == '\n') d->state = 0;
        } else if (d->state == 3) {
            char c = buf[i++];
            if (c == '\n') d->state = 0;
        }
    }
    return 0;
}

typedef struct tls_bundle {
    mbedtls_ssl_context      ssl;
    mbedtls_ssl_config       conf;
    mbedtls_x509_crt         cacert;
    mbedtls_ctr_drbg_context ctr_drbg;
    mbedtls_entropy_context  entropy;
    mbedtls_hmac_drbg_context hmac_drbg;  /* used only with a provisioned seed */
} tls_bundle_t;

int hm_http_tls_post_sse(hm_http_tls_cfg_t *cfg,
                         const char *request_json,
                         size_t request_len,
                         hm_sse_feed_fn feed,
                         void *feed_ctx) {
    if (!cfg || !cfg->sock || !cfg->host || !cfg->sni_host || !cfg->path || !cfg->ca_pem) {
        return -1;
    }

    /* RTC sanity gate: an implausible clock cannot be used for validity checks. */
    if (!hm_rtc_plausible((uint64_t)time(NULL))) {
        cfg->last_tls_err = HM_TLS_ERR_BAD_CLOCK;
        return HM_TLS_ERR_BAD_CLOCK;
    }

    /*
     * Entropy policy:
     *   provisioned seed  -> HMAC-DRBG seeded from exactly those bytes (all builds)
     *   no seed, host     -> kernel CSPRNG via the hardware-poll hook
     *   no seed, Broadway -> fail closed, unless the loopback test build opted in
     */
    hm_seed_t seed;
    memset(&seed, 0, sizeof(seed));
    bool have_seed = false;
    if (cfg->seed_path) {
        if (hm_seed_load_once(cfg->seed_path, &seed) != HM_SEED_OK || !hm_seed_valid(&seed)) {
            hm_seed_wipe(&seed);
            cfg->last_tls_err = HM_TLS_ERR_NO_ENTROPY;
            return HM_TLS_ERR_NO_ENTROPY;
        }
        have_seed = true;
    }
#if !defined(__APPLE__) && !defined(HM_ALLOW_UNSAFE_TEST_ENTROPY)
    if (!have_seed) {
        cfg->last_tls_err = HM_TLS_ERR_NO_ENTROPY;
        return HM_TLS_ERR_NO_ENTROPY;
    }
#endif

    cfg->last_handshake_us = 0;
    cfg->last_total_us = 0;
    cfg->last_tls_err = 0;
    cfg->last_verify_flags = 0;

    uint64_t t_start = cfg->now_us ? cfg->now_us(cfg->clock_ctx) : 0;
    if (cfg->stack_base) {
        volatile char sp_here = 0;
        uintptr_t base = (uintptr_t)cfg->stack_base;
        uintptr_t cur = (uintptr_t)&sp_here;
        cfg->last_stack_bytes = (base > cur) ? (size_t)(base - cur) : (size_t)(cur - base);
    }

    tls_bundle_t *tb = (tls_bundle_t *)calloc(1, sizeof(tls_bundle_t));
    if (!tb) return -2;

    mbedtls_ssl_init(&tb->ssl);
    mbedtls_ssl_config_init(&tb->conf);
    mbedtls_x509_crt_init(&tb->cacert);
    mbedtls_ctr_drbg_init(&tb->ctr_drbg);
    mbedtls_entropy_init(&tb->entropy);
    mbedtls_hmac_drbg_init(&tb->hmac_drbg);

    int ret = -1;
    int fd = -1;
    int http_status = -1;

    const char *pers = "hermes_micro_tls";
    if (!have_seed) {
        ret = mbedtls_ctr_drbg_seed(&tb->ctr_drbg, mbedtls_entropy_func, &tb->entropy,
                                    (const unsigned char *)pers, strlen(pers));
        if (ret != 0) goto cleanup;
    }

    ret = mbedtls_x509_crt_parse(&tb->cacert, cfg->ca_pem, cfg->ca_pem_len);
    if (ret < 0) goto cleanup;

    ret = mbedtls_ssl_config_defaults(&tb->conf,
                                      MBEDTLS_SSL_IS_CLIENT,
                                      MBEDTLS_SSL_TRANSPORT_STREAM,
                                      MBEDTLS_SSL_PRESET_DEFAULT);
    if (ret != 0) goto cleanup;

    /* Fail-closed certificate + hostname verification */
    mbedtls_ssl_conf_authmode(&tb->conf, MBEDTLS_SSL_VERIFY_REQUIRED);
    mbedtls_ssl_conf_ca_chain(&tb->conf, &tb->cacert, NULL);
    if (have_seed) {
        ret = mbedtls_hmac_drbg_seed_buf(&tb->hmac_drbg,
                                         mbedtls_md_info_from_type(MBEDTLS_MD_SHA256),
                                         seed.bytes, seed.len);
        hm_seed_wipe(&seed);
        have_seed = false;
        if (ret != 0) goto cleanup;
        mbedtls_ssl_conf_rng(&tb->conf, mbedtls_hmac_drbg_random, &tb->hmac_drbg);
    } else {
        mbedtls_ssl_conf_rng(&tb->conf, mbedtls_ctr_drbg_random, &tb->ctr_drbg);
    }

    ret = mbedtls_ssl_setup(&tb->ssl, &tb->conf);
    if (ret != 0) goto cleanup;

    ret = mbedtls_ssl_set_hostname(&tb->ssl, cfg->sni_host);
    if (ret != 0) goto cleanup;

    fd = cfg->sock->connect(cfg->sock->ctx, cfg->host, cfg->port);
    if (fd < 0) {
        ret = -10;
        goto cleanup;
    }

    if (cfg->io_timeout_ms > 0 && cfg->sock->set_timeout) {
        (void)cfg->sock->set_timeout(cfg->sock->ctx, fd, cfg->io_timeout_ms);
    }

    bio_ctx_t bio = { cfg->sock, fd };
    mbedtls_ssl_set_bio(&tb->ssl, &bio, bio_send, bio_recv, NULL);

    uint64_t t_hs0 = cfg->now_us ? cfg->now_us(cfg->clock_ctx) : 0;
    while ((ret = mbedtls_ssl_handshake(&tb->ssl)) != 0) {
        if (ret != MBEDTLS_ERR_SSL_WANT_READ && ret != MBEDTLS_ERR_SSL_WANT_WRITE) {
            cfg->last_verify_flags = mbedtls_ssl_get_verify_result(&tb->ssl);
            goto cleanup;
        }
    }
    uint64_t t_hs1 = cfg->now_us ? cfg->now_us(cfg->clock_ctx) : 0;
    cfg->last_handshake_us = t_hs1 - t_hs0;

    cfg->last_verify_flags = mbedtls_ssl_get_verify_result(&tb->ssl);
    if (cfg->last_verify_flags != 0) {
        ret = MBEDTLS_ERR_X509_CERT_VERIFY_FAILED;
        goto cleanup;
    }

    /* Send HTTP/1.1 POST request */
    char hdr[1024];
    int hlen;
    if (cfg->auth_bearer && cfg->auth_bearer[0]) {
        hlen = snprintf(hdr, sizeof(hdr),
                        "POST %s HTTP/1.1\r\n"
                        "Host: %s\r\n"
                        "Authorization: Bearer %s\r\n"
                        "Content-Type: application/json\r\n"
                        "Accept: text/event-stream\r\n"
                        "Content-Length: %u\r\n"
                        "Connection: close\r\n\r\n",
                        cfg->path, cfg->sni_host, cfg->auth_bearer, (unsigned)request_len);
    } else {
        hlen = snprintf(hdr, sizeof(hdr),
                        "POST %s HTTP/1.1\r\n"
                        "Host: %s\r\n"
                        "Content-Type: application/json\r\n"
                        "Accept: text/event-stream\r\n"
                        "Content-Length: %u\r\n"
                        "Connection: close\r\n\r\n",
                        cfg->path, cfg->sni_host, (unsigned)request_len);
    }
    if (hlen < 0 || (size_t)hlen >= sizeof(hdr)) {
        ret = -11;
        goto cleanup;
    }

    ret = ssl_write_all(&tb->ssl, (const unsigned char *)hdr, (size_t)hlen);
    if (ret != 0) goto cleanup;
    if (request_len > 0) {
        ret = ssl_write_all(&tb->ssl, (const unsigned char *)request_json, request_len);
        if (ret != 0) goto cleanup;
    }

    /* Read HTTP response headers + stream body */
    char hdr_buf[2048];
    size_t hdr_len = 0;
    bool headers_done = false;
    bool chunked = false;
    chunk_dec_t cdec;
    memset(&cdec, 0, sizeof(cdec));
    cdec.feed = feed;
    cdec.feed_ctx = feed_ctx;

    unsigned char rx[1024];
    for (;;) {
        int r = mbedtls_ssl_read(&tb->ssl, rx, sizeof(rx));
        if (r == MBEDTLS_ERR_SSL_WANT_READ || r == MBEDTLS_ERR_SSL_WANT_WRITE) continue;
        if (r == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY || r == 0) break;
        if (r < 0) {
            ret = r;
            goto cleanup;
        }

        const char *p = (const char *)rx;
        size_t n = (size_t)r;

        if (!headers_done) {
            size_t avail = sizeof(hdr_buf) - 1 - hdr_len;
            size_t copy = (n < avail) ? n : avail;
            memcpy(hdr_buf + hdr_len, p, copy);
            hdr_len += copy;
            hdr_buf[hdr_len] = '\0';

            char *sep = strstr(hdr_buf, "\r\n\r\n");
            if (sep) {
                headers_done = true;
                size_t hdr_bytes = (size_t)(sep - hdr_buf) + 4;
                /* Parse status code from "HTTP/1.1 200 ..." */
                const char *sp = strchr(hdr_buf, ' ');
                if (sp) http_status = atoi(sp + 1);
                *sep = '\0';
                chunked = header_contains_ci(hdr_buf, "transfer-encoding: chunked");

                size_t body_len = hdr_len - hdr_bytes;
                if (body_len > 0 && feed) {
                    const char *body = hdr_buf + hdr_bytes;
                    if (chunked) {
                        if (chunk_dec_feed(&cdec, body, body_len) != 0) { ret = -12; goto cleanup; }
                    } else {
                        if (feed(feed_ctx, body, body_len) != 0) { ret = -12; goto cleanup; }
                    }
                }
            }
        } else if (feed) {
            if (chunked) {
                if (chunk_dec_feed(&cdec, p, n) != 0) { ret = -12; goto cleanup; }
            } else {
                if (feed(feed_ctx, p, n) != 0) { ret = -12; goto cleanup; }
            }
        }
    }

    mbedtls_ssl_close_notify(&tb->ssl);
    ret = (http_status > 0) ? http_status : -13;

cleanup:
    if (have_seed) hm_seed_wipe(&seed);
    if (ret < 0) cfg->last_tls_err = ret;
    if (fd >= 0) cfg->sock->close(cfg->sock->ctx, fd);
    mbedtls_ssl_free(&tb->ssl);
    mbedtls_ssl_config_free(&tb->conf);
    mbedtls_x509_crt_free(&tb->cacert);
    mbedtls_ctr_drbg_free(&tb->ctr_drbg);
    mbedtls_entropy_free(&tb->entropy);
    mbedtls_hmac_drbg_free(&tb->hmac_drbg);
    free(tb);

    uint64_t t_end = cfg->now_us ? cfg->now_us(cfg->clock_ctx) : 0;
    cfg->last_total_us = t_end - t_start;
    return ret;
}
