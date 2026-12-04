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
#endif
