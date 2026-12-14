#include "hm_json.h"
#include <string.h>

static int alloc_tok(hm_jtok_t *toks, size_t max_toks, size_t *pos,
                     hm_jtype_t type, int start, int end, int parent) {
    if (*pos >= max_toks) return -2;
    int idx = (int)(*pos);
    toks[idx].type = type;
    toks[idx].start = start;
    toks[idx].end = end;
    toks[idx].size = 0;
    toks[idx].parent = parent;
    (*pos)++;
    return idx;
}

static int parse_string(const char *js, size_t len, size_t *i,
                        hm_jtok_t *toks, size_t max_toks, size_t *tpos, int parent) {
    size_t start = *i + 1;
    (*i)++;
    while (*i < len) {
        char c = js[*i];
        if (c == '\"') {
            int idx = alloc_tok(toks, max_toks, tpos, HM_J_STRING, (int)start, (int)(*i), parent);
            if (idx < 0) return idx;
            return idx;
        }
        if (c == '\\') {
            (*i)++;
            if (*i >= len) return -3;
        }
        (*i)++;
    }
    return -3;
}

static int parse_primitive(const char *js, size_t len, size_t *i,
                           hm_jtok_t *toks, size_t max_toks, size_t *tpos, int parent) {
    size_t start = *i;
    while (*i < len) {
        char c = js[*i];
        if (c == '\t' || c == '\r' || c == '\n' || c == ' ' ||
            c == ',' || c == ']' || c == '}') {
            break;
        }
        if (c < 32 || c == '\"') return -1;
        (*i)++;
    }
    int idx = alloc_tok(toks, max_toks, tpos, HM_J_PRIMITIVE, (int)start, (int)(*i), parent);
    if (idx < 0) return idx;
    (*i)--;
    return idx;
}

int hm_json_parse(const char *js, size_t len, hm_jtok_t *tokens, size_t max_tokens) {
    if (!js || !tokens || max_tokens == 0) return -1;
    size_t tpos = 0;
    int super = -1;

    for (size_t i = 0; i < len; i++) {
        char c = js[i];
        switch (c) {
        case '{':
        case '[': {
            int idx = alloc_tok(tokens, max_tokens, &tpos,
                                (c == '{') ? HM_J_OBJECT : HM_J_ARRAY,
                                (int)i, -1, super);
            if (idx < 0) return idx;
            if (super != -1) {
                tokens[super].size++;
            }
            super = idx;
            break;
        }
        case '}':
        case ']': {
            hm_jtype_t want = (c == '}') ? HM_J_OBJECT : HM_J_ARRAY;
            int found = -1;
            for (int k = (int)tpos - 1; k >= 0; k--) {
                if (tokens[k].start != -1 && tokens[k].end == -1) {
                    if (tokens[k].type != want) return -1;
                    tokens[k].end = (int)i + 1;
                    super = tokens[k].parent;
                    found = k;
                    break;
                }
            }
            if (found < 0) return -1;
            break;
        }
        case '\"': {
            int idx = parse_string(js, len, &i, tokens, max_tokens, &tpos, super);
            if (idx < 0) return idx;
            if (super != -1) {
                tokens[super].size++;
            }
            break;
        }
        case '\t':
        case '\r':
        case '\n':
        case ' ':
            break;
        case ':':
            if (tpos == 0) return -1;
            super = (int)tpos - 1;
            break;
        case ',':
            if (super != -1 && tokens[super].type != HM_J_ARRAY && tokens[super].type != HM_J_OBJECT) {
                super = tokens[super].parent;
            }
            break;
        default: {
            int idx = parse_primitive(js, len, &i, tokens, max_tokens, &tpos, super);
            if (idx < 0) return idx;
            if (super != -1) {
                tokens[super].size++;
            }
            break;
        }
        }
    }

    for (int k = (int)tpos - 1; k >= 0; k--) {
        if (tokens[k].start != -1 && tokens[k].end == -1) {
            return -3;
        }
    }
    return (int)tpos;
}

bool hm_json_streq(const char *js, const hm_jtok_t *tok, const char *s) {
    if (!js || !tok || !s || tok->type != HM_J_STRING) return false;
    size_t slen = strlen(s);
    size_t tlen = (size_t)(tok->end - tok->start);
    return tlen == slen && memcmp(js + tok->start, s, slen) == 0;
}

static int skip_token(const hm_jtok_t *toks, int ntoks, int idx) {
    if (idx < 0 || idx >= ntoks) return ntoks;
    int next = idx + 1;
    if (toks[idx].type == HM_J_OBJECT || toks[idx].type == HM_J_ARRAY) {
        int end_pos = toks[idx].end;
        while (next < ntoks && toks[next].start < end_pos) {
            next++;
        }
    }
    return next;
}

int hm_json_obj_get(const char *js, const hm_jtok_t *toks, int ntoks, int obj_idx, const char *key) {
    if (obj_idx < 0 || obj_idx >= ntoks || toks[obj_idx].type != HM_J_OBJECT) return -1;
    int end_pos = toks[obj_idx].end;
    int i = obj_idx + 1;
    while (i < ntoks && toks[i].start < end_pos) {
        int val_idx = i + 1;
        if (val_idx >= ntoks) return -1;
        if (hm_json_streq(js, &toks[i], key)) {
            return val_idx;
        }
        i = skip_token(toks, ntoks, val_idx);
    }
    return -1;
}

int hm_json_arr_get(const hm_jtok_t *toks, int ntoks, int arr_idx, int elem_i) {
    if (arr_idx < 0 || arr_idx >= ntoks || toks[arr_idx].type != HM_J_ARRAY || elem_i < 0) {
        return -1;
    }
    int end_pos = toks[arr_idx].end;
    int i = arr_idx + 1;
    int cur = 0;
    while (i < ntoks && toks[i].start < end_pos) {
        if (cur == elem_i) return i;
        i = skip_token(toks, ntoks, i);
        cur++;
    }
    return -1;
}

int hm_json_unescape(const char *js, const hm_jtok_t *tok, char *out, size_t out_cap) {
    if (!js || !tok || !out || out_cap == 0) return -1;
    if (tok->type != HM_J_STRING) return -1;
    size_t w = 0;
    for (int i = tok->start; i < tok->end; i++) {
        char c = js[i];
        if (c == '\\' && i + 1 < tok->end) {
            i++;
            char e = js[i];
            switch (e) {
            case '\"': c = '\"'; break;
            case '\\': c = '\\'; break;
            case '/':  c = '/';  break;
            case 'b':  c = '\b'; break;
            case 'f':  c = '\f'; break;
            case 'n':  c = '\n'; break;
            case 'r':  c = '\r'; break;
            case 't':  c = '\t'; break;
            default:   c = e;    break;
            }
        }
        if (w + 1 >= out_cap) {
            out[w] = '\0';
            return -1;
        }
        out[w++] = c;
    }
    out[w] = '\0';
    return (int)w;
}

bool hm_json_get_i64(const char *js, const hm_jtok_t *tok, int64_t *out) {
    if (!js || !tok || !out || tok->type != HM_J_PRIMITIVE) return false;
    int i = tok->start;
    if (i >= tok->end) return false;
    bool neg = false;
    if (js[i] == '-') {
        neg = true;
        i++;
    }
    if (i >= tok->end) return false;
    int64_t val = 0;
    for (; i < tok->end; i++) {
        if (js[i] < '0' || js[i] > '9') return false;
        val = val * 10 + (js[i] - '0');
    }
    *out = neg ? -val : val;
    return true;
}

void hm_jw_init(hm_jw_t *w, char *buf, size_t cap) {
    w->buf = buf;
    w->cap = cap;
    w->len = 0;
    w->overflow = false;
}

void hm_jw_raw(hm_jw_t *w, const char *s, size_t n) {
    if (w->buf) {
        if (w->len + n >= w->cap) w->overflow = true;
        else memcpy(w->buf + w->len, s, n);
    }
    w->len += n;
}

void hm_jw_lit(hm_jw_t *w, const char *s) { hm_jw_raw(w, s, strlen(s)); }

void hm_jw_esc(hm_jw_t *w, const char *s, size_t n) {
    size_t esc = hm_json_escape_len(s, n);
    if (w->buf) {
        if (w->len + esc >= w->cap) {
            w->overflow = true;
        } else if (hm_json_escape(s, n, w->buf + w->len, w->cap - w->len) < 0) {
            w->overflow = true;
        }
    }
    w->len += esc;
}

bool hm_jw_finish(hm_jw_t *w) {
    if (!w->buf) return !w->overflow;
    if (w->overflow || w->len >= w->cap) {
        w->overflow = true;
        return false;
    }
    w->buf[w->len] = '\0';
    return true;
}

size_t hm_json_escape_len(const char *src, size_t src_len) {
    if (!src) return 0;
    size_t w = 0;
    for (size_t i = 0; i < src_len; i++) {
        unsigned char c = (unsigned char)src[i];
        w += (c == '"' || c == '\\' || c == '\n' || c == '\r' || c == '\t') ? 2u : 1u;
    }
    return w;
}

int hm_json_escape(const char *src, size_t src_len, char *out, size_t out_cap) {
    if (!out || out_cap == 0) return -1;
    size_t w = 0;
    for (size_t i = 0; i < src_len; i++) {
        unsigned char c = (unsigned char)src[i];
        const char *esc = NULL;
        switch (c) {
        case '\"': esc = "\\\""; break;
        case '\\': esc = "\\\\"; break;
        case '\n': esc = "\\n";  break;
        case '\r': esc = "\\r";  break;
        case '\t': esc = "\\t";  break;
        default: break;
        }
        if (esc) {
            if (w + 2 >= out_cap) return -1;
            out[w++] = esc[0];
            out[w++] = esc[1];
        } else {
            if (w + 1 >= out_cap) return -1;
            out[w++] = (char)c;
        }
    }
    out[w] = '\0';
    return (int)w;
}
