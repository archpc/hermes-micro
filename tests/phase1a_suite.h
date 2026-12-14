#ifndef HM_PHASE1A_SUITE_H
#define HM_PHASE1A_SUITE_H

#include "hm_hal.h"
#include "hm_http_tls.h"
#include <stddef.h>
#include <stdint.h>

typedef struct hm_p1a_report {
    uint32_t passed;
    uint32_t failed;
    uint64_t parity_hash;  /* FNV-1a over check names + pass/fail tags only.
                            * Repetition digest, not output or coverage proof. */
    uint64_t handshake_us;
    uint64_t elapsed_us;
    size_t   peak_bytes;
    size_t   current_bytes;
    char     first_failure[128];
} hm_p1a_report_t;

/*
 * mode == 1: Run TLS+SSE+SD-persist tests + write interrupted-turn fixture (Run 1)
 * mode == 2: Independent process/emulator boot recovery verification (Run 2)
 */
void hm_run_phase1a_suite(int mode,
                          const hm_sock_ops_t *sock,
                          const char *store_dir,
                          const unsigned char *ca_pem,
                          size_t ca_pem_len,
                          uint64_t (*now_us)(void *ctx),
                          void *(*alloc_fn)(void *ctx, size_t size),
                          void  (*free_fn)(void *ctx, void *ptr),
                          void  (*mem_stats_fn)(void *ctx, hm_mem_stats_t *out),
                          void *plat_ctx,
                          hm_p1a_report_t *out);

#endif /* HM_PHASE1A_SUITE_H */
