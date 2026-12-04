/*
 * wubu_cadence.c -- duplicate-frame detection and real-content-rate measurement.
 *
 * Two independent rules, exactly as the reference does it:
 *
 *   FIXED  a frame is new when the largest 16x16 block-mean difference exceeds a
 *          fixed threshold (2.0 of 255). Right for digital HDMI, where a repeat
 *          is bit-identical, so the decision margin is the whole 0..255 range.
 *
 *   LEARN  for streams that are not bit-exact (a re-encode, a captured window):
 *          watch the last 16 mean differences. If they fall into two bands
 *          (repeats and new frames, top fifth over 4x the bottom fifth), the line
 *          between them is their geometric mean. This rule agreed with a decoded
 *          30 fps stream's own repeat flags 99% of the time where the fixed rule
 *          managed 50%.
 *
 * On top of the measurement sits a RHYTHM: once the last 24 calls follow a
 * period exactly (new every 2nd frame for 30 fps content, every 3rd for 20 fps),
 * a frame whose difference is ambiguous is called as the rhythm says. A clear
 * exception (a hitch, a cut to a 60 fps menu) drops the rhythm, and it is found
 * again after 24 steady frames. Without this, one noisy block mid-pan flips a
 * repeat to "new" and the frame generator interpolates two identical frames.
 */
#include "wubu_cadence.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#define LEARN_N      16     /* mean differences kept for the two-band rule */
#define LEARN_MIN     8     /* below this there are no two bands yet        */
#define LEARN_RATIO   4.0   /* top fifth must exceed bottom fifth by this   */
#define RHYTHM_N     24     /* calls kept for rhythm detection              */
#define RHYTHM_PERIODS 2    /* periods considered: 2 and 3                  */
#define SURE          0.5   /* < this far from the line => trust the rhythm */
#define RATE_N       32     /* new-frame timestamps kept for the rate       */

struct wubu_cadence {
    double fixedThreshold;

    double means[LEARN_N];
    int    nMeans, iMeans;

    unsigned char calls[RHYTHM_N];   /* 1 = new, CHRONOLOGICAL: [0] oldest .. [n-1] newest */
    int    nCalls;

    int    period;                   /* 0 until steady */
    int    phase;                    /* where the next new frame falls in the period */
    int    held;

    double newTimes[RATE_N];
    int    nTimes, iTimes;

    double line;

    unsigned char lastIsNew;
    int    haveLast;
};

wubu_cadence *wubu_cad_create(double fixedThreshold) {
    wubu_cadence *c = (wubu_cadence *)calloc(1, sizeof(*c));
    if (!c) return NULL;
    c->fixedThreshold = (fixedThreshold > 0.0) ? fixedThreshold : 2.0;
    return c;
}

void wubu_cad_destroy(wubu_cadence *c) { free(c); }

void wubu_cad_reset(wubu_cadence *c) {
    if (!c) return;
    double th = c->fixedThreshold;
    memset(c, 0, sizeof(*c));
    c->fixedThreshold = th;
}

static int cmp_double(const void *a, const void *b) {
    double x = *(const double *)a, y = *(const double *)b;
    return (x < y) ? -1 : (x > y) ? 1 : 0;
}

/* The two-band rule: returns 1 if it made a call, 0 if there are no two bands.
 * sure receives 0 (on the line) .. 1 (at a band's middle). */
static int learned_call(wubu_cadence *c, double mean, int *isNew, double *sure) {
    if (c->nMeans < LEARN_MIN) return 0;
    double xs[LEARN_N];
    memcpy(xs, c->means, sizeof(double) * (size_t)c->nMeans);
    qsort(xs, (size_t)c->nMeans, sizeof(double), cmp_double);
    int n = c->nMeans;
    double lo = xs[(int)(0.2 * (n - 1))];
    double hi = xs[(int)(0.8 * (n - 1))];
    if (lo < 1e-3) lo = 1e-3;
    if (hi <= LEARN_RATIO * lo) return 0;      /* one band: all new, or all repeats */
    double line = sqrt(lo * hi);
    c->line = line;
    *isNew = (mean > line);
    double denom = log(hi / line);
    *sure = (denom > 1e-9) ? fabs(log((mean > 1e-6 ? mean : 1e-6) / line)) / denom : 1.0;
    if (*sure > 1.0) *sure = 1.0;
    return 1;
}

/* Is there a steady rhythm in the last RHYTHM_N calls? period p means "new once
 * every p frames"; every phase is tried and the best one wins if it explains all
 * but at most one call. */
static void update_rhythm(wubu_cadence *c) {
    if (c->nCalls < RHYTHM_N) { c->period = 0; return; }

    /* "every frame is new": a real 60 fps menu inside a 30 fps game. Not a
     * rhythm, but it must not be reported as a broken one either. */
    int allNew = 1;
    for (int k = 0; k < c->nCalls; k++) if (!c->calls[k]) { allNew = 0; break; }
    if (allNew) { c->period = 1; c->phase = 0; return; }

    /* Phase is measured as the DISTANCE FROM THE NEWEST call: a call at distance
     * d is new iff (d mod p) == ph. The newest call is d = 0. */
    int bestP = 0, bestPhase = 0, bestMiss = c->nCalls + 1;
    for (int p = 2; p <= 1 + RHYTHM_PERIODS; p++) {
        for (int ph = 0; ph < p; ph++) {
            int miss = 0;
            for (int k = 0; k < c->nCalls; k++) {
                int d = (c->nCalls - 1) - k;
                int wantNew = ((d % p) == ph);
                if (c->calls[k] != (unsigned char)wantNew) miss++;
            }
            if (miss < bestMiss) { bestMiss = miss; bestP = p; bestPhase = ph; }
        }
    }
    if (bestP && bestMiss <= 1) { c->period = bestP; c->phase = bestPhase; }
    else { c->period = 0; }
}

static void note_new_frame(wubu_cadence *c, double now) {
    if (c->nTimes < RATE_N) {
        c->newTimes[c->nTimes++] = now;
    } else {
        c->newTimes[c->iTimes] = now;
        c->iTimes = (c->iTimes + 1) % RATE_N;
    }
}

static double content_rate(const wubu_cadence *c) {
    if (c->nTimes < 4) return 0.0;
    double lo = c->newTimes[0], hi = c->newTimes[0];
    for (int i = 1; i < c->nTimes; i++) {
        if (c->newTimes[i] < lo) lo = c->newTimes[i];
        if (c->newTimes[i] > hi) hi = c->newTimes[i];
    }
    double span = hi - lo;
    if (span <= 0.05) return 0.0;
    return (double)(c->nTimes - 1) / span;
}

/*
 * EXACT IDENTITY OVERRIDES EVERY HEURISTIC HERE.
 *
 * The capture thread hashes each incoming frame, so "is this a new picture, or did
 * the card repeat the one before it?" is not something to estimate from block
 * differences -- it is known, byte for byte. The estimator below is kept for paths
 * that have no hash, but when identity is available it wins: a 60 fps stream then
 * reports period 1 (all new) instead of being fitted to a phantom 2-frame rhythm,
 * and the F1 TV chain stops holding real frames to interpolate between two frames
 * that were never a repeat.
 */
void wubu_cad_frame_id(wubu_cadence *c, int isDuplicate, double now_s, wubu_cad_result *out) {
    if (!c || !out) return;

    int isNew = isDuplicate ? 0 : 1;
    c->held = 0;
    c->line = 0.0;

    if (isNew) note_new_frame(c, now_s);

    if (c->nCalls == RHYTHM_N) {
        memmove(c->calls, c->calls + 1, RHYTHM_N - 1);
        c->calls[RHYTHM_N - 1] = (unsigned char)(isNew ? 1 : 0);
    } else {
        c->calls[c->nCalls++] = (unsigned char)(isNew ? 1 : 0);
    }
    update_rhythm(c);

    out->isNew     = isNew;
    out->period    = c->period;
    out->held      = 0;
    out->contentHz = content_rate(c);
    out->line      = 0.0;

    c->lastIsNew = (unsigned char)(isNew ? 1 : 0);
    c->haveLast  = 1;
}

void wubu_cad_frame(wubu_cadence *c, double maxBlockDiff, double meanBlockDiff,
                    double now_s, wubu_cad_result *out) {
    if (!c || !out) return;

    int isNew;
    double sure = 1.0;
    int learned = learned_call(c, meanBlockDiff, &isNew, &sure);
    if (!learned) {
        /* Bit-exact repeats make this a non-decision; the fixed rule is exact. */
        isNew = (maxBlockDiff > c->fixedThreshold);
        sure = 1.0;
        c->line = 0.0;
    }

    /* The rhythm has the final say only when the measurement is ambiguous. */
    c->held = 0;
    if (c->period > 1 && learned && sure < SURE) {
        /* This frame sits one step beyond the newest recorded call. */
        int wantNew = ((1 % c->period) == c->phase);
        isNew = wantNew;
        c->held = 1;
    }

    if (isNew) note_new_frame(c, now_s);

    /* bookkeeping: the learn window and the call history */
    c->means[c->iMeans] = meanBlockDiff;
    c->iMeans = (c->iMeans + 1) % LEARN_N;
    if (c->nMeans < LEARN_N) c->nMeans++;

    if (c->nCalls == RHYTHM_N) {
        memmove(c->calls, c->calls + 1, RHYTHM_N - 1);
        c->calls[RHYTHM_N - 1] = (unsigned char)(isNew ? 1 : 0);
    } else {
        c->calls[c->nCalls++] = (unsigned char)(isNew ? 1 : 0);
    }
    update_rhythm(c);

    out->isNew = isNew;
    out->period = c->period;
    out->held = c->held;
    out->contentHz = content_rate(c);
    out->line = c->line;

    c->lastIsNew = (unsigned char)(isNew ? 1 : 0);
    c->haveLast = 1;
}
