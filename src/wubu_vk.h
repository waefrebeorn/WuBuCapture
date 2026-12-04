#ifndef WUBU_VK_H
#define WUBU_VK_H
/*
 * wubu_vk.h -- Vulkan presenter for WuBuCapture.
 *
 * Opaque by design (creed): the caller never sees a VkInstance, a VkDevice or a
 * queue. It hands over one YUY2 frame and gets a presented swapchain image back.
 * Nothing outside this module may include <vulkan/vulkan.h>.
 *
 * WHY THIS EXISTS
 *   The D3D11 path measured 1.5 ms arrival->Present on a 59.936 Hz panel with
 *   DXGI_PRESENT_ALLOW_TEARING. VK_PRESENT_MODE_IMMEDIATE_KHR is the documented
 *   equivalent (does not wait for vsync, may tear, no queueing), so this module
 *   has to match or beat that number before it is allowed to become the default.
 *
 * CAPTURE STAYS MEDIA FOUNDATION. There is no Vulkan equivalent of the Windows
 * video capture stack, and MF is already a C API. Only rendering moved.
 */
#include <stdint.h>

typedef struct wubu_vk wubu_vk;

/*
 * hwnd      window to present into (created by the caller, WS_POPUP fullscreen
 *           works: the extent is taken from the client area at create time)
 * srcW/srcH captured frame size (1920x1080); the module scales to the window
 * fitMode   0 = stretch to fill (what this app defaults to), 1 = uniform fit
 * err       filled with a human-readable reason on failure
 */
wubu_vk *wubu_vk_create(void *hwnd, int srcW, int srcH, int fitMode, char *err, int errlen);
void     wubu_vk_destroy(wubu_vk *c);

/* Window/size changed. Cheap no-op if unchanged; returns 0 on success. */
int      wubu_vk_resize(wubu_vk *c, int width, int height);

/*
 * Upload one YUY2 frame, decode it on the compute queue, and present.
 * pitch is the source row pitch in bytes; 0 means tight (srcW*2).
 * outPresentMs receives the wall time spent inside vkQueuePresentKHR.
 * Returns 0 on success, non-zero when the swapchain went out of date (caller
 * should resize and retry next frame).
 */
/*
 * srcTimeMsMs is the CAPTURE ARRIVAL STAMP (same QPC base as the app's qpc_now),
 * 0 if unknown. It is passed in because the module cannot measure the source rate
 * from the gaps between its own calls: the presenter deliberately blocks to space
 * frames on the panel's refreshes, so those gaps include our own waiting. Measuring
 * the source that way made a correctly paced 100 Hz output look like a 52 fps
 * source, which pushed the ratio the wrong way. The stamp is the truth.
 */
int      wubu_vk_frame(wubu_vk *c, const void *yuy2, int pitch, int fitMode, double *outPresentMs,
                       double srcTimeMsMs);

/* One-line state for the window title: device name, present mode, image count. */
const char *wubu_vk_note(const wubu_vk *c);

/*
 * WHAT THE SIGNAL IS ACTUALLY DOING
 *
 * A console or app that claims 60 fps while drawing 30 sends the same 60 Hz
 * signal with every real frame twice (A A B B). The capture source's frame rate
 * therefore says nothing about the content, and generating frames without knowing
 * this produces interpolations of two identical frames.
 *
 * These numbers come from a per-frame 16x16 block diff of this frame against the
 * previous one (see tools/shader/blockdiff.comp and src/wubu_cadence.c).
 */
typedef struct {
    int    isNew;          /* 1 = this frame is new content, 0 = repeat */
    int    period;         /* 1 = every frame new, 2 = 30 fps in 60, 3 = 20 fps, 0 = unsteady */
    int    held;           /* 1 = the learned rhythm, not the measurement, decided */
    double contentHz;      /* measured rate of NEW frames (0 until known) */
    double maxBlockDiff;   /* largest 16x16 block difference, 0..255 */
    double meanBlockDiff;  /* mean block difference, 0..255 */
    double line;           /* learned two-band threshold (0 = fixed rule in use) */
} wubu_vk_content;

void wubu_vk_content_get(wubu_vk *c, wubu_vk_content *out);

/*
 * F1 "store TV" demo mode.
 *
 * ON: sharpen + saturation on every frame, and frame interpolation ONLY when the
 * cadence shows the content is genuinely slower than the output (period >= 2, i.e.
 * 30 fps in a 60 Hz signal). The interpolation costs one tick of latency by
 * construction -- mid(prev,cur) cannot be shown before cur has arrived.
 * OFF: the plain decoded frame, no extra passes.
 */
void wubu_vk_osd(wubu_vk *c, double seconds);
/* Capture -> presenter: does this frame repeat the previous picture? */
void wubu_vk_source_dup(wubu_vk *c, int isDup);

/* Same pill as F1, with your own text (0xRRGGBB accent). */
void wubu_vk_osd_text(wubu_vk *c, const char *l1, const char *l2, int accent, double seconds);
void wubu_vk_set_demo(wubu_vk *c, int on);
int  wubu_vk_get_demo(const wubu_vk *c);

/*
 * FIXED-RATIO FRAME GENERATION for a panel faster than the content.
 *
 * 60 fps into 100 Hz is 1.667 refreshes per frame: the picture is held 2,2,1
 * refreshes (judder) and, presenting on arrival, lands mid-scan (tearing). With
 * gen ON the swapchain is rebuilt as FIFO and every refresh gets its own frame --
 * mix(prevReal, cur, alpha) for the slots between two real frames.
 *
 * Cost, by construction: the output runs one source interval behind (interpolation
 * cannot show a frame that has not arrived) plus up to one refresh of vsync.
 * outHz is the panel refresh; 0 disables. Returns 0 on success.
 */
void wubu_vk_set_gen(wubu_vk *c, int on, double outHz);
int  wubu_vk_get_gen(const wubu_vk *c);
/*
 * Hand the presenter the panel's TRUE period (from the EDID rational rate, e.g.
 * 59936/1000 -> 16.6845 ms), not the nominal 16.6667 ms.
 *
 * The capture card delivers at a median 16.357 ms (61.1 Hz) while this panel scans
 * every 16.6845 ms, so ~2% of frames have no refresh to land in. Without a grid they
 * pile up and are dropped in clumps, which is the sub-second stutter that makes
 * smooth-looking telemetry feel like 24-35 fps.
 */
void wubu_vk_set_panel_ms(wubu_vk *c, double panelMs);
/*
 * Cycle immediate -> mailbox -> fifo live, rebuilding the swapchain. IMMEDIATE is the
 * only one that tears and the only one with no vblank wait, so the choice between them
 * is a judgement call about what looks worse on this particular panel -- the operator
 * makes it, not the code.
 */
void        wubu_vk_cycle_present(wubu_vk *c);
const char *wubu_vk_present_name(const wubu_vk *c);
const char *wubu_vk_present_short(const wubu_vk *c);
unsigned long long wubu_vk_presents(const wubu_vk *c);
void wubu_vk_gen_stats(const wubu_vk *c, double *srcHz, double *ratio);
const char *wubu_vk_present_mode(const wubu_vk *c);
#endif
