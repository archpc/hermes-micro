#include "hm_store_file.h"
#include "hm_acct.h"
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void hm_file_store_init(hm_file_store_t *fs, const char *base_dir) {
    memset(fs, 0, sizeof(*fs));
    snprintf(fs->base_dir, sizeof(fs->base_dir), "%s", base_dir ? base_dir : ".");
}

static void session_path(const hm_file_store_t *fs, const char *session_id,
                         char *out, size_t cap) {
    snprintf(out, cap, "%s/%.32s.jsonl", fs->base_dir, session_id ? session_id : "default");
}

/*
 * 1 = file ends mid-line (a torn write), 0 = ends on a record boundary or has
 * no data, -1 = I/O error. FAT32 has no atomic append, so a power loss can
 * leave a partial frame; appending directly after it would concatenate the new
 * record onto the fragment and lose both.
 */
static int tail_is_torn(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return -1; }
    long end = ftell(f);
    if (end < 0) { fclose(f); return -1; }
    if (end == 0) { fclose(f); return 0; }
    if (fseek(f, -1, SEEK_END) != 0) { fclose(f); return -1; }
    int last = fgetc(f);
    fclose(f);
    if (last == EOF) return -1;
    return (last == '\n') ? 0 : 1;
}

int hm_file_store_append(void *ctx,
                         const char *session_id,
                         const char *uid,
                         hm_record_kind_t kind,
                         const char *payload,
                         size_t payload_len) {
    hm_file_store_t *fs = (hm_file_store_t *)ctx;
    if (!fs || !session_id || !uid || !payload) return -1;

    fs->append_calls++;
    if (fs->fail_append_on_call > 0 && fs->append_calls == fs->fail_append_on_call) {
        return -1;
    }

    char path[256];
    session_path(fs, session_id, path, sizeof(path));

    uint64_t h = hm_fnv1a64_init();
    h = hm_fnv1a64_update(h, uid, strlen(uid));
    h = hm_fnv1a64_update(h, payload, payload_len);

    FILE *f = fopen(path, "ab");
    if (!f) return -1;

    /* Repair a torn tail before writing: terminate the fragment so the new
     * record starts on its own line. Replay skips the terminated fragment. */
    int torn = tail_is_torn(path);
    if (torn < 0) {
        fclose(f);
        return -1;
    }
    if (torn == 1) {
        if (fputc('\n', f) == EOF) {
            fclose(f);
            return -1;
        }
        fs->torn_tail_repairs++;
    }

    int hdr_n = fprintf(f, "%s\t%d\t%u\t%016" PRIx64 "\t",
                        uid, (int)kind, (unsigned)payload_len, h);
    if (hdr_n < 0) {
        fclose(f);
        return -1;
    }
    if (fwrite(payload, 1, payload_len, f) != payload_len || fputc('\n', f) == EOF) {
        fclose(f);
        return -1;
    }
    if (fflush(f) != 0) {
        fclose(f);
        return -1;
    }
    if (fclose(f) != 0) return -1;
    return 0;
}

int hm_file_store_inject_partial_write(hm_file_store_t *fs,
                                       const char *session_id,
                                       const char *partial_bytes) {
    if (!fs || !session_id || !partial_bytes) return -1;
    char path[256];
    session_path(fs, session_id, path, sizeof(path));
    FILE *f = fopen(path, "ab");
    if (!f) return -1;
    size_t len = strlen(partial_bytes);
    size_t w = fwrite(partial_bytes, 1, len, f);
    fflush(f);
    fclose(f);
    return (w == len) ? 0 : -1;
}

static bool parse_hex_u64(const char *s, uint64_t *out) {
    uint64_t v = 0;
    for (int i = 0; i < 16; i++) {
        char c = s[i];
        v <<= 4;
        if (c >= '0' && c <= '9') v |= (uint64_t)(c - '0');
        else if (c >= 'a' && c <= 'f') v |= (uint64_t)(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') v |= (uint64_t)(c - 'A' + 10);
        else return false;
    }
    *out = v;
    return true;
}

int hm_file_store_replay(void *ctx,
                         const char *session_id,
                         int (*cb)(void *cb_ctx,
                                   const char *uid,
                                   hm_record_kind_t kind,
                                   const char *payload,
                                   size_t payload_len),
                         void *cb_ctx) {
    hm_file_store_t *fs = (hm_file_store_t *)ctx;
    if (!fs || !session_id || !cb) return -1;

    char path[256];
    session_path(fs, session_id, path, sizeof(path));
    FILE *f = fopen(path, "rb");
    if (!f) return 0; /* No prior session file is valid empty history */

    char *line = (char *)malloc(4608);
    if (!line) {
        fclose(f);
        return -1;
    }

    while (fgets(line, 4608, f) != NULL) {
        size_t llen = strlen(line);
        /* Require complete newline-terminated frame; skip truncated trailing writes */
        if (llen == 0 || line[llen - 1] != '\n') {
            fs->corrupted_lines_skipped++;
            continue;
        }
        line[--llen] = '\0';

        char *t1 = strchr(line, '\t');
        if (!t1) { fs->corrupted_lines_skipped++; continue; }
        *t1 = '\0';
        const char *uid = line;

        char *t2 = strchr(t1 + 1, '\t');
        if (!t2) { fs->corrupted_lines_skipped++; continue; }
        *t2 = '\0';
        int kind = atoi(t1 + 1);

        char *t3 = strchr(t2 + 1, '\t');
        if (!t3) { fs->corrupted_lines_skipped++; continue; }
        *t3 = '\0';
        size_t expected_len = (size_t)strtoul(t2 + 1, NULL, 10);

        char *t4 = strchr(t3 + 1, '\t');
        if (!t4 || (t4 - (t3 + 1)) != 16) { fs->corrupted_lines_skipped++; continue; }
        *t4 = '\0';
        uint64_t expected_hash = 0;
        if (!parse_hex_u64(t3 + 1, &expected_hash)) { fs->corrupted_lines_skipped++; continue; }

        const char *payload = t4 + 1;
        size_t actual_len = strlen(payload);
        if (actual_len != expected_len) {
            fs->corrupted_lines_skipped++;
            continue;
        }

        uint64_t h = hm_fnv1a64_init();
        h = hm_fnv1a64_update(h, uid, strlen(uid));
        h = hm_fnv1a64_update(h, payload, actual_len);
        if (h != expected_hash) {
            fs->corrupted_lines_skipped++;
            continue;
        }

        int rc = cb(cb_ctx, uid, (hm_record_kind_t)kind, payload, actual_len);
        if (rc != 0) {
            free(line);
            fclose(f);
            return rc;
        }
    }

    free(line);
    fclose(f);
    return 0;
}
