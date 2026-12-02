#include "dslab.h"
#include <ctype.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/stat.h>
#include <direct.h>
#include <windows.h>

static int parse_num(const char *s, double *out, const char **endp) {
    char *end = NULL;
    double v = strtod(s, &end);
    if (end == s) return -1;
    *out = v;
    if (endp) *endp = end;
    return 0;
}

int dslab_parse_rate(const char *s, uint64_t *out) {
    double v = 0;
    const char *end = NULL;
    if (!s || parse_num(s, &v, &end) != 0 || v <= 0) return -1;
    while (*end && isspace((unsigned char)*end)) end++;
    double mul = 1.0;
    if (*end) {
        if (!strcasecmp(end, "hz")) mul = 1.0;
        else if (!strcasecmp(end, "khz")) mul = 1e3;
        else if (!strcasecmp(end, "mhz")) mul = 1e6;
        else if (!strcasecmp(end, "ghz")) mul = 1e9;
        else if (!strcasecmp(end, "k")) mul = 1e3;
        else if (!strcasecmp(end, "m")) mul = 1e6;
        else if (!strcasecmp(end, "g")) mul = 1e9;
        else return -1;
    }
    double r = v * mul;
    if (r < 1 || r > 2e9) return -1;
    *out = (uint64_t)(r + 0.5);
    return 0;
}

int dslab_parse_duration(const char *s, uint64_t *out_ms) {
    double v = 0;
    const char *end = NULL;
    if (!s || parse_num(s, &v, &end) != 0 || v <= 0) return -1;
    while (*end && isspace((unsigned char)*end)) end++;
    double mul = 1.0; /* ms */
    if (*end) {
        if (!strcasecmp(end, "ms")) mul = 1.0;
        else if (!strcasecmp(end, "us")) mul = 1e-3;
        else if (!strcasecmp(end, "ns")) mul = 1e-6;
        else if (!strcasecmp(end, "s")) mul = 1000.0;
        else if (!strcasecmp(end, "m")) mul = 60000.0;
        else return -1;
    }
    double ms = v * mul;
    if (ms < 0.000001 || ms > 3600000.0) return -1;
    uint64_t r = (uint64_t)(ms + 0.5);
    *out_ms = r ? r : 1;
    return 0;
}

int dslab_parse_channels(const char *s, int *indices, int *count,
                         char *err, size_t errlen) {
    *count = 0;
    if (!s || !*s) return 0;
    char *copy = strdup(s);
    if (!copy) {
        snprintf(err, errlen, "out of memory");
        return -1;
    }
    char *p = copy;
    while (p && *p) {
        while (*p == ',' || isspace((unsigned char)*p)) p++;
        if (!*p) break;
        char *comma = strchr(p, ',');
        if (comma) *comma = 0;
        char *tok = p;
        while (*tok && isspace((unsigned char)*tok)) tok++;
        char *e = tok + strlen(tok);
        while (e > tok && isspace((unsigned char)e[-1])) *--e = 0;

        int idx = -1, idx_end = -1;
        if ((tok[0] == 'D' || tok[0] == 'd') && isdigit((unsigned char)tok[1])) {
            idx = atoi(tok + 1);
        } else if (isdigit((unsigned char)tok[0])) {
            idx = atoi(tok);
        } else {
            snprintf(err, errlen, "bad channel '%s' (use D0..D15)", tok);
            free(copy);
            return -1;
        }
        /* "D0-D3" / "0-3": a token that starts with N and has '-' after it. */
        char *dash = strchr(tok, '-');
        if (dash && dash[1]) {
            char *tail = dash + 1;
            if ((*tail == 'D' || *tail == 'd') && isdigit((unsigned char)tail[1]))
                idx_end = atoi(tail + 1);
            else if (isdigit((unsigned char)*tail))
                idx_end = atoi(tail);
            else {
                snprintf(err, errlen, "bad channel range '%s'", tok);
                free(copy);
                return -1;
            }
        }
        if (idx_end < 0) idx_end = idx;
        if (idx < 0 || idx_end >= DSLAB_MAX_CHANNELS || idx_end < idx) {
            snprintf(err, errlen, "channel range %d..%d out of range", idx, idx_end);
            free(copy);
            return -1;
        }
        for (int v = idx; v <= idx_end; v++) {
            if (*count >= DSLAB_MAX_CHANNELS) break;
            int dup = 0;
            for (int i = 0; i < *count; i++) if (indices[i] == v) dup = 1;
            if (!dup) indices[(*count)++] = v;
        }
        if (comma) p = comma + 1;
        else break;
    }
    free(copy);
    return 0;
}

const char *dslab_res_dir(char *buf, size_t len) {
    const char *env = getenv("DSLAB_RES_DIR");
    if (env && *env) {
        snprintf(buf, len, "%s", env);
        return buf;
    }
    /* Portable layout: keep DSView resources under <exe dir>/res so the
     * bundle works on machines that do not have DSView installed. */
    char exe[1024];
    DWORD n = GetModuleFileNameA(NULL, exe, sizeof(exe));
    if (n > 0 && n < sizeof(exe)) {
        char *slash = strrchr(exe, '\\');
        if (slash) {
            *slash = 0;
            /* "res" is the portable bundle; the others find .deps/dsview
             * from dslab/build/ in a source checkout. */
            const char *rel[] = {
                "res",
                "../.deps/dsview/DSView/res",
                "../../.deps/dsview/DSView/res",
                "../../../.deps/dsview/DSView/res",
            };
            for (int i = 0; i < 4; i++) {
                char tmp[1200];
                snprintf(tmp, sizeof(tmp), "%s/%s", exe, rel[i]);
                struct stat st;
                if (stat(tmp, &st) == 0 && (st.st_mode & _S_IFDIR)) {
                    snprintf(buf, len, "%s", tmp);
                    return buf;
                }
            }
        }
    }
    const char *cands[] = {
        "C:\\Program Files\\DSView\\res",
        "C:\\Program Files (x86)\\DSView\\res",
    };
    for (int i = 0; i < 2; i++) {
        struct stat st;
        if (stat(cands[i], &st) == 0 && (st.st_mode & _S_IFDIR)) {
            snprintf(buf, len, "%s", cands[i]);
            return buf;
        }
    }
    buf[0] = 0;
    return buf;
}

int dslab_mode_channel_count(const char *name) {
    const char *p;
    if (!name) return 0;
    /* "Use 16 Channels (Max 20MHz)" — must precede the "Channels 0~15" probe
     * below, or atoi() would read "(Max 20MHz)" and return 0. */
    if ((p = strstr(name, "Use "))) {
        int n = atoi(p + 4);
        if (n > 0) return n;
    }
    /* "Use Channels 0~15" and its Chinese form "使用通道 0~15" */
    if ((p = strstr(name, "Channels 0~")))
        return atoi(p + 11) - atoi(p + 10) + 1;
    if ((p = strstr(name, "Channels")))
        return atoi(p + 8);
    if ((p = strstr(name, "通道")))
        return atoi(p + (int)strlen("通道"));
    return 0;
}

int dslab_resolve_channel_mode(const char *spec, const dslab_channel_mode *modes,
                               int nmodes, char *err, size_t errlen) {
    if (!spec || !*spec || !modes) return -1;
    char buf[64];
    snprintf(buf, sizeof(buf), "%s", spec);
    char *e = buf + strlen(buf);
    while (e > buf && isspace((unsigned char)e[-1])) *--e = 0;
    char *p = buf;
    while (*p && isspace((unsigned char)*p)) p++;

    /* Explicit mode id first: "21", "id 21", "#21" */
    if (p[0] == '#') p++;
    else if (!strncasecmp(p, "id", 2) && (isspace((unsigned char)p[2]) || isdigit((unsigned char)p[2]))) {
        p += 2;
        while (*p && isspace((unsigned char)*p)) p++;
    }
    int n = 0;
    for (const char *q = p; *q; q++) {
        if (!isdigit((unsigned char)*q)) { n = 0; break; }
        n = n * 10 + (*q - '0');
    }
    for (int i = 0; n > 0 && i < nmodes; i++)
        if (modes[i].id == n) return modes[i].id;

    /* Channel count: "4", "4ch", "ch4" */
    char num[16];
    size_t k = 0;
    const char *c = p;
    if (!strncasecmp(c, "ch", 2)) c += 2;
    while (isdigit((unsigned char)*c) && k + 1 < sizeof(num)) num[k++] = *c++;
    num[k] = 0;
    if (k) {
        int want = atoi(num);
        while (*c == 'c' || *c == 'h' || *c == 'C' || *c == 'H' || isspace((unsigned char)*c)) c++;
        if (!*c) {
            for (int i = 0; i < nmodes; i++) {
                /* A stream-mode device also has buffer modes and vice versa,
                 * so the count alone is ambiguous; the caller disambiguates
                 * with the stream hint before calling this. */
                if (dslab_mode_channel_count(modes[i].name) == want) return modes[i].id;
            }
        }
    }

    /* Channel list: "D0-D3" / "D0,D1,D3" -> count, then match by count. */
    int indices[DSLAB_MAX_CHANNELS];
    int count = 0;
    char copy[256];
    snprintf(copy, sizeof(copy), "%s", spec);
    /* dslab_parse_channels wants D<n> or bare numbers */
    if (dslab_parse_channels(copy, indices, &count, NULL, 0) == 0 && count > 0) {
        for (int i = 0; i < nmodes; i++)
            if (dslab_mode_channel_count(modes[i].name) == count) return modes[i].id;
    }

    snprintf(err, errlen,
             "unknown channel mode '%s' (use a mode id, 4ch/8ch/16ch, or D0-D3)",
             spec);
    return -1;
}

char *dslab_make_run_dir(const char *out, char *buf, size_t len) {
    if (out && *out) {
        snprintf(buf, len, "%s", out);
    } else {
        time_t t = time(NULL);
        struct tm tmv;
        localtime_s(&tmv, &t);
        snprintf(buf, len, "runs/%04d%02d%02d-%02d%02d%02d",
                 tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday,
                 tmv.tm_hour, tmv.tm_min, tmv.tm_sec);
    }
    /* mkdir -p style for the parent chain */
    char tmp[1200];
    snprintf(tmp, sizeof(tmp), "%s", buf);
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/' || *p == '\\') {
            char save = *p;
            *p = 0;
            _mkdir(tmp);
            *p = save;
        }
    }
    if (_mkdir(tmp) != 0) {
        struct stat st;
        if (stat(tmp, &st) != 0 || !(st.st_mode & _S_IFDIR)) return NULL;
    }
    return buf;
}
