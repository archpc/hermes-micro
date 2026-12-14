#include "phase1a_suite.h"
#include "test_ca_pem.h"
#include <fat.h>
#include <gccore.h>
#include <inttypes.h>
#include <network.h>
#include <ogc/lwp_watchdog.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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

static void *plain_alloc(void *ctx, size_t n) { (void)ctx; return malloc(n); }
static void plain_free(void *ctx, void *p) { (void)ctx; free(p); }
static void plain_stats(void *ctx, hm_mem_stats_t *out) {
    (void)ctx;
    memset(out, 0, sizeof(*out));
}

/* Non-secret fixture: bytes 0x00..0x1f. Never printed. */
static int provision_seed(void) {
    unsigned char fake[32];
    for (size_t i = 0; i < sizeof(fake); i++) fake[i] = (unsigned char)i;
    FILE *f = fopen("sd:/hm_seed.bin", "wb");
    if (!f) return -1;
    size_t w = fwrite(fake, 1, sizeof(fake), f);
    fclose(f);
    return (w == sizeof(fake)) ? 0 : -1;
}

int main(void) {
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

    bool fat_ok = fatInitDefault();
    s32 net_rc = net_init();
    int provisioned = fat_ok ? provision_seed() : -1;

    hm_sock_ops_t sock = { NULL, wii_connect, wii_send, wii_recv, wii_close, wii_timeout };

    char line[256];
    int exit_code = 0;
    for (int mode = 3; mode <= 4; mode++) {
        hm_p1a_report_t rep;
        hm_run_phase1a_suite(mode, &sock, "sd:", HM_TEST_CA_PEM, sizeof(HM_TEST_CA_PEM),
                             wii_now_us, plain_alloc, plain_free, plain_stats,
                             NULL, &rep);
        snprintf(line, sizeof(line),
                 "ARCH=wii-broadway MODE=%d PASS=%" PRIu32 " FAIL=%" PRIu32
                 " PARITY=0x%016" PRIx64 " HANDSHAKE_US=%" PRIu64
                 " FAT=%d NET=%d PROV=%d IOS=%d\n",
                 mode, rep.passed, rep.failed, rep.parity_hash, rep.handshake_us,
                 fat_ok ? 1 : 0, (int)net_rc, provisioned, IOS_GetVersion());
        printf("\x1b[%d;0H%s", 2 + (mode - 3), line);
        fflush(stdout);
        if (fat_ok) {
            char path[64];
            snprintf(path, sizeof(path), "sd:/hm_entropy_m%d.txt", mode);
            FILE *f = fopen(path, "wb");
            if (f) {
                fputs(line, f);
                if (rep.failed > 0) fprintf(f, "FIRST_FAILURE=%s\n", rep.first_failure);
                fclose(f);
            }
        }
        if (rep.failed > 0) exit_code = 1;
    }

    if (fat_ok) {
        FILE *f = fopen("sd:/hm_entropy_result.txt", "wb");
        if (f) { fprintf(f, "EXIT=%d\n", exit_code); fclose(f); }
    }

    for (int i = 0; i < 15; i++) VIDEO_WaitVSync();
    SYS_ResetSystem(SYS_POWEROFF_STANDBY, 0, 0);
    return 0;
}
