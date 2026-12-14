#ifndef HM_STORE_FILE_H
#define HM_STORE_FILE_H

#include "hm_hal.h"
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct hm_file_store {
    char   base_dir[128];       /* e.g. "sd:/hermes/sessions" or "/tmp/hm-sessions" */
    int    fail_append_on_call; /* 1-based fault injection for testing; 0 = off */
    int    append_calls;
    size_t corrupted_lines_skipped;
    size_t torn_tail_repairs;    /* partial trailing lines terminated before append */
} hm_file_store_t;

void hm_file_store_init(hm_file_store_t *fs, const char *base_dir);

/* HAL-compatible callbacks */
int hm_file_store_append(void *ctx,
                         const char *session_id,
                         const char *uid,
                         hm_record_kind_t kind,
                         const char *payload,
                         size_t payload_len);

int hm_file_store_replay(void *ctx,
                         const char *session_id,
                         int (*cb)(void *cb_ctx,
                                   const char *uid,
                                   hm_record_kind_t kind,
                                   const char *payload,
                                   size_t payload_len),
                         void *cb_ctx);

/* Test helper: append a truncated partial line to simulate power loss mid-write */
int hm_file_store_inject_partial_write(hm_file_store_t *fs,
                                       const char *session_id,
                                       const char *partial_bytes);

#ifdef __cplusplus
}
#endif

#endif /* HM_STORE_FILE_H */
