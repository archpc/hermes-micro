#define _POSIX_C_SOURCE 200809L
#include "phase1a_suite.h"
#include "mbedtls/platform.h"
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
    if (inet_pton(AF_INET, host, &sa.sin_addr) != 1) {
        close(fd);
        return -1;
    }
    if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) != 0) {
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

static void posix_close(void *ctx, int fd) {
    (void)ctx;
    close(fd);
}

static int posix_timeout(void *ctx, int fd, uint32_t ms) {
    (void)ctx;
    struct timeval tv;
    tv.tv_sec = (time_t)(ms / 1000u);
    tv.tv_usec = (suseconds_t)((ms % 1000u) * 1000u);
    return setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
}

int main(int argc, char **argv) {
    int mode = (argc > 1) ? atoi(argv[1]) : 1;
    const char *store_dir = (argc > 2) ? argv[2] : "build/p1a_host_store";
    mkdir(store_dir, 0755);

    mbedtls_platform_set_calloc_free(tracked_calloc, tracked_free_1);

    hm_sock_ops_t sock = { NULL, posix_connect, posix_send, posix_recv, posix_close,
                           posix_timeout };
    hm_p1a_report_t rep;

    hm_run_phase1a_suite(mode, &sock, store_dir,
                         HM_TEST_CA_PEM, sizeof(HM_TEST_CA_PEM),
                         host_now_us, tracked_alloc, tracked_free, tracked_stats,
                         NULL, &rep);

    printf("ARCH=host-arm64 RUN=%d PASS=%" PRIu32 " FAIL=%" PRIu32
           " PARITY=0x%016" PRIx64 " HANDSHAKE_US=%" PRIu64
           " TIME_US=%" PRIu64 " PEAK_BYTES=%zu LEAK_BYTES=%zu\n",
           mode, rep.passed, rep.failed, rep.parity_hash, rep.handshake_us,
           rep.elapsed_us, rep.peak_bytes, rep.current_bytes);
    if (rep.failed > 0) {
        printf("FIRST_FAILURE=%s\n", rep.first_failure);
        return 1;
    }
    return 0;
}
