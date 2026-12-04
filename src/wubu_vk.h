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
int      wubu_vk_frame(wubu_vk *c, const void *yuy2, int pitch, int fitMode, double *outPresentMs);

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
#endif
