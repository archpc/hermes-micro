#include "hm_approval.h"
#include <ctype.h>
#include <stdio.h>
#include <string.h>

static void copy_str(char *dst, size_t cap, const char *src) {
    if (!dst || cap == 0) return;
    if (!src) { dst[0] = '\0'; return; }
    size_t n = strlen(src);
    if (n >= cap) n = cap - 1;
    memcpy(dst, src, n);
    dst[n] = '\0';
}

void hm_approval_init(hm_approval_policy_t *pol,
                      hm_approval_mode_t mode,
                      bool yolo,
                      bool unattended) {
    memset(pol, 0, sizeof(*pol));
    /* Unknown modes fail-closed to manual */
    if (mode != HM_APPROVAL_MANUAL && mode != HM_APPROVAL_SMART && mode != HM_APPROVAL_OFF) {
        mode = HM_APPROVAL_MANUAL;
    }
    pol->mode = mode;
    pol->yolo_frozen = yolo;
    pol->unattended = unattended;
    pol->unattended_allow = false;
    pol->timeout_s = 300;
}

bool hm_approval_add_deny(hm_approval_policy_t *pol, const char *pattern) {
    if (!pol || !pattern || pol->user_deny_count >= HM_MAX_RULES) return false;
    copy_str(pol->user_deny[pol->user_deny_count++], HM_RULE_LEN, pattern);
    return true;
}

static bool is_simple_command(const char *cmd) {
    for (const char *p = cmd; *p; p++) {
        if (*p == ';' || *p == '|' || *p == '&' || *p == '`' ||
            *p == '$' || *p == '>' || *p == '<' || *p == '\n') {
            return false;
        }
    }
    return true;
}

bool hm_approval_add_allow(hm_approval_policy_t *pol, const char *exact_simple_cmd) {
    if (!pol || !exact_simple_cmd || pol->allowlist_count >= HM_MAX_RULES) return false;
    if (!is_simple_command(exact_simple_cmd)) return false;
    copy_str(pol->allowlist[pol->allowlist_count++], HM_RULE_LEN, exact_simple_cmd);
    return true;
}

/* Normalize command: strip backslash-newline, collapse whitespace, lowercase copy for scanning */
static void normalize_cmd(const char *cmd, char *out, size_t cap) {
    size_t w = 0;
    for (size_t i = 0; cmd && cmd[i] && w + 1 < cap; i++) {
        if (cmd[i] == '\\' && cmd[i + 1] == '\n') {
            i++;
            continue;
        }
        char c = cmd[i];
        if (c == '\t' || c == '\r' || c == '\n') c = ' ';
        out[w++] = (char)tolower((unsigned char)c);
    }
    out[w] = '\0';
}

static bool is_ident_boundary(char c) {
    return c == '\0' || isspace((unsigned char)c) ||
           c == ';' || c == '|' || c == '&' || c == '(' || c == ')' ||
           c == '\"' || c == '\'' || c == '/';
}

/* Detects sudo/doas/pkexec/sudoedit across env assignments, wrappers, and nested shells */
bool hm_detect_privileged_command(const char *cmd, char *reason_out, size_t reason_cap) {
    if (!cmd) return false;
    char norm[512];
    normalize_cmd(cmd, norm, sizeof(norm));

    static const char *const priv_bins[] = { "sudo", "doas", "pkexec", "sudoedit" };
    for (size_t b = 0; b < sizeof(priv_bins) / sizeof(priv_bins[0]); b++) {
        const char *needle = priv_bins[b];
        size_t nlen = strlen(needle);
        const char *p = norm;
        while ((p = strstr(p, needle)) != NULL) {
            bool left_ok = (p == norm) || is_ident_boundary(*(p - 1));
            bool right_ok = is_ident_boundary(p[nlen]);
            if (left_ok && right_ok) {
                if (reason_out) {
                    snprintf(reason_out, reason_cap,
                             "floor: privilege elevation disabled (%s)", needle);
                }
                return true;
            }
            p += nlen;
        }
    }
    return false;
}

static bool detect_hardline_floor(const char *cmd, char *reason_out, size_t reason_cap) {
    char norm[512];
    normalize_cmd(cmd, norm, sizeof(norm));

    static const char *const hardlines[] = {
        "rm -rf /",
        "rm -fr /",
        "mkfs.",
        "dd if=/dev/zero of=/dev/",
        ":(){ :|:& };:"
    };
    for (size_t i = 0; i < sizeof(hardlines) / sizeof(hardlines[0]); i++) {
        if (strstr(norm, hardlines[i]) != NULL) {
            copy_str(reason_out, reason_cap, "floor: hardline destructive command blocked");
            return true;
        }
    }
    return false;
}

static bool matches_list(char list[][HM_RULE_LEN], size_t count, const char *cmd) {
    for (size_t i = 0; i < count; i++) {
        if (strcmp(list[i], cmd) == 0) return true;
    }
    return false;
}

static bool matches_substr_list(char list[][HM_RULE_LEN], size_t count, const char *cmd) {
    for (size_t i = 0; i < count; i++) {
        if (list[i][0] && strstr(cmd, list[i]) != NULL) return true;
    }
    return false;
}

hm_approval_result_t hm_approval_check(hm_approval_policy_t *pol,
                                       const hm_hal_t *hal,
                                       const char *tool_name,
                                       const char *command,
                                       bool requires_approval) {
    hm_approval_result_t res;
    memset(&res, 0, sizeof(res));
    res.verdict = HM_VERDICT_DENY;
    res.approved = false;

    const char *cmd = command ? command : "";

    /* 1. Unconditional floors (survive mode:off, yolo, unattended) */
    if (hm_detect_privileged_command(cmd, res.reason, sizeof(res.reason))) {
        res.floor_blocked = true;
        return res;
    }
    if (detect_hardline_floor(cmd, res.reason, sizeof(res.reason))) {
        res.floor_blocked = true;
        return res;
    }
    if (matches_substr_list(pol->user_deny, pol->user_deny_count, cmd)) {
        res.floor_blocked = true;
        copy_str(res.reason, sizeof(res.reason), "floor: matched user deny rule");
        return res;
    }

    if (!requires_approval) {
        res.verdict = HM_VERDICT_ALLOW;
        res.approved = true;
        copy_str(res.reason, sizeof(res.reason), "tool does not require approval");
        return res;
    }

    /* 2. Frozen YOLO / mode:off */
    if (pol->yolo_frozen || pol->mode == HM_APPROVAL_OFF) {
        res.verdict = HM_VERDICT_ALLOW;
        res.approved = true;
        copy_str(res.reason, sizeof(res.reason), "allowed by startup yolo/off mode");
        return res;
    }

    /* 3. Exact simple-command allowlist / session allowlist */
    if (is_simple_command(cmd) &&
        (matches_list(pol->allowlist, pol->allowlist_count, cmd) ||
         matches_list(pol->session_allow, pol->session_allow_count, cmd))) {
        res.verdict = HM_VERDICT_ALLOW;
        res.approved = true;
        copy_str(res.reason, sizeof(res.reason), "allowed by allowlist");
        return res;
    }

    /* 4. Unattended mode (defaults to DENY) */
    if (pol->unattended) {
        if (pol->unattended_allow) {
            res.verdict = HM_VERDICT_ALLOW;
            res.approved = true;
            copy_str(res.reason, sizeof(res.reason), "allowed by unattended_allow");
        } else {
            copy_str(res.reason, sizeof(res.reason), "denied: unattended mode defaults to deny");
        }
        return res;
    }

    /* 5. Interactive human prompt (fail-closed on NULL callback, timeout, error, deny) */
    if (!hal || !hal->approval_prompt) {
        copy_str(res.reason, sizeof(res.reason), "denied: no interactive approval prompt");
        return res;
    }

    hm_prompt_reply_t reply = hal->approval_prompt(hal->ctx, tool_name, cmd,
                                                   "approval required", pol->timeout_s);
    switch (reply) {
    case HM_PROMPT_ONCE:
        res.verdict = HM_VERDICT_ALLOW;
        res.approved = true;
        copy_str(res.reason, sizeof(res.reason), "approved once");
        return res;
    case HM_PROMPT_SESSION:
        if (is_simple_command(cmd) && pol->session_allow_count < HM_MAX_RULES) {
            copy_str(pol->session_allow[pol->session_allow_count++], HM_RULE_LEN, cmd);
        }
        res.verdict = HM_VERDICT_ALLOW;
        res.approved = true;
        copy_str(res.reason, sizeof(res.reason), "approved for session");
        return res;
    case HM_PROMPT_ALWAYS:
        hm_approval_add_allow(pol, cmd);
        res.verdict = HM_VERDICT_ALLOW;
        res.approved = true;
        copy_str(res.reason, sizeof(res.reason), "approved always");
        return res;
    case HM_PROMPT_TIMEOUT:
        copy_str(res.reason, sizeof(res.reason), "denied: approval prompt timed out");
        return res;
    case HM_PROMPT_ERROR:
        copy_str(res.reason, sizeof(res.reason), "denied: approval prompt error");
        return res;
    case HM_PROMPT_DENY:
    default:
        copy_str(res.reason, sizeof(res.reason), "denied by operator");
        return res;
    }
}
