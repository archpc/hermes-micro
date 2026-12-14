#include "test_seed_suite.h"

#include "hm_acct.h"
#include "hm_seed.h"

#include <stdio.h>
#include <string.h>

/*
 * Host tests for hm_seed / hm_rtc_plausible.
 *
 * Fixture bytes are NON-SECRET, obviously fake test patterns
 * (0x00, 0x01, 0x02, ...). They are not seed material. They are
 * never printed: checks compare in memory with memcmp and record
 * only name + pass/fail, mixing both into the FNV-1a digest.
 *
 * Files are written only under the caller-supplied tmp_dir, with a
 * fixed "hmseed_" prefix plus a per-case tag (the caller is expected
 * to pass a per-run unique tmp_dir, e.g. from mkdtemp in the host
 * harness). Every fixture file is removed again before return.
 */

/*
 * Append one named check to an already-initialized report, using the
 * same name + FNV-1a pattern as tests/test_suite.c, without resetting
 * the report. This helper is the only place in this file that touches
 * hm_test_report_t fields (digest / passed / failed); if the field
 * names in tests/test_suite.h differ, adjust only here.
 */
static void seed_record(hm_test_report_t *report, const char *name, bool passed)
{
    unsigned char tag;

    if (report == NULL || name == NULL) {
        return;
    }
    tag = passed ? 1 : 0;
    report->parity_hash = hm_fnv1a64_update(report->parity_hash, name, strlen(name));
    report->parity_hash = hm_fnv1a64_update(report->parity_hash, &tag, 1);
    if (passed) {
        report->passed++;
    } else {
        report->failed++;
        printf("FAIL_CHECK=%s\n", name);
        if (report->first_failure[0] == '\0') {
            snprintf(report->first_failure, sizeof(report->first_failure), "%s", name);
        }
    }
}

static bool seed_make_path(char *buf, size_t cap, const char *tmp_dir, const char *tag)
{
    int n;

    if (buf == NULL || tmp_dir == NULL || tag == NULL) {
        return false;
    }
    n = snprintf(buf, cap, "%s/hmseed_%s.bin", tmp_dir, tag);
    return n > 0 && (size_t)n < cap;
}

/* Write a non-secret fake fixture: bytes 0x00..len-1. Never printed. */
static bool seed_write_fixture(const char *path, size_t len)
{
    unsigned char buf[HM_SEED_MAX_LEN + 1u];
    FILE *f;
    size_t i;

    if (path == NULL || len > sizeof(buf)) {
        return false;
    }
    for (i = 0; i < len; i++) {
        buf[i] = (unsigned char)i;  /* fake pattern 0x00, 0x01, ... */
    }
    f = fopen(path, "wb");
    if (f == NULL) {
        return false;
    }
    if (len > 0u && fwrite(buf, 1u, len, f) != len) {
        (void)fclose(f);
        (void)remove(path);
        return false;
    }
    return fclose(f) == 0;
}

static bool seed_file_exists(const char *path)
{
    FILE *f;

    if (path == NULL) {
        return false;
    }
    f = fopen(path, "rb");
    if (f == NULL) {
        return false;
    }
    (void)fclose(f);
    return true;
}

static bool seed_bytes_match_fixture(const hm_seed_t *s, size_t len)
{
    unsigned char expected[HM_SEED_MAX_LEN];
    size_t i;

    if (s == NULL || len > sizeof(expected)) {
        return false;
    }
    for (i = 0; i < len; i++) {
        expected[i] = (unsigned char)i;  /* fake pattern, as above */
    }
    return memcmp(s->bytes, expected, len) == 0;
}

static bool seed_all_zero(const unsigned char *buf, size_t len)
{
    size_t i;

    if (buf == NULL) {
        return false;
    }
    for (i = 0; i < len; i++) {
        if (buf[i] != 0u) {
            return false;
        }
    }
    return true;
}

void hm_run_seed_suite(const char *tmp_dir, hm_test_report_t *out)
{
    char path[512];
    char path2[512];
    hm_seed_t seed;
    hm_seed_t seed48;
    hm_seed_t other;
    hm_seed_t manual;
    hm_seed_status_t st;
    bool ok;

    if (out == NULL) {
        return;
    }
    if (tmp_dir == NULL) {
        seed_record(out, "seed_suite_tmp_dir_present", false);
        return;
    }

    /* --- 32-byte accept + file removed --------------------------- */
    memset(&seed, 0, sizeof(seed));
    ok = seed_make_path(path, sizeof(path), tmp_dir, "32") &&
         seed_write_fixture(path, 32u);
    seed_record(out, "seed_32_fixture_written", ok);
    st = ok ? hm_seed_load_once(path, &seed) : HM_SEED_IO_ERROR;
    seed_record(out, "seed_32_load_ok", st == HM_SEED_OK);
    seed_record(out, "seed_32_valid", hm_seed_valid(&seed));
    seed_record(out, "seed_32_len", seed.loaded && seed.len == 32u);
    seed_record(out, "seed_32_bytes_match", seed_bytes_match_fixture(&seed, 32u));
    seed_record(out, "seed_32_source_removed", seed.source_removed);
    seed_record(out, "seed_32_file_removed", !seed_file_exists(path));
    hm_seed_wipe(&seed);

    /* --- 48-byte accept ------------------------------------------ */
    memset(&seed48, 0, sizeof(seed48));
    ok = seed_make_path(path, sizeof(path), tmp_dir, "48") &&
         seed_write_fixture(path, 48u);
    seed_record(out, "seed_48_fixture_written", ok);
    st = ok ? hm_seed_load_once(path, &seed48) : HM_SEED_IO_ERROR;
    seed_record(out, "seed_48_load_ok", st == HM_SEED_OK);
    seed_record(out, "seed_48_valid", hm_seed_valid(&seed48));
    seed_record(out, "seed_48_len", seed48.loaded && seed48.len == 48u);
    seed_record(out, "seed_48_bytes_match", seed_bytes_match_fixture(&seed48, 48u));
    seed_record(out, "seed_48_source_removed", seed48.source_removed);
    seed_record(out, "seed_48_file_removed", !seed_file_exists(path));

    /* --- 31 / 33 / 0 / 49 bytes => BAD_LEN, file retained -------- */
    memset(&other, 0, sizeof(other));
    ok = seed_make_path(path, sizeof(path), tmp_dir, "31") &&
         seed_write_fixture(path, 31u);
    st = ok ? hm_seed_load_once(path, &other) : HM_SEED_OK;
    seed_record(out, "seed_31_bad_len", st == HM_SEED_BAD_LEN);
    seed_record(out, "seed_31_not_loaded", !other.loaded && !hm_seed_valid(&other));
    seed_record(out, "seed_31_file_retained", seed_file_exists(path));
    (void)remove(path);

    memset(&other, 0, sizeof(other));
    ok = seed_make_path(path, sizeof(path), tmp_dir, "33") &&
         seed_write_fixture(path, 33u);
    st = ok ? hm_seed_load_once(path, &other) : HM_SEED_OK;
    seed_record(out, "seed_33_bad_len", st == HM_SEED_BAD_LEN);
    seed_record(out, "seed_33_file_retained", seed_file_exists(path));
    (void)remove(path);

    memset(&other, 0, sizeof(other));
    ok = seed_make_path(path, sizeof(path), tmp_dir, "0") &&
         seed_write_fixture(path, 0u);
    st = ok ? hm_seed_load_once(path, &other) : HM_SEED_OK;
    seed_record(out, "seed_0_bad_len", st == HM_SEED_BAD_LEN);
    seed_record(out, "seed_0_file_retained", seed_file_exists(path));
    (void)remove(path);

    memset(&other, 0, sizeof(other));
    ok = seed_make_path(path, sizeof(path), tmp_dir, "49") &&
         seed_write_fixture(path, 49u);
    st = ok ? hm_seed_load_once(path, &other) : HM_SEED_OK;
    seed_record(out, "seed_49_bad_len", st == HM_SEED_BAD_LEN);
    seed_record(out, "seed_49_file_retained", seed_file_exists(path));
    (void)remove(path);

    /* --- missing path => MISSING --------------------------------- */
    memset(&other, 0, sizeof(other));
    ok = seed_make_path(path, sizeof(path), tmp_dir, "missing");
    st = ok ? hm_seed_load_once(path, &other) : HM_SEED_OK;
    seed_record(out, "seed_missing", st == HM_SEED_MISSING);
    seed_record(out, "seed_missing_not_loaded", !other.loaded && !hm_seed_valid(&other));

    /* --- NULL args => IO_ERROR ----------------------------------- */
    memset(&other, 0, sizeof(other));
    st = hm_seed_load_once(NULL, &other);
    seed_record(out, "seed_null_path_io_error", st == HM_SEED_IO_ERROR && !other.loaded);

    memset(&other, 0, sizeof(other));
    ok = seed_make_path(path, sizeof(path), tmp_dir, "nullout") &&
         seed_write_fixture(path, 32u);
    seed_record(out, "seed_null_out_fixture_written", ok);
    st = hm_seed_load_once(path, NULL);
    seed_record(out, "seed_null_out_io_error", st == HM_SEED_IO_ERROR);
    seed_record(out, "seed_null_out_file_retained", seed_file_exists(path));
    (void)remove(path);

    /* --- double-load => ALREADY_CONSUMED (file not read) --------- */
    /* seed48 still holds the 48-byte fake fixture above. A second
     * load must be refused without reading, removing, or changing
     * the target file, and without altering seed48. */
    ok = seed_make_path(path2, sizeof(path2), tmp_dir, "second") &&
         seed_write_fixture(path2, 32u);
    st = ok ? hm_seed_load_once(path2, &seed48) : HM_SEED_OK;
    seed_record(out, "seed_double_load_already_consumed",
                st == HM_SEED_ALREADY_CONSUMED);
    seed_record(out, "seed_double_load_bytes_unchanged",
                seed48.loaded && seed48.len == 48u &&
                seed_bytes_match_fixture(&seed48, 48u));
    seed_record(out, "seed_double_load_second_file_retained",
                seed_file_exists(path2));
    (void)remove(path2);
    hm_seed_wipe(&seed48);

    /* --- wipe zeroes all 48 bytes and flags ---------------------- */
    memset(&seed48, 0, sizeof(seed48));
    ok = seed_make_path(path, sizeof(path), tmp_dir, "wipe") &&
         seed_write_fixture(path, 48u);
    st = ok ? hm_seed_load_once(path, &seed48) : HM_SEED_IO_ERROR;
    seed_record(out, "seed_wipe_setup_loaded", st == HM_SEED_OK && seed48.loaded);
    hm_seed_wipe(&seed48);
    seed_record(out, "seed_wipe_zeroes_48", seed_all_zero(seed48.bytes, HM_SEED_MAX_LEN));
    seed_record(out, "seed_wipe_flags",
                !seed48.loaded && seed48.len == 0u && !seed48.source_removed);
    seed_record(out, "seed_wipe_valid_false", !hm_seed_valid(&seed48));
    hm_seed_wipe(NULL);
    seed_record(out, "seed_wipe_null_noop", true);

    /* --- hm_seed_valid() cases ----------------------------------- */
    seed_record(out, "seed_valid_null_false", !hm_seed_valid(NULL));

    memset(&manual, 0, sizeof(manual));
    seed_record(out, "seed_valid_fresh_false", !hm_seed_valid(&manual));

    memset(&manual, 0, sizeof(manual));
    manual.loaded = true;
    manual.len = 32u;
    seed_record(out, "seed_valid_manual_32_true", hm_seed_valid(&manual));

    memset(&manual, 0, sizeof(manual));
    manual.loaded = true;
    manual.len = 48u;
    seed_record(out, "seed_valid_manual_48_true", hm_seed_valid(&manual));

    memset(&manual, 0, sizeof(manual));
    manual.loaded = true;
    manual.len = 31u;
    seed_record(out, "seed_valid_manual_31_false", !hm_seed_valid(&manual));

    memset(&manual, 0, sizeof(manual));
    manual.loaded = true;
    manual.len = 0u;
    seed_record(out, "seed_valid_manual_0_false", !hm_seed_valid(&manual));

    memset(&manual, 0, sizeof(manual));
    manual.loaded = false;
    manual.len = 32u;
    seed_record(out, "seed_valid_manual_unloaded_32_false", !hm_seed_valid(&manual));

    /* --- RTC plausibility boundaries ----------------------------- */
    seed_record(out, "seed_rtc_min_minus1_false",
                !hm_rtc_plausible(HM_RTC_MIN_UNIX - 1ull));
    seed_record(out, "seed_rtc_min_true", hm_rtc_plausible(HM_RTC_MIN_UNIX));
    seed_record(out, "seed_rtc_max_minus1_true",
                hm_rtc_plausible(HM_RTC_MAX_UNIX - 1ull));
    seed_record(out, "seed_rtc_max_false", !hm_rtc_plausible(HM_RTC_MAX_UNIX));
    seed_record(out, "seed_rtc_zero_false", !hm_rtc_plausible(0ull));
}
