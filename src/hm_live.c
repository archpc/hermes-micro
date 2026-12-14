#include "hm_live.h"

#include <stdio.h>
#include <string.h>

#if defined(__APPLE__) || defined(__linux__)
#include <arpa/inet.h>
#include <netdb.h>
#include <sys/socket.h>
#endif

void hm_live_wipe(void *buf, size_t len) {
    volatile unsigned char *p = (volatile unsigned char *)buf;
    if (!p) return;
    while (len--) *p++ = 0;
}

hm_live_status_t hm_live_load_api_key(const char *path, char *out, size_t cap) {
    if (!path || !out || cap == 0) return HM_LIVE_IO_ERROR;
    hm_live_wipe(out, cap);

    FILE *f = fopen(path, "rb");
    if (!f) return HM_LIVE_MISSING;

    char raw[HM_API_KEY_MAX + 64];
    size_t n = fread(raw, 1, sizeof(raw), f);
    bool read_error = (ferror(f) != 0);
    fclose(f);
    if (read_error) {
        hm_live_wipe(raw, sizeof(raw));
        return HM_LIVE_IO_ERROR;
    }
    /* Reject an obviously oversized credential instead of silently truncating. */
    if (n > HM_API_KEY_MAX) {
        hm_live_wipe(raw, sizeof(raw));
        return HM_LIVE_TOO_LONG;
    }

    size_t start = 0;
    while (start < n && (raw[start] == ' ' || raw[start] == '\t' ||
                         raw[start] == '\r' || raw[start] == '\n')) {
        start++;
    }
    size_t end = n;
    while (end > start && (raw[end - 1] == ' ' || raw[end - 1] == '\t' ||
                           raw[end - 1] == '\r' || raw[end - 1] == '\n')) {
        end--;
    }
    size_t len = end - start;

    if (len == 0) {
        hm_live_wipe(raw, sizeof(raw));
        return HM_LIVE_EMPTY;
    }
    if (len + 1 > cap) {
        hm_live_wipe(raw, sizeof(raw));
        return HM_LIVE_TOO_LONG;
    }

    memcpy(out, raw + start, len);
    out[len] = '\0';
    hm_live_wipe(raw, sizeof(raw));
    return HM_LIVE_OK;
}

#if defined(__APPLE__) || defined(__linux__)
bool hm_live_resolve(const char *host, char *ip_out, size_t cap) {
    if (!host || !ip_out || cap < 8) return false;
    ip_out[0] = '\0';

    struct addrinfo hints;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;

    struct addrinfo *res = NULL;
    if (getaddrinfo(host, NULL, &hints, &res) != 0 || !res) return false;

    bool ok = false;
    for (struct addrinfo *ai = res; ai; ai = ai->ai_next) {
        if (ai->ai_family != AF_INET || !ai->ai_addr) continue;
        const struct sockaddr_in *sa = (const struct sockaddr_in *)ai->ai_addr;
        if (inet_ntop(AF_INET, &sa->sin_addr, ip_out, (socklen_t)cap)) {
            ok = true;
            break;
        }
    }
    freeaddrinfo(res);
    if (!ok) ip_out[0] = '\0';
    return ok;
}
#endif
