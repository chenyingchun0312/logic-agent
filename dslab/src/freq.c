#include "dslab.h"

#include <ctype.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>

static int cmp_u64(const void *a, const void *b) {
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return (x > y) - (x < y);
}

static void trim_inplace(char *s) {
    char *p = s;
    while (*p && isspace((unsigned char)*p)) p++;
    if (p != s) memmove(s, p, strlen(p) + 1);
    size_t n = strlen(s);
    while (n > 0 && isspace((unsigned char)s[n - 1])) s[--n] = 0;
}

int dslab_parse_freq_spec(const char *spec, dslab_freq_request *out, int max,
                          char *err, size_t errlen) {
    int n = 0;
    char buf[512];
    if (!spec || !*spec) {
        snprintf(err, errlen, "empty --check-freq");
        return -1;
    }
    snprintf(buf, sizeof(buf), "%s", spec);
    char *save = NULL;
    for (char *tok = strtok_r(buf, ",", &save); tok; tok = strtok_r(NULL, ",", &save)) {
        trim_inplace(tok);
        if (!*tok) continue;
        char *eq = strchr(tok, '=');
        if (!eq) {
            snprintf(err, errlen, "--check-freq expects CHANNEL=HZ, got '%s'", tok);
            return -1;
        }
        *eq = 0;
        trim_inplace(tok);
        char *hz = eq + 1;
        trim_inplace(hz);
        if (n >= max) {
            snprintf(err, errlen, "--check-freq accepts at most %d entries", max);
            return -1;
        }
        if (!*tok) {
            snprintf(err, errlen, "--check-freq entry is missing a channel name");
            return -1;
        }
        errno = 0;
        char *endp = NULL;
        double expect = strtod(hz, &endp);
        if (endp == hz || (endp && *endp) || expect <= 0 || errno) {
            snprintf(err, errlen, "--check-freq wants a positive frequency, got '%s'", hz);
            return -1;
        }
        memset(&out[n], 0, sizeof(out[n]));
        snprintf(out[n].channel, sizeof(out[n].channel), "%s", tok);
        out[n].expect_hz = expect;
        n++;
    }
    if (n == 0) {
        snprintf(err, errlen, "--check-freq needs at least one CHANNEL=HZ entry");
        return -1;
    }
    return n;
}

/* Clockwise: level is 1 at the first sample, edges are counted on the phase
 * transitions. For a 50% duty square wave one period spans two edges, so the
 * period is the sum of two consecutive gaps. For an asymmetric duty cycle the
 * mid gap equals the short pulse instead, so the fallback prefers a gap that
 * is close to twice the median only when it still looks like one period. */
int dslab_measure_freq(const uint8_t *raw, uint64_t raw_len, int channels, int chan,
                       uint64_t sample_rate, dslab_freq_measure *out,
                       char *err, size_t errlen) {
    if (!raw || channels <= 0 || chan < 0 || chan >= channels || sample_rate == 0) {
        snprintf(err, errlen, "invalid arguments for frequency measurement");
        return -1;
    }
    memset(out, 0, sizeof(*out));
    out->channel = chan;

    uint64_t groups = raw_len / ((uint64_t)channels * 8ull);
    uint64_t nsamples = groups * 64ull;
    if (nsamples < 4) {
        snprintf(err, errlen, "too few samples to measure frequency");
        return -1;
    }

    /* Pass 1: locate edges. Edge k sits at sample index positions[k]; lv[k] is
     * the level the signal holds right after that edge. */
    uint64_t cap = 1024, n_edges = 0;
    uint64_t *pos = (uint64_t *)malloc(cap * sizeof(*pos));
    uint8_t *lv = (uint8_t *)malloc(cap);
    if (!pos || !lv) {
        free(pos); free(lv);
        snprintf(err, errlen, "out of memory measuring frequency");
        return -1;
    }
    int prev = -1;
    uint64_t ones = 0;
    for (uint64_t g = 0; g < groups; g++) {
        const uint8_t *base = raw + g * (uint64_t)channels * 8ull;
        uint64_t lane = 0;
        /* A group is channels*8 bytes: each channel owns a contiguous 8 byte
         * lane, and the bits of that lane run in sample order. */
        for (int k = 0; k < 8; k++) lane |= (uint64_t)base[chan * 8 + k] << (k * 8);
        for (int b = 0; b < 64; b++) {
            int v = (int)((lane >> b) & 1ull);
            if (v) ones++;
            if (prev >= 0 && v != prev) {
                if (n_edges == cap) {
                    uint64_t ncap = cap * 2;
                    uint64_t *np = (uint64_t *)realloc(pos, ncap * sizeof(*np));
                    if (!np) {
                        free(pos); free(lv);
                        snprintf(err, errlen, "out of memory measuring frequency");
                        return -1;
                    }
                    pos = np;
                    uint8_t *nl = (uint8_t *)realloc(lv, ncap);
                    if (!nl) {
                        free(pos); free(lv);
                        snprintf(err, errlen, "out of memory measuring frequency");
                        return -1;
                    }
                    lv = nl;
                    cap = ncap;
                }
                pos[n_edges] = g * 64ull + (uint64_t)b;
                lv[n_edges] = (uint8_t)v;
                n_edges++;
            }
            prev = v;
        }
    }

    if (n_edges < 2) {
        free(pos); free(lv);
        snprintf(err, errlen, "no edges on channel %d; cannot measure frequency", chan);
        return -1;
    }

    /* Gaps between consecutive edges, sorted for the median. */
    uint64_t *gaps = (uint64_t *)malloc((n_edges - 1) * sizeof(*gaps));
    uint64_t *sorted = (uint64_t *)malloc((n_edges - 1) * sizeof(*sorted));
    if (!gaps || !sorted) {
        free(pos); free(lv); free(gaps); free(sorted);
        snprintf(err, errlen, "out of memory measuring frequency");
        return -1;
    }
    for (uint64_t i = 0; i + 1 < n_edges; i++) {
        gaps[i] = pos[i + 1] - pos[i];
        sorted[i] = gaps[i];
    }
    qsort(sorted, n_edges - 1, sizeof(*sorted), cmp_u64);
    uint64_t median = sorted[(n_edges - 2) / 2];
    uint64_t gmin = sorted[0];
    uint64_t gmax = sorted[n_edges - 2];
    free(sorted);

    /* Period: walk gaps from each edge and stop at the first repeat, which is
     * the next time the waveform returns to the level it started from. A 50%
     * square wave sampled with a little jitter yields gaps that alternate 17,
     * 18, 17, 18..., so 2*median (36) misses the true 35; summing until the
     * level repeats gets it exactly. Median of the per-edge periods then
     * rejects glitches instead of being dragged by them. */
    uint64_t period = 0;
    {
        uint64_t *per = (uint64_t *)malloc(n_edges * sizeof(*per));
        uint64_t np = 0;
        if (per) {
            for (uint64_t i = 0; i < n_edges; i++) {
                uint64_t acc = 0;
                /* edges alternate on level, so the level repeats after an even
                 * number of gaps; take the shortest such span that is not a
                 * single gap. */
                for (uint64_t j = i; j + 1 < n_edges; j++) {
                    acc += gaps[j];
                    uint64_t n_used = j - i + 1;
                    if (n_used < 2) continue;
                    if (n_used % 2 != 0) continue;
                    if (acc >= median && acc <= median * 4ull) {
                        per[np++] = acc;
                        break;
                    }
                }
            }
            if (np > 0) {
                qsort(per, np, sizeof(*per), cmp_u64);
                period = per[np / 2];
            }
            free(per);
        }
        if (period == 0) period = median * 2ull;
    }

    /* Spread between the high and low half of each period. Pair on the level
     * the gap starts from rather than on even indices: the capture may begin
     * mid-low, and then gap 0 is a low pulse and gap 1 a high one. */
    uint64_t asym = 0;
    {
        /* After an edge at pos[i] the signal holds lv[i]: 1 -> gaps[i] is a
         * high pulse, 0 -> a low pulse. Pair each high gap with the low gap
         * that follows it (order-independent) instead of assuming gap 0 is a
         * high pulse: the capture may start mid-low. */
        uint64_t high = 0, low = 0, pairs = 0, worst = 0;
        for (uint64_t i = 0; i + 1 < n_edges; i++) {
            if (lv[i]) high = gaps[i];
            else low = gaps[i];
            if (high && low) {
                uint64_t d = high > low ? high - low : low - high;
                if (d > worst) worst = d;
                pairs++;
                high = low = 0;
            }
        }
        if (pairs) asym = worst;
    }

    free(gaps);
    free(pos);
    free(lv);

    out->sample_count = nsamples;
    out->edges = n_edges;
    out->duty = (double)ones / (double)nsamples;
    out->min_gap = gmin;
    out->max_gap = gmax;
    out->median_gap = median;
    out->period_samples = period;
    if (period > 0)
        out->freq_hz = (double)sample_rate / (double)period;
    out->asymmetry = asym;
    return 0;
}
