/*
 * wubu_cadence.h -- work out the REAL frame rate of a captured signal.
 *
 * A PS5 (or any console/app) lying about 60 fps does not send fewer frames per
 * second; it sends the same 60 Hz signal with each real frame scanned out twice:
 *
 *     A A B B C C   ...  30 fps content in a 60 Hz container
 *
 * So the number printed by the capture source is useless. What is needed before
 * any frame can be generated is: "is this frame new content, and how often does
 * new content actually arrive?" That is this module, and nothing more -- it is
 * pure logic over two numbers per frame, so it can be tested against synthetic
 * cadences on the host without a GPU, a card or a console.
 *
 * Design follows the proven approach in smoovplay/framegen/cadence.py: compare
 * 16x16 BLOCK MEANS (block averaging suppresses per-pixel capture noise while
 * the max over blocks still catches small local motion), and treat a frame as
 * new when the largest block difference exceeds a threshold. Over digital HDMI a
 * repeated frame is normally bit-identical, so the margin is enormous; over a
 * re-encoded stream it is not, which is what the adaptive two-band rule is for.
 */
#ifndef WUBU_CADENCE_H
#define WUBU_CADENCE_H

typedef struct wubu_cadence wubu_cadence;   /* opaque */

typedef struct {
    int    isNew;        /* 1 = new content, 0 = repeat of the previous frame */
    int    period;       /* steady repeat period (1 = every frame new, 2 = 30 fps in 60, 0 = unknown) */
    int    held;         /* 1 = the rhythm, not the measurement, made this call */
    double contentHz;    /* measured rate of NEW frames, 0 until known */
    double line;         /* current decision threshold (0 = still using the fixed one) */
} wubu_cad_result;

wubu_cadence *wubu_cad_create(double fixedThreshold);
void          wubu_cad_destroy(wubu_cadence *c);

/* One captured frame. maxBlockDiff / meanBlockDiff are 0..255 luma differences
 * against the previous frame; now_s is any monotonic seconds clock. */
void wubu_cad_frame(wubu_cadence *c, double maxBlockDiff, double meanBlockDiff,
                    double now_s, wubu_cad_result *out);

/* Same, but told the truth instead of estimating it: isDuplicate comes from the
   capture thread's byte hash of the frame. See wubu_cadence.c. */
void wubu_cad_frame_id(wubu_cadence *c, int isDuplicate, double now_s,
                       wubu_cad_result *out);

/* Forget the cadence (scene change, mode switch, stream restart). */
void wubu_cad_reset(wubu_cadence *c);

#endif
