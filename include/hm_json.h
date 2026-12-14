#ifndef HM_JSON_H
#define HM_JSON_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum hm_jtype {
    HM_J_UNDEFINED = 0,
    HM_J_OBJECT    = 1,
    HM_J_ARRAY     = 2,
    HM_J_STRING    = 3,
    HM_J_PRIMITIVE = 4
} hm_jtype_t;

typedef struct hm_jtok {
    hm_jtype_t type;
    int        start;
    int        end;
    int        size;   /* number of child tokens (key-value pairs for obj, items for arr) */
    int        parent; /* index of parent token, or -1 */
} hm_jtok_t;

/*
 * Parse JSON into a caller-supplied token array (zero dynamic allocation).
 * Returns number of tokens parsed (>= 1), or negative error code:
 *   -1: invalid JSON
 *   -2: token buffer too small
 *   -3: incomplete JSON
 */
int hm_json_parse(const char *js, size_t len, hm_jtok_t *tokens, size_t max_tokens);

/* Compare a string token against a C string */
bool hm_json_streq(const char *js, const hm_jtok_t *tok, const char *s);

/* Find value token index for `key` inside object token `obj_idx`, or -1 if absent */
int hm_json_obj_get(const char *js, const hm_jtok_t *toks, int ntoks, int obj_idx, const char *key);

/* Find element token index `elem_i` inside array token `arr_idx`, or -1 if out of bounds */
int hm_json_arr_get(const hm_jtok_t *toks, int ntoks, int arr_idx, int elem_i);

/*
 * Unescape a JSON string token into `out` (NUL-terminated). Returns written
 * length or -1. Supports \" \\ \/ \b \f \n \r \t and \uXXXX (BMP and
 * surrogate pairs, emitted as UTF-8). \u0000 is an error: the API returns a
 * NUL-terminated C string, so an embedded NUL cannot be represented and is
 * unsupported. Any malformed escape (short/non-hex \u digits, lone or
 * unmatched surrogate, unknown escape) is a hard error: returns -1 and
 * sets out[0]='\0' when out/out_cap permit, with no partial output.
 */
int hm_json_unescape(const char *js, const hm_jtok_t *tok, char *out, size_t out_cap);

/* Parse integer from primitive token. Returns true on success. */
bool hm_json_get_i64(const char *js, const hm_jtok_t *tok, int64_t *out);

/* Escape `src` as a JSON string (without surrounding quotes) into `out`. Returns written len or -1. */
int hm_json_escape(const char *src, size_t src_len, char *out, size_t out_cap);

/* Exact escaped length of `src` (no NUL), for capacity preflight before escaping. */
size_t hm_json_escape_len(const char *src, size_t src_len);

/*
 * Bounded JSON writer. A NULL buf is a pure sizing pass: nothing is written and
 * only `len` is meaningful. Any write that would not fit sets `overflow`; callers
 * must treat that as a hard failure instead of sending truncated JSON.
 */
typedef struct hm_jw {
    char  *buf;
    size_t cap;
    size_t len;
    bool   overflow;
} hm_jw_t;

void hm_jw_init(hm_jw_t *w, char *buf, size_t cap);
void hm_jw_raw(hm_jw_t *w, const char *s, size_t n);
void hm_jw_lit(hm_jw_t *w, const char *s);
void hm_jw_esc(hm_jw_t *w, const char *s, size_t n);

/* NUL-terminate a real buffer. False on overflow or missing space. */
bool hm_jw_finish(hm_jw_t *w);

#ifdef __cplusplus
}
#endif

#endif /* HM_JSON_H */
