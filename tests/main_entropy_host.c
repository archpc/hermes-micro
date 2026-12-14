#define _POSIX_C_SOURCE 200809L
#include "phase1a_suite.h"
#include "test_ca_pem.h"
#include <arpa/inet.h>
#include <inttypes.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

static uint64_t host_now_us(void *ctx) {
    (void)ctx;
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ULL + (uint64_t)ts.tv_nsec / 1000ULL;
}

static int posix_connect(void *ctx, const char *host, uint16_t port) {
    (void)ctx;
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port = htons(port);
    if (inet_pton(AF_INET, host, &sa.sin_addr) != 1 ||
        connect(fd, (struct sockaddr *)&sa, sizeof(sa)) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}
static int posix_send(void *ctx, int fd, const unsigned char *buf, size_t len) {
    (void)ctx;
    ssize_t r = send(fd, buf, len, 0);
    return (r < 0) ? -1 : (int)r;
}
static int posix_recv(void *ctx, int fd, unsigned char *buf, size_t len) {
    (void)ctx;
    ssize_t r = recv(fd, buf, len, 0);
    return (r < 0) ? -1 : (int)r;
}
static void posix_close(void *ctx, int fd) { (void)ctx; close(fd); }
static int posix_timeout(void *ctx, int fd, uint32_t ms) {
    (void)ctx;
    struct timeval tv;
    tv.tv_sec = (time_t)(ms / 1000u);
    tv.tv_usec = (suseconds_t)((ms % 1000u) * 1000u);
    return setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
}

static void *plain_alloc(void *ctx, size_t n) { (void)ctx; return malloc(n); }
static void plain_free(void *ctx, void *p) { (void)ctx; free(p); }
static void plain_stats(void *ctx, hm_mem_stats_t *out) {
    (void)ctx;
    memset(out, 0, sizeof(*out));
}

/* Non-secret fixture: bytes 0x00..0x1f. Never printed. */
static int provision_seed(const char *dir) {
    char path[192];
    snprintf(path, sizeof(path), "%s/hm_seed.bin", dir);
    unsigned char fake[32];
    for (size_t i = 0; i < sizeof(fake); i++) fake[i] = (unsigned char)i;
    FILE *f = fopen(path, "wb");
    if (!f) return -1;
    size_t w = fwrite(fake, 1, sizeof(fake), f);
    fclose(f);
    return (w == sizeof(fake)) ? 0 : -1;
}

int main(int argc, char **argv) {
    const char *dir = (argc > 1) ? argv[1] : "build/p1a_entropy_host";
    mkdir(dir, 0755);
    if (provision_seed(dir) != 0) {
        printf("PROVISION=FAILED\n");
        return 1;
    }

    hm_sock_ops_t sock = { NULL, posix_connect, posix_send, posix_recv,
                           posix_close, posix_timeout };
    int exit_code = 0;
    for (int mode = 3; mode <= 4; mode++) {
        hm_p1a_report_t rep;
        hm_run_phase1a_suite(mode, &sock, dir, HM_TEST_CA_PEM, sizeof(HM_TEST_CA_PEM),
                             host_now_us, plain_alloc, plain_free, plain_stats,
                             NULL, &rep);
        printf("ARCH=host-arm64 MODE=%d PASS=%" PRIu32 " FAIL=%" PRIu32
               " PARITY=0x%016" PRIx64 " HANDSHAKE_US=%" PRIu64 "\n",
               mode, rep.passed, rep.failed, rep.parity_hash, rep.handshake_us);
        if (rep.failed > 0) {
            printf("FIRST_FAILURE=%s\n", rep.first_failure);
            exit_code = 1;
        }
    }
    return exit_code;
}
