#include "test_live_suite.h"
#include "test_seed_suite.h"
#include "test_suite.h"
#include <fat.h>
#include <gccore.h>
#include <inttypes.h>
#include <ogc/lwp_watchdog.h>
#include <stdio.h>
#include <stdlib.h>

typedef struct wii_alloc_hdr {
    size_t size;
    size_t _pad;
} wii_alloc_hdr_t;

typedef struct wii_ctx {
    hm_mem_stats_t mem;
} wii_ctx_t;

static uint64_t wii_now_us(void *ctx) {
    (void)ctx;
    return ticks_to_microsecs(gettime());
}

static void *wii_alloc(void *ctx, size_t size) {
    wii_ctx_t *wc = (wii_ctx_t *)ctx;
    wii_alloc_hdr_t *h = (wii_alloc_hdr_t *)malloc(sizeof(wii_alloc_hdr_t) + size);
    if (!h) return NULL;
    h->size = size;
    wc->mem.current_bytes += size;
    if (wc->mem.current_bytes > wc->mem.peak_bytes) {
        wc->mem.peak_bytes = wc->mem.current_bytes;
    }
    wc->mem.alloc_count++;
    return (void *)(h + 1);
}

static void wii_free(void *ctx, void *ptr) {
    if (!ptr) return;
    wii_ctx_t *wc = (wii_ctx_t *)ctx;
    wii_alloc_hdr_t *h = ((wii_alloc_hdr_t *)ptr) - 1;
    wc->mem.current_bytes -= h->size;
    wc->mem.free_count++;
    free(h);
}

static void wii_mem_stats(void *ctx, hm_mem_stats_t *out) {
    wii_ctx_t *wc = (wii_ctx_t *)ctx;
    *out = wc->mem;
}

int main(int argc, char **argv) {
    (void)argc;
    (void)argv;

    VIDEO_Init();
    GXRModeObj *rmode = VIDEO_GetPreferredMode(NULL);
    void *xfb = MEM_K0_TO_K1(SYS_AllocateFramebuffer(rmode));
    console_init(xfb, 20, 20, rmode->fbWidth, rmode->xfbHeight,
                 rmode->fbWidth * VI_DISPLAY_PIX_SZ);
    VIDEO_Configure(rmode);
    VIDEO_SetNextFramebuffer(xfb);
    VIDEO_SetBlack(false);
    VIDEO_Flush();
    VIDEO_WaitVSync();

    wii_ctx_t wc = {0};
    hm_test_report_t rep;
    /* Mount before the suites: the live-HAL credential checks use sd: paths. */
    bool fat_ok = fatInitDefault();
    uint64_t t0 = wii_now_us(NULL);
    hm_run_phase0_suite(wii_now_us, wii_alloc, wii_free, wii_mem_stats, &wc, &rep);
    hm_run_seed_suite("sd:", &rep);
    hm_run_live_suite("sd:", &rep);

    hm_mem_stats_t ms;
    wii_mem_stats(&wc, &ms);
    rep.elapsed_us = wii_now_us(NULL) - t0;
    rep.peak_bytes = ms.peak_bytes;
    rep.current_bytes = ms.current_bytes;

    char line[256];
    snprintf(line, sizeof(line),
             "ARCH=wii-broadway PASS=%" PRIu32 " FAIL=%" PRIu32
             " PARITY=0x%016" PRIx64 " TIME_US=%" PRIu64
             " PEAK_BYTES=%zu LEAK_BYTES=%zu IOS=%d\n",
             rep.passed, rep.failed, rep.parity_hash, rep.elapsed_us,
             rep.peak_bytes, rep.current_bytes, IOS_GetVersion());

    printf("\x1b[2;0H%s", line);
    if (rep.failed > 0) {
        printf("FIRST_FAILURE=%s\n", rep.first_failure);
    }
    fflush(stdout);

    /* Write deterministic result to Dolphin emulated SD card for host verification */
    if (fat_ok) {
        FILE *f = fopen("sd:/hm_phase0_result.txt", "wb");
        if (f) {
            fputs(line, f);
            if (rep.failed > 0) {
                fprintf(f, "FIRST_FAILURE=%s\n", rep.first_failure);
            }
            fclose(f);
        }
    }

    for (int i = 0; i < 15; i++) {
        VIDEO_WaitVSync();
    }

    SYS_ResetSystem(SYS_POWEROFF_STANDBY, 0, 0);
    return 0;
}
