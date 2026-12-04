/*
 * test_cadence.c -- does the cadence detector report the rate a console is
 * REALLY sending, not the rate it claims?
 *
 * Synthetic sequences stand in for the card: 60 Hz ticks carrying (a) 30 fps
 * content as A A B B, (b) real 60 fps, (c) a hitch, (d) a hard cut, (e) a
 * NON-bit-exact 30 fps stream of the kind a re-encode produces, where the fixed
 * threshold fails and only the learned two-band rule works, and (f) 20 fps.
 *
 * Build: gcc -O2 -std=c11 -Isrc tools/test_cadence.c src/wubu_cadence.c -lm
 */
#include "wubu_cadence.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

static int failures = 0;

static void check(const char *what, int ok, const char *detail) {
    printf("  %s %-40s %s\n", ok ? "PASS" : "FAIL", what, detail ? detail : "");
    if (!ok) failures++;
}

/* Feed ticks at 60 Hz. maxd[i]/meand[i] describe frame i against frame i-1.
 * expectFrom is the first tick whose classification is asserted (the learned rule
 * needs a few frames to find its two bands before it can be judged). */
static void run(const char *name, const double *maxd, const double *meand,
                const int *expect, int n, int expectFrom,
                double expectHz, double hzTol, int expectPeriod) {
    printf("\n%s (%d ticks @60 Hz)\n", name, n);
    wubu_cadence *c = wubu_cad_create(2.0);
    wubu_cad_result r;
    memset(&r, 0, sizeof(r));
    int wrong = 0, firstBad = -1;
    for (int i = 0; i < n; i++) {
        wubu_cad_frame(c, maxd[i], meand[i], i / 60.0, &r);
        if (i >= expectFrom && r.isNew != expect[i]) {
            if (firstBad < 0) firstBad = i;
            wrong++;
        }
    }
    char buf[200];
    snprintf(buf, sizeof(buf), "contentHz %.2f period %d held %d line %.2f",
             r.contentHz, r.period, r.held, r.line);
    if (firstBad >= 0) {
        char b2[240];
        snprintf(b2, sizeof(b2), "%s [first wrong tick %d, %d wrong]", buf, firstBad, wrong);
        check("every tick classified correctly", 0, b2);
    } else {
        check("every tick classified correctly", 1, buf);
    }
    if (expectHz > 0) {
        char hz[96];
        snprintf(hz, sizeof(hz), "got %.3f Hz, wanted %.3f +/- %.1f", r.contentHz, expectHz, hzTol);
        check("content rate measured", fabs(r.contentHz - expectHz) <= hzTol, hz);
    }
    if (expectPeriod > 0) {
        char pb[64];
        snprintf(pb, sizeof(pb), "got period %d, wanted %d", r.period, expectPeriod);
        check("repeat period found", r.period == expectPeriod, pb);
    }
    wubu_cad_destroy(c);
}

int main(void) {
    enum { N = 240 };
    static double maxd[N], meand[N];
    static int expect[N];

    /* (a) 30 fps content in a 60 Hz container: A A B B. Repeats are bit-identical
     * (maxd 0 -- the HDMI case). New frames differ by 18/255. */
    for (int i = 0; i < N; i++) {
        int isNew = (i % 2) == 0;
        maxd[i] = isNew ? 18.0 : 0.0;
        meand[i] = isNew ? 9.0 : 0.0;
        expect[i] = isNew;
    }
    run("(a) 30 fps as A A B B, bit-exact repeats", maxd, meand, expect, N, 0, 30.0, 1.0, 2);

    /* (b) real 60 fps: every frame new */
    for (int i = 0; i < N; i++) { maxd[i] = 18.0; meand[i] = 9.0; expect[i] = 1; }
    run("(b) real 60 fps, every frame new", maxd, meand, expect, N, 0, 60.0, 2.0, 1);

    /* (c) hitch: A A B B B -- the extra duplicate a frame drop produces */
    for (int i = 0; i < N; i++) {
        int isNew = (i % 5) != 1 && (i % 5) != 4;
        maxd[i] = isNew ? 18.0 : 0.0;
        meand[i] = isNew ? 9.0 : 0.0;
        expect[i] = isNew;
    }
    run("(c) hitch: A A B B B", maxd, meand, expect, N, 0, 0.0, 0.0, 0);

    /* (d) cut: one violent frame inside 30 fps content. A cut is NEW content; it
     * must not be swallowed as a repeat. */
    for (int i = 0; i < N; i++) {
        int isNew = (i % 2) == 0;
        maxd[i] = isNew ? 18.0 : 0.0;
        meand[i] = isNew ? 9.0 : 0.0;
        expect[i] = isNew;
    }
    maxd[120] = 255.0; meand[120] = 120.0; expect[120] = 1;
    run("(d) hard cut inside 30 fps content", maxd, meand, expect, N, 0, 0.0, 0.0, 0);

    /* (e) NON-bit-exact: repeats carry noise (maxd 3.0, ABOVE the fixed 2.0
     * threshold, so the fixed rule calls every repeat "new"), new frames differ by
     * 6.0 mean. Only the learned two-band rule can separate these. */
    for (int i = 0; i < N; i++) {
        int rep = (i % 2);
        maxd[i]  = rep ? 3.0 : 20.0;
        meand[i] = rep ? 0.5 : 6.0;
        expect[i] = !rep;
    }
    run("(e) re-encoded 30 fps, noisy repeats", maxd, meand, expect, N, 40, 30.0, 1.0, 2);

    /* (f) 20 fps content in 60 Hz: A A A B B B, one new frame in three */
    for (int i = 0; i < N; i++) {
        int isNew = (i % 3) == 0;
        maxd[i] = isNew ? 18.0 : 0.0;
        meand[i] = isNew ? 9.0 : 0.0;
        expect[i] = isNew;
    }
    run("(f) 20 fps as A A A B B B", maxd, meand, expect, N, 0, 20.0, 1.0, 3);

    printf("\n%s (%d failure%s)\n", failures ? "FAILURE" : "ALL PASS",
           failures, failures == 1 ? "" : "s");
    return failures ? 1 : 0;
}
