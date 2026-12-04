/*
 * wubu_sc -- swap-chain present statistics, read from DXGI itself.
 *
 * WHY THIS MODULE EXISTS
 *
 * Every argument in this project about "is it tearing / is it juddering / how
 * much latency does the app add" was being settled with counters we maintain
 * ourselves. Those counters can only describe what we ASKED the system to do.
 * They cannot see what the display pipeline actually did.
 *
 * The authoritative external tool is PresentMon, but it needs ETW elevated and
 * will not run from this harness ("PresentMon requires elevated privilege").
 * DXGI exposes the same primary evidence from inside the process, and Microsoft
 * documents that it works for windowed flip chains:
 *
 *   "A flip model swap chain provides present statistics information in both
 *    windowed and full-screen modes."
 *   "PresentRefreshCount is equal to SyncRefreshCount when the app presents on
 *    every vsync."
 *   "SyncRefreshCount is obtained on the vsync interval when the present was
 *    submitted, SyncQPCTime is approximately the time associated with the vsync
 *    interval."
 *                                    -- DXGI flip model / DXGI_FRAME_STATISTICS
 *
 * So three facts come free, per present, and none of them is inferable from our
 * own timers:
 *
 *   1. JITTER, HONESTLY. PresentRefreshCount advances by exactly 1 per present
 *      when every frame gets its own refresh. A delta of 2 means a refresh went
 *      by with the OLD frame still on screen (a visible hold); a delta of 0
 *      means a frame was presented into a refresh that never showed it (a
 *      dropped frame). Counting those two is counting judder -- not "present
 *      interval variance", which cannot distinguish a hold from a drop.
 *   2. THE PANEL PERIOD, MEASURED. (SyncQPCTime delta) / (SyncRefreshCount
 *      delta) is the refresh period as the display actually runs it. It is an
 *      independent check on QueryDisplayConfig's 59936/1000 for this panel.
 *   3. PRESENT -> BLANK. SyncQPCTime - the QPC at which we called Present is how
 *      long the frame sat before it was latched into a refresh. That is the
 *      latency the display path charges, and it is the number to compare with
 *      OBS and with the capture card's passthrough.
 *
 * GetFrameStatistics returns DXGI_ERROR_FRAME_STATISTICS_DISJOINT for the first
 * call and on any mode change (windowed<->fullscreen). That is not an error to
 * report: it means "no baseline yet", so we drop the baseline and start again.
 */
#include "wubu_sc.h"
/* MinGW's dxgi.h only declares the C call-through macros (IDXGISwapChain_*) when
   COBJMACROS is set; without it the call is an implicit declaration. */
#define COBJMACROS 1
#include <dxgi.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>

struct wubu_sc {
    int    valid;              /* a baseline exists                          */
    int    unsupported;        /* driver refuses GetFrameStatistics          */
    LONGLONG qpcFreq;

    UINT   prevPresentRefresh; /* PresentRefreshCount at the previous present */
    UINT   prevSyncRefresh;    /* SyncRefreshCount    at the previous present */
    double prevSyncMs;         /* SyncQPCTime         at the previous present */
    UINT   lastShownRefresh;   /* SyncRefreshCount when WE last presented     */
    int    sawAdvance;         /* the refresh counter has been seen to move   */

    LONG   presents;
    LONG   glitches;           /* refresh delta != 1: a hold or a drop        */
    LONG   holds;              /* refresh delta > 1: old frame stayed up      */
    LONG   drops;              /* refresh delta 0: frame never got a refresh  */
    LONG   disjoints;          /* baselines lost (mode change / resize)       */

    double periodMs;           /* measured refresh period (EMA)               */
    double latchMs;            /* present -> latched at a blank (EMA)         */
    double latchLastMs;
    LONG   latchN;
};

/* MinGW 16.1's dxgi.h does not define this one. _FACDXGI(0) + 13. */
#ifndef DXGI_ERROR_FRAME_STATISTICS_DISJOINT
#define DXGI_ERROR_FRAME_STATISTICS_DISJOINT ((HRESULT)0x887A000D)
#endif

wubu_sc *wubu_sc_create(void) {
    wubu_sc *s = (wubu_sc *)calloc(1, sizeof *s);
    if (!s) return NULL;
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    s->qpcFreq = (f.QuadPart > 0) ? f.QuadPart : 1;
    return s;
}

void wubu_sc_destroy(wubu_sc *s) { free(s); }

void wubu_sc_reset(wubu_sc *s) {
    if (!s) return;
    s->valid = 0;
}

/*
 * presentQpcMs is the same clock qpc_now() uses (milliseconds, QPC-based).
 *
 * Called once per successful Present. Cheap: one DXGI query, no allocation,
 * no lock -- the whole point is that it can sit on the present thread every
 * frame without becoming the thing it measures.
 */
void wubu_sc_sample(wubu_sc *s, void *swapChain, double presentQpcMs) {
    if (!s || !swapChain) return;
    DXGI_FRAME_STATISTICS st;
    memset(&st, 0, sizeof st);
    HRESULT hr = IDXGISwapChain_GetFrameStatistics((IDXGISwapChain *)swapChain, &st);
    if (hr == DXGI_ERROR_FRAME_STATISTICS_DISJOINT) {
        /* First call, or a mode change. Not an error: start a new baseline.
           ALL counters reset together -- an earlier version left holds/drops
           accumulating across baselines while glitches restarted, so the two
           columns disagreed (gl 3 reporting 5 holds + 2 drops) and neither could
           be trusted. */
        s->valid = 0;
        s->glitches = 0;
        s->holds = 0;
        s->drops = 0;
        s->presents = 0;
        s->periodMs = 0.0;
        s->disjoints++;
        return;
    }
    if (FAILED(hr)) { s->unsupported = 1; return; }
    s->unsupported = 0;

    double syncMs = (double)st.SyncQPCTime.QuadPart * 1000.0 / (double)s->qpcFreq;

    if (s->valid) {
        UINT dp = st.PresentRefreshCount - s->prevPresentRefresh;
        UINT ds = st.SyncRefreshCount    - s->prevSyncRefresh;

        /* A present should land on the very next refresh. Anything else is a
           hold (dp > 1) or a dropped frame (dp == 0), i.e. visible judder. */
        if (dp != 1) s->glitches++;
        if (dp > 1)  s->holds++;
        if (dp == 0) s->drops++;

        /* Measured refresh period, from the vsync counter and its QPC stamp.
           EMA so one odd sample cannot redefine the panel rate. */
        if (ds > 0 && syncMs > s->prevSyncMs) {
            double p = (syncMs - s->prevSyncMs) / (double)ds;
            if (p > 1.0 && p < 100.0)
                s->periodMs = (s->periodMs > 0.0) ? (s->periodMs * 0.95 + p * 0.05) : p;
        }

        /* Present -> latched at a blank. The display path's charge on us. */
        double latch = syncMs - presentQpcMs;
        if (latch > -5.0 && latch < 200.0) {
            s->latchLastMs = latch;
            s->latchMs = (s->latchN == 0) ? latch
                                          : (s->latchMs * 0.9 + latch * 0.1);
            s->latchN++;
        }
    }

    s->prevPresentRefresh = st.PresentRefreshCount;
    s->prevSyncRefresh    = st.SyncRefreshCount;
    s->prevSyncMs         = syncMs;
    s->valid = 1;
    s->presents++;
}

/*
 * ONE PRESENT PER REFRESH, DECIDED BY DXGI'S OWN COUNTER.
 *
 * Tear mode measures 1.5 ms from frame arrival to Present-return against 22 ms
 * for any blank-paced path, but it also reported 19 holds + 36 drops per ~920
 * presents (6 %) because this capture device delivers ~61.5 frames/s and every
 * arrival was presented -- so some presents landed inside a refresh that already
 * had a frame, and the scanout replaced it mid-flight. That is the tearing seen
 * on screen, and dropping the surplus is our job.
 *
 * The first attempt at this used a timer ("at least one panel period since the
 * last present") and quantised the app to 36-39 fps, because this device's
 * arrival interval (16.26 ms) is SHORTER than the gate (16.35 ms), so every
 * other frame was rejected. A timer also cannot know where the blanks are.
 *
 * DXGI knows exactly: SyncRefreshCount increments once per refresh of the
 * display. If it has not changed since our last present, the refresh that would
 * show this frame is the same one that is already showing the previous frame --
 * so this frame can only ever be a tear. Return 0 and let it go; a newer frame
 * is 16 ms away. If it HAS changed, the previous frame owns a refresh of its own
 * and this one can own the next: return 1.
 *
 * Counts refreshes, not milliseconds, so it cannot drift against the panel and
 * it cannot quantise the frame rate.
 */
int wubu_sc_own_refresh(wubu_sc *s, void *swapChain) {
    if (!s || !swapChain || s->unsupported) return 1;   /* unknown: do not block */
    DXGI_FRAME_STATISTICS st;
    memset(&st, 0, sizeof st);
    if (FAILED(IDXGISwapChain_GetFrameStatistics((IDXGISwapChain *)swapChain, &st)))
        return 1;
    /*
     * MEASURED TRAP: on this chain (tear-enabled flip, 3440x1440) SyncRefreshCount
     * is reported as 0. An earlier version treated "count == last count" as "the
     * previous present still owns the refresh" and returned 0 forever, so the app
     * presented nothing at all: the window kept its start-up title and the log
     * stopped after ResizeBuffers (a silent livelock, no error).
     *
     * So the gate is only armed after the counter has been SEEN to advance. Until
     * then every frame is allowed through, which is the old behaviour -- an
     * inoperative gate must not be able to freeze the viewer.
     */
    UINT c = st.SyncRefreshCount;
    if (c == 0) return 1;
    if (!s->sawAdvance) {
        static int announced = 0;
        if (!announced) { announced = 1; fprintf(stderr, "sc: refresh counter first seen = %u (learning)\n", c); }
        if (s->lastShownRefresh != c) { s->sawAdvance = 1; s->lastShownRefresh = c; }
        return 1;                                        /* learning: never block */
    }
    if (c == s->lastShownRefresh) {
        s->latchLastMs = -1.0;   /* marks a surplus frame; not a real latch time */
        static long blk = 0;
        if ((++blk % 120) == 1) fprintf(stderr, "sc: gate blocked %ld (count %u)\n", blk, c);
        return 0;
    }
    s->lastShownRefresh = c;
    return 1;
}

/*
 * One line for the title bar. Says "n/a" rather than zero when the driver will
 * not provide statistics, because a fabricated 0.00 ms latency is worse than an
 * admission.
 */
const char *wubu_sc_note(const wubu_sc *s, char *buf, size_t n) {
    if (!s) { snprintf(buf, n, "dxgi:n/a"); return buf; }
    if (s->unsupported) { snprintf(buf, n, "dxgi:unavail"); return buf; }
    if (s->presents < 2 || s->periodMs <= 0.0) { snprintf(buf, n, "dxgi:settling"); return buf; }
    snprintf(buf, n, "%.2fms/%.2fHz lat %.1f gl %ld (%ldh/%ldd) dj %ld",
             s->periodMs, 1000.0 / s->periodMs, s->latchMs,
             (long)s->glitches, (long)s->holds, (long)s->drops, (long)s->disjoints);
    return buf;
}
