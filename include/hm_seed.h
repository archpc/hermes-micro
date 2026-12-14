#ifndef HM_SEED_H
#define HM_SEED_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define HM_SEED_MIN_LEN 32u
#define HM_SEED_MAX_LEN 48u
#define HM_RTC_MIN_UNIX 1767225600ull  /* 2026-01-01T00:00:00Z */
#define HM_RTC_MAX_UNIX 4102444800ull  /* 2100-01-01T00:00:00Z */

typedef enum hm_seed_status {
    HM_SEED_OK = 0,
    HM_SEED_MISSING = -1,        /* file absent or empty */
    HM_SEED_BAD_LEN = -2,        /* size not exactly 32 or exactly 48 */
    HM_SEED_IO_ERROR = -3,       /* open/read failure */
    HM_SEED_ALREADY_CONSUMED = -4
} hm_seed_status_t;

typedef struct hm_seed {
    bool     loaded;
    bool     source_removed;     /* false if remove() failed after a good read */
    size_t   len;
    unsigned char bytes[HM_SEED_MAX_LEN];
} hm_seed_t;

hm_seed_status_t hm_seed_load_once(const char *path, hm_seed_t *out);
void hm_seed_wipe(hm_seed_t *s);
bool hm_seed_valid(const hm_seed_t *s);
bool hm_rtc_plausible(uint64_t unix_now);

#endif  /* HM_SEED_H */
