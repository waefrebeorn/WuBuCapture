/*
 * wubu_osd.h -- CPU-side on-screen display bitmaps.
 *
 * No Vulkan types here on purpose: the text/pill rasteriser is testable on its
 * own, and wubu_vk.c is the only file allowed to include <vulkan/vulkan.h>.
 */
#ifndef WUBU_OSD_H
#define WUBU_OSD_H

#include <stdint.h>

/*
 * Fill rgba[0..w*h) with the OSD: translucent pill, accent stripe, two text lines.
 * Pixel format is 0xAARRGGBB, non-premultiplied, which is what the upload and the
 * blend state on the presenter side expect.
 * accent_rgb is 0xRRGGBB.
 */
void wubu_osd_draw(uint32_t *rgba, int w, int h, const char *line1,
                   const char *line2, int accent_rgb);

#endif
