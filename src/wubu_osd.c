/*
 * wubu_osd.c -- the on-screen display, as pixels.
 *
 * WHY THIS FILE EXISTS
 *
 * The first version of the F1 feedback was vkCmdClearAttachments: two solid
 * rectangles, a black one and an amber one. It was visible, and it looked like a
 * bug -- a big black box sitting on the game. A television says "AV-1", "MOVIE",
 * "HDR" with a soft translucent pill and clean lettering, and that is the whole
 * point of a TV demo mode: it should read as television, not as a debug overlay.
 *
 * So the OSD is generated here, on the CPU, into an RGBA buffer: a translucent
 * rounded pill, an accent bar coloured by state, and two lines of text drawn from
 * a built-in 5x7 font. No font file, no dependency, no shader per glyph -- the
 * Vulkan side just uploads this buffer once per message and blits it with a single
 * textured quad and alpha blending.
 *
 * Everything here is pure C11 and touches no GPU type, so it can be diffed and
 * unit-checked on its own (tools/test_osd.c renders a PPM).
 */
#include "wubu_osd.h"

#include <string.h>

/*
 * 5x7 glyphs, rows top to bottom, 5 bits per row, bit 4 = leftmost dot.
 * Only the characters the OSD actually prints are here; an unknown character
 * renders as a blank rather than garbage.
 */
static const char *glyph(char ch) {
    static const char *G[128];
    static int init = 0;
    if (!init) {
        G['A'] = "01110" "10001" "10001" "11111" "10001" "10001" "10001";
        G['B'] = "11110" "10001" "10001" "11110" "10001" "10001" "11110";
        G['C'] = "01110" "10001" "10000" "10000" "10000" "10001" "01110";
        G['D'] = "11110" "10001" "10001" "10001" "10001" "10001" "11110";
        G['E'] = "11111" "10000" "10000" "11110" "10000" "10000" "11111";
        G['F'] = "11111" "10000" "10000" "11110" "10000" "10000" "10000";
        G['G'] = "01110" "10001" "10000" "10111" "10001" "10001" "01111";
        G['H'] = "10001" "10001" "10001" "11111" "10001" "10001" "10001";
        G['I'] = "01110" "00100" "00100" "00100" "00100" "00100" "01110";
        G['J'] = "00111" "00010" "00010" "00010" "00010" "10010" "01100";
        G['K'] = "10001" "10010" "10100" "11000" "10100" "10010" "10001";
        G['L'] = "10000" "10000" "10000" "10000" "10000" "10000" "11111";
        G['M'] = "10001" "11011" "10101" "10101" "10001" "10001" "10001";
        G['N'] = "10001" "11001" "10101" "10011" "10001" "10001" "10001";
        G['O'] = "01110" "10001" "10001" "10001" "10001" "10001" "01110";
        G['P'] = "11110" "10001" "10001" "11110" "10000" "10000" "10000";
        G['Q'] = "01110" "10001" "10001" "10001" "10101" "10010" "01101";
        G['R'] = "11110" "10001" "10001" "11110" "10100" "10010" "10001";
        G['S'] = "01111" "10000" "10000" "01110" "00001" "00001" "11110";
        G['T'] = "11111" "00100" "00100" "00100" "00100" "00100" "00100";
        G['U'] = "10001" "10001" "10001" "10001" "10001" "10001" "01110";
        G['V'] = "10001" "10001" "10001" "10001" "10001" "01010" "00100";
        G['W'] = "10001" "10001" "10001" "10101" "10101" "11011" "10001";
        G['X'] = "10001" "10001" "01010" "00100" "01010" "10001" "10001";
        G['Y'] = "10001" "10001" "01010" "00100" "00100" "00100" "00100";
        G['Z'] = "11111" "00001" "00010" "00100" "01000" "10000" "11111";
        G['0'] = "01110" "10001" "10011" "10101" "11001" "10001" "01110";
        G['1'] = "00100" "01100" "00100" "00100" "00100" "00100" "01110";
        G['2'] = "01110" "10001" "00001" "00010" "00100" "01000" "11111";
        G['3'] = "11110" "00001" "00001" "01110" "00001" "00001" "11110";
        G['4'] = "00010" "00110" "01010" "10010" "11111" "00010" "00010";
        G['5'] = "11111" "10000" "11110" "00001" "00001" "10001" "01110";
        G['6'] = "00110" "01000" "10000" "11110" "10001" "10001" "01110";
        G['7'] = "11111" "00001" "00010" "00100" "01000" "01000" "01000";
        G['8'] = "01110" "10001" "10001" "01110" "10001" "10001" "01110";
        G['9'] = "01110" "10001" "10001" "01111" "00001" "00010" "01100";
        G[' '] = "00000" "00000" "00000" "00000" "00000" "00000" "00000";
        G[':'] = "00000" "00100" "00100" "00000" "00100" "00100" "00000";
        G['.'] = "00000" "00000" "00000" "00000" "00000" "00110" "00110";
        G['-'] = "00000" "00000" "00000" "11111" "00000" "00000" "00000";
        G['/'] = "00001" "00010" "00010" "00100" "01000" "01000" "10000";
        G['%'] = "11001" "11010" "00010" "00100" "01000" "01011" "10011";
        G['+'] = "00000" "00100" "00100" "11111" "00100" "00100" "00000";
        G['('] = "00010" "00100" "01000" "01000" "01000" "00100" "00010";
        G[')'] = "01000" "00100" "00010" "00010" "00010" "00100" "01000";
        G['>'] = "01000" "00100" "00010" "00001" "00010" "00100" "01000";
        init = 1;
    }
    return ((unsigned char)ch < 128) ? G[(unsigned char)ch] : NULL;
}

static void put_px(uint32_t *px, int w, int h, int x, int y, uint32_t argb) {
    if (x < 0 || y < 0 || x >= w || y >= h) return;
    px[y * w + x] = argb;
}

/* alpha-blend one pixel (source over destination), both non-premultiplied */
static void blend_px(uint32_t *px, int w, int h, int x, int y, uint32_t argb, float cov) {
    if (x < 0 || y < 0 || x >= w || y >= h || cov <= 0.0f) return;
    uint32_t d = px[y * w + x];
    float sa = ((argb >> 24) & 0xFF) / 255.0f * cov;
    float sr = ((argb >> 16) & 0xFF) / 255.0f;
    float sg = ((argb >> 8) & 0xFF) / 255.0f;
    float sb = (argb & 0xFF) / 255.0f;
    float dr = ((d >> 16) & 0xFF) / 255.0f;
    float dg = ((d >> 8) & 0xFF) / 255.0f;
    float db = (d & 0xFF) / 255.0f;
    float da = ((d >> 24) & 0xFF) / 255.0f;
    float oa = sa + da * (1.0f - sa);
    float orr = (sr * sa + dr * da * (1.0f - sa)) / (oa > 0.0f ? oa : 1.0f);
    float og = (sg * sa + dg * da * (1.0f - sa)) / (oa > 0.0f ? oa : 1.0f);
    float ob = (sb * sa + db * da * (1.0f - sa)) / (oa > 0.0f ? oa : 1.0f);
    uint32_t r = (uint32_t)(orr * 255.0f + 0.5f) & 0xFF;
    uint32_t g = (uint32_t)(og * 255.0f + 0.5f) & 0xFF;
    uint32_t b = (uint32_t)(ob * 255.0f + 0.5f) & 0xFF;
    uint32_t a = (uint32_t)(oa * 255.0f + 0.5f) & 0xFF;
    px[y * w + x] = (a << 24) | (r << 16) | (g << 8) | b;
}

/* Draw text with a soft edge: each font dot is a scale x scale block, and the
   block edge fades, which is what stops 5x7 from looking like a debug print. */
static void draw_text(uint32_t *px, int w, int h, int x0, int y0, int scale,
                      const char *s, uint32_t argb) {
    int x = x0;
    for (const char *p = s; *p; p++) {
        const char *g = glyph(*p);
        if (g) {
            for (int row = 0; row < 7; row++) {
                for (int col = 0; col < 5; col++) {
                    if (g[row * 5 + col] != '1') continue;
                    for (int sy = 0; sy < scale; sy++) {
                        for (int sx = 0; sx < scale; sx++) {
                            float cov = 1.0f;
                            if (sx == 0 || sy == 0) cov = 0.72f;   /* soft corner */
                            blend_px(px, w, h, x + col * scale + sx,
                                     y0 + row * scale + sy, argb, cov);
                        }
                    }
                }
            }
        }
        x += 6 * scale;   /* 5 wide + 1 gap */
    }
    (void)put_px;
}

/* Rounded translucent pill: TV-OSD shape, not a hard rectangle. */
static void pill(uint32_t *px, int w, int h, int x0, int y0, int pw, int ph,
                 uint32_t argb, int radius) {
    for (int y = 0; y < ph; y++) {
        for (int x = 0; x < pw; x++) {
            float cov = 1.0f;
            int cx = -1, cy = -1;
            if (x < radius) cx = radius - x;
            else if (x >= pw - radius) cx = x - (pw - radius - 1);
            if (y < radius) cy = radius - y;
            else if (y >= ph - radius) cy = y - (ph - radius - 1);
            if (cx > 0 && cy > 0) {
                float d = (float)(cx * cx + cy * cy);
                float r2 = (float)(radius * radius);
                if (d > r2) continue;
                cov = 1.0f - (d / r2) * 0.55f;   /* feather the corner */
            }
            blend_px(px, w, h, x0 + x, y0 + y, argb, cov);
        }
    }
}

void wubu_osd_draw(uint32_t *rgba, int w, int h, const char *line1,
                   const char *line2, int accent_rgb) {
    if (!rgba || w <= 0 || h <= 0 || !line1) return;
    memset(rgba, 0, (size_t)w * (size_t)h * sizeof(uint32_t));

    /* pill occupies the left half-ish of the buffer, vertically centred */
    int ph = h - 12;
    int pyy = (h - ph) / 2;
    pill(rgba, w, h, 8, pyy, w - 16, ph, 0xD9101216u, (h / 3) > 2 ? (h / 3) : 2);

    /* accent stripe: the state colour, the same language a TV uses for its input
       label. Amber for the enhanced look, cool blue for standard. */
    uint32_t acc = 0xFF000000u | ((uint32_t)((accent_rgb >> 16) & 0xFF) << 16)
                               | ((uint32_t)((accent_rgb >> 8) & 0xFF) << 8)
                               | ((uint32_t)(accent_rgb & 0xFF));
    pill(rgba, w, h, 8, pyy, 6, ph, acc, 2);

    int s1 = (h >= 64) ? 3 : 2;
    draw_text(rgba, w, h, 30, pyy + 8, s1, line1, 0xFFF2F4F8u);
    if (line2 && *line2) {
        int s2 = (h >= 64) ? 2 : 1;
        draw_text(rgba, w, h, 31, pyy + 10 + 7 * s1 + 6, s2, line2, 0xC8AEB6C2u);
    }
}
