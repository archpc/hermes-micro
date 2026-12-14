#define _POSIX_C_SOURCE 200809L
#include "test_live_suite.h"
#include "test_seed_suite.h"
#include "test_suite.h"
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

typedef struct host_alloc_hdr {
    size_t size;
    size_t _pad; /* keep 16-byte alignment */
} host_alloc_hdr_t;

typedef struct host_ctx {
    hm_mem_stats_t mem;
} host_ctx_t;

static uint64_t host_now_us(void *ctx) {
    (void)ctx;
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ULL + (uint64_t)ts.tv_nsec / 1000ULL;
}

static void *host_alloc(void *ctx, size_t size) {
    host_ctx_t *hc = (host_ctx_t *)ctx;
    host_alloc_hdr_t *h = (host_alloc_hdr_t *)malloc(sizeof(host_alloc_hdr_t) + size);
    if (!h) return NULL;
    h->size = size;
    hc->mem.current_bytes += size;
    if (hc->mem.current_bytes > hc->mem.peak_bytes) {
        hc->mem.peak_bytes = hc->mem.current_bytes;
    }
    hc->mem.alloc_count++;
    return (void *)(h + 1);
}

static void host_free(void *ctx, void *ptr) {
    if (!ptr) return;
    host_ctx_t *hc = (host_ctx_t *)ctx;
    host_alloc_hdr_t *h = ((host_alloc_hdr_t *)ptr) - 1;
    hc->mem.current_bytes -= h->size;
    hc->mem.free_count++;
    free(h);
}

static void host_mem_stats(void *ctx, hm_mem_stats_t *out) {
    host_ctx_t *hc = (host_ctx_t *)ctx;
    *out = hc->mem;
}

int main(void) {
    host_ctx_t hc = {0};
    hm_test_report_t rep;

    uint64_t t0 = host_now_us(NULL);
    hm_run_phase0_suite(host_now_us, host_alloc, host_free, host_mem_stats, &hc, &rep);

    const char *tmp_dir = getenv("TMPDIR");
    if (!tmp_dir || !tmp_dir[0]) tmp_dir = "/tmp";
    hm_run_seed_suite(tmp_dir, &rep);
    hm_run_live_suite(tmp_dir, &rep);

    hm_mem_stats_t ms;
    host_mem_stats(&hc, &ms);
    rep.elapsed_us = host_now_us(NULL) - t0;
    rep.peak_bytes = ms.peak_bytes;
    rep.current_bytes = ms.current_bytes;

    printf("ARCH=host-arm64 PASS=%" PRIu32 " FAIL=%" PRIu32
           " PARITY=0x%016" PRIx64 " TIME_US=%" PRIu64
           " PEAK_BYTES=%zu LEAK_BYTES=%zu\n",
           rep.passed, rep.failed, rep.parity_hash, rep.elapsed_us,
           rep.peak_bytes, rep.current_bytes);
    if (rep.failed > 0) {
        printf("FIRST_FAILURE=%s\n", rep.first_failure);
        return 1;
    }
    return 0;
}
