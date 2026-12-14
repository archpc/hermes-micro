#include "test_live_suite.h"
#include "hm_acct.h"
#include "hm_live.h"

#include <stdio.h>
#include <string.h>

static void check(hm_test_report_t *rep, bool cond, const char *name) {
    unsigned char tag = cond ? 1 : 0;
    rep->parity_hash = hm_fnv1a64_update(rep->parity_hash, name, strlen(name));
    rep->parity_hash = hm_fnv1a64_update(rep->parity_hash, &tag, 1);
    if (cond) {
        rep->passed++;
    } else {
        rep->failed++;
        printf("FAIL_CHECK=%s\n", name);
        if (rep->first_failure[0] == '\0') {
            snprintf(rep->first_failure, sizeof(rep->first_failure), "%s", name);
        }
    }
}

static int write_file(const char *path, const char *data, size_t len) {
    FILE *f = fopen(path, "wb");
    if (!f) return -1;
    size_t w = fwrite(data, 1, len, f);
    fclose(f);
    return (w == len) ? 0 : -1;
}

void hm_run_live_suite(const char *tmp_dir, hm_test_report_t *out) {
    if (!tmp_dir || !out) return;

    char path[192];
    snprintf(path, sizeof(path), "%s/live_key_ok.txt", tmp_dir);
    char key[HM_API_KEY_MAX];

    /* 1. Trimmed credential */
    int wrote = write_file(path, "  \r\n sk-test-abc123 \t\n", 22);
    hm_live_status_t st = hm_live_load_api_key(path, key, sizeof(key));
    check(out, wrote == 0 && st == HM_LIVE_OK && strcmp(key, "sk-test-abc123") == 0,
          "live_key_trimmed");
    remove(path);

    /* 2. Missing file */
    st = hm_live_load_api_key("sd:/definitely-not-present-key.txt", key, sizeof(key));
    check(out, st == HM_LIVE_MISSING, "live_key_missing");

    /* 3. Whitespace-only file is empty, not a credential */
    snprintf(path, sizeof(path), "%s/live_key_empty.txt", tmp_dir);
    wrote = write_file(path, " \r\n\t\n", 5);
    st = hm_live_load_api_key(path, key, sizeof(key));
    check(out, wrote == 0 && st == HM_LIVE_EMPTY && key[0] == '\0', "live_key_whitespace_empty");
    remove(path);

    /* 4. Oversized credential is rejected, never truncated */
    snprintf(path, sizeof(path), "%s/live_key_long.txt", tmp_dir);
    char big[HM_API_KEY_MAX + 32];
    memset(big, 'k', sizeof(big));
    wrote = write_file(path, big, sizeof(big));
    st = hm_live_load_api_key(path, key, sizeof(key));
    check(out, wrote == 0 && st == HM_LIVE_TOO_LONG, "live_key_too_long_rejected");
    remove(path);

    /* 5. Small destination buffer is a refusal, not a partial key */
    snprintf(path, sizeof(path), "%s/live_key_small.txt", tmp_dir);
    wrote = write_file(path, "sk-0123456789abcdef\n", 20);
    char small[8];
    st = hm_live_load_api_key(path, small, sizeof(small));
    check(out, wrote == 0 && st == HM_LIVE_TOO_LONG, "live_key_short_buffer_rejected");
    remove(path);

    /* 6. Wipe clears the buffer */
    char secret[32];
    memset(secret, 'x', sizeof(secret));
    hm_live_wipe(secret, sizeof(secret));
    bool cleared = true;
    for (size_t i = 0; i < sizeof(secret); i++) {
        if (secret[i] != 0) cleared = false;
    }
    check(out, cleared, "live_wipe_zeroes");

    /* 7. NULL arguments are refused */
    check(out, hm_live_load_api_key(NULL, key, sizeof(key)) == HM_LIVE_IO_ERROR &&
                   hm_live_load_api_key("sd:/x", NULL, sizeof(key)) == HM_LIVE_IO_ERROR,
          "live_key_null_args");
}
