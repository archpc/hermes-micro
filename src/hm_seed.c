#include "hm_seed.h"

#include <stdio.h>

/*
 * Manual per-boot seed provisioning.
 *
 * Seed material is secret: nothing in this module prints, logs, or
 * otherwise exposes seed bytes. Every temporary buffer that held seed
 * bytes is zeroized before return, and hm_seed_wipe() zeroizes the
 * caller's buffer with a volatile write loop that the compiler must
 * not optimize away.
 */

static void hm_seed_zeroize(void *ptr, size_t len)
{
    volatile unsigned char *p = (volatile unsigned char *)ptr;
    size_t i;

    if (p == NULL) {
        return;
    }
    for (i = 0; i < len; i++) {
        p[i] = 0u;
    }
}

hm_seed_status_t hm_seed_load_once(const char *path, hm_seed_t *out)
{
    /* Temporary read buffer: one extra byte is enough to detect any
     * size larger than HM_SEED_MAX_LEN as HM_SEED_BAD_LEN. */
    unsigned char tmp[HM_SEED_MAX_LEN + 1u];
    FILE *f;
    size_t n;
    size_t i;
    int remove_rc;

    if (out == NULL || path == NULL) {
        return HM_SEED_IO_ERROR;
    }
    if (out->loaded) {
        return HM_SEED_ALREADY_CONSUMED;
    }

    hm_seed_zeroize(tmp, sizeof(tmp));

    f = fopen(path, "rb");
    if (f == NULL) {
        /* Missing or otherwise unopenable file. An empty (but
         * openable) file is handled below as HM_SEED_BAD_LEN. */
        hm_seed_zeroize(tmp, sizeof(tmp));
        return HM_SEED_MISSING;
    }

    n = fread(tmp, 1u, sizeof(tmp), f);
    if (n == sizeof(tmp)) {
        /* 49 or more bytes: not exactly 32 or exactly 48. */
        hm_seed_zeroize(tmp, sizeof(tmp));
        (void)fclose(f);
        return HM_SEED_BAD_LEN;
    }
    if (ferror(f)) {
        hm_seed_zeroize(tmp, sizeof(tmp));
        (void)fclose(f);
        return HM_SEED_IO_ERROR;
    }
    (void)fclose(f);

    if (n != 32u && n != 48u) {
        hm_seed_zeroize(tmp, sizeof(tmp));
        return HM_SEED_BAD_LEN;
    }

    /* Good read: clear any stale bytes in out, then copy. */
    hm_seed_zeroize(out->bytes, sizeof(out->bytes));
    for (i = 0; i < n; i++) {
        out->bytes[i] = tmp[i];
    }
    out->len = n;
    out->loaded = true;

    hm_seed_zeroize(tmp, sizeof(tmp));

    /* Best-effort removal of the source file. Failure is not fatal:
     * the seed is already loaded, and source_removed records it.
     * On HM_SEED_BAD_LEN / HM_SEED_IO_ERROR above, the file is
     * deliberately left in place. */
    remove_rc = remove(path);
    out->source_removed = (remove_rc == 0);

    return HM_SEED_OK;
}

void hm_seed_wipe(hm_seed_t *s)
{
    if (s == NULL) {
        return;
    }
    hm_seed_zeroize(s->bytes, sizeof(s->bytes));
    s->loaded = false;
    s->source_removed = false;
    s->len = 0u;
}

bool hm_seed_valid(const hm_seed_t *s)
{
    if (s == NULL || !s->loaded) {
        return false;
    }
    return s->len == 32u || s->len == 48u;
}

bool hm_rtc_plausible(uint64_t unix_now)
{
    return unix_now >= HM_RTC_MIN_UNIX && unix_now < HM_RTC_MAX_UNIX;
}
