#include "phase1a_suite.h"
#include "mbedtls/platform.h"
#include "test_ca_pem.h"
#include <fat.h>
#include <gccore.h>
#include <inttypes.h>
#include <network.h>
#include <ogc/lwp_watchdog.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct alloc_hdr {
    size_t size;
    size_t _pad;
} alloc_hdr_t;

static hm_mem_stats_t g_mem = {0};

static void *tracked_alloc(void *ctx, size_t size) {
    (void)ctx;
    alloc_hdr_t *h = (alloc_hdr_t *)malloc(sizeof(alloc_hdr_t) + size);
    if (!h) return NULL;
    h->size = size;
    g_mem.current_bytes += size;
    if (g_mem.current_bytes > g_mem.peak_bytes) g_mem.peak_bytes = g_mem.current_bytes;
    g_mem.alloc_count++;
    return (void *)(h + 1);
}

static void *tracked_calloc(size_t nmemb, size_t size) {
    size_t total = nmemb * size;
    void *p = tracked_alloc(NULL, total);
    if (p) memset(p, 0, total);
    return p;
}

static void tracked_free(void *ctx, void *ptr) {
    (void)ctx;
    if (!ptr) return;
    alloc_hdr_t *h = ((alloc_hdr_t *)ptr) - 1;
    g_mem.current_bytes -= h->size;
    g_mem.free_count++;
    free(h);
}

static void tracked_free_1(void *ptr) {
    tracked_free(NULL, ptr);
}

static void tracked_stats(void *ctx, hm_mem_stats_t *out) {
    (void)ctx;
    *out = g_mem;
}

static uint64_t wii_now_us(void *ctx) {
    (void)ctx;
    return ticks_to_microsecs(gettime());
}

static int wii_connect(void *ctx, const char *host, uint16_t port) {
    (void)ctx;
    int fd = net_socket(AF_INET, SOCK_STREAM, IPPROTO_IP);
    if (fd < 0) return -1;
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port = htons(port);
    sa.sin_addr.s_addr = inet_addr(host);
    if (net_connect(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
        net_close(fd);
        return -1;
    }
    return fd;
}

static int wii_send(void *ctx, int fd, const unsigned char *buf, size_t len) {
    (void)ctx;
    s32 r = net_send(fd, buf, (s32)len, 0);
    return (r < 0) ? -1 : (int)r;
}

static int wii_recv(void *ctx, int fd, unsigned char *buf, size_t len) {
    (void)ctx;
    s32 r = net_recv(fd, buf, (s32)len, 0);
    return (r < 0) ? -1 : (int)r;
}

static void wii_close(void *ctx, int fd) {
    (void)ctx;
    net_close(fd);
}

static int wii_timeout(void *ctx, int fd, uint32_t ms) {
    (void)ctx;
    struct timeval tv;
    tv.tv_sec = (long)(ms / 1000u);
    tv.tv_usec = (long)((ms % 1000u) * 1000u);
    return net_setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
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

    mbedtls_platform_set_calloc_free(tracked_calloc, tracked_free_1);

    bool fat_ok = fatInitDefault();
    s32 net_rc = net_init();

    /* Determine Run 1 vs Run 2 across independent Dolphin boots via flag file on SD */
    int mode = 1;
    FILE *chk = fopen("sd:/hm_p1a_r1.flag", "rb");
    if (chk) {
        fclose(chk);
        mode = 2;
    }

    hm_sock_ops_t sock = { NULL, wii_connect, wii_send, wii_recv, wii_close, wii_timeout };
    hm_p1a_report_t rep;

    hm_run_phase1a_suite(mode, &sock, "sd:",
                         HM_TEST_CA_PEM, sizeof(HM_TEST_CA_PEM),
                         wii_now_us, tracked_alloc, tracked_free, tracked_stats,
                         NULL, &rep);

    char line[256];
    snprintf(line, sizeof(line),
             "ARCH=wii-broadway RUN=%d PASS=%" PRIu32 " FAIL=%" PRIu32
             " PARITY=0x%016" PRIx64 " HANDSHAKE_US=%" PRIu64
             " TIME_US=%" PRIu64 " PEAK_BYTES=%zu LEAK_BYTES=%zu FAT=%d NET=%d IOS=%d\n",
             mode, rep.passed, rep.failed, rep.parity_hash, rep.handshake_us,
             rep.elapsed_us, rep.peak_bytes, rep.current_bytes,
             fat_ok ? 1 : 0, (int)net_rc, IOS_GetVersion());

    printf("\x1b[2;0H%s", line);
    fflush(stdout);

    if (fat_ok) {
        const char *out_path = (mode == 1) ? "sd:/hm_p1a_r1.txt" : "sd:/hm_p1a_r2.txt";
        FILE *f = fopen(out_path, "wb");
        if (f) {
            fputs(line, f);
            if (rep.failed > 0) fprintf(f, "FIRST_FAILURE=%s\n", rep.first_failure);
            fclose(f);
        }
        if (mode == 1) {
            FILE *fl = fopen("sd:/hm_p1a_r1.flag", "wb");
            if (fl) { fputs("1\n", fl); fclose(fl); }
        }
    }

    for (int i = 0; i < 10; i++) VIDEO_WaitVSync();
    SYS_ResetSystem(SYS_POWEROFF_STANDBY, 0, 0);
    return 0;
}
