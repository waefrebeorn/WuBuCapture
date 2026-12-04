/*
 * wubu_ctl.c -- drive WuBuCapture from a script: put the cursor on a display,
 * find its window, send a key, read the window rect back.
 *
 * Why this exists: every latency measurement needs the app in an exact,
 * repeatable place (fullscreen on the LG at (3440,0)), and WuBuCapture chooses
 * its display from the CURSOR. Doing that by hand is not reproducible, and a
 * headless measurement session cannot click at all.
 *
 * Build:
 *   gcc -O2 -std=c11 -Wall -o wubu_ctl.exe wubu_ctl.c -luser32
 *
 * Usage:
 *   wubu_ctl cursor X Y
 *   wubu_ctl find   WuBuCapture
 *   wubu_ctl key    WuBuCapture F
 *   wubu_ctl move   WuBuCapture 3440 0 2560 1440
 *   wubu_ctl rect   WuBuCapture
 *   wubu_ctl title  WuBuCapture      (prints the live title text)
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>

static const char *g_needle;
static HWND g_found;

static BOOL CALLBACK enum_cb(HWND h, LPARAM l) {
    (void)l;
    if (!IsWindowVisible(h)) return TRUE;
    char buf[512];
    int n = GetWindowTextA(h, buf, (int)sizeof buf);
    if (n <= 0) return TRUE;
    /* Case-insensitive substring match; the app rewrites its title with live
       telemetry, so an exact match would be a race. */
    for (int i = 0; buf[i]; i++) {
        int j = 0;
        while (g_needle[j] &&
               tolower((unsigned char)buf[i + j]) == tolower((unsigned char)g_needle[j]))
            j++;
        if (!g_needle[j]) { g_found = h; return FALSE; }
    }
    return TRUE;
}

static HWND find_by_title(const char *needle) {
    g_needle = needle; g_found = NULL;
    EnumWindows(enum_cb, 0);
    return g_found;
}

static int usage(void) {
    fprintf(stderr,
        "usage:\n"
        "  wubu_ctl cursor X Y\n"
        "  wubu_ctl find <title-substring>\n"
        "  wubu_ctl key <title-substring> <char|0xVK>\n"
        "  wubu_ctl move <title-substring> X Y W H\n"
        "  wubu_ctl rect <title-substring>\n"
        "  wubu_ctl title <title-substring>\n");
    return 2;
}

int main(int argc, char **argv) {
    if (argc < 2) return usage();
    SetProcessDPIAware();

    if (!strcmp(argv[1], "cursor")) {
        if (argc < 4) return usage();
        int x = atoi(argv[2]), y = atoi(argv[3]);
        if (!SetCursorPos(x, y)) { fprintf(stderr, "SetCursorPos failed %lu\n",
                                           (unsigned long)GetLastError()); return 1; }
        POINT p; GetCursorPos(&p);
        printf("cursor %ld %ld\n", (long)p.x, (long)p.y);
        return 0;
    }
    if (argc < 3) return usage();
    HWND h = find_by_title(argv[2]);
    if (!h) { fprintf(stderr, "no window matching '%s'\n", argv[2]); return 1; }

    if (!strcmp(argv[1], "find")) {
        RECT r; GetWindowRect(h, &r);
        printf("hwnd %p rect %ld,%ld %ldx%ld\n", (void *)h,
               (long)r.left, (long)r.top, (long)(r.right - r.left), (long)(r.bottom - r.top));
        return 0;
    }
    if (!strcmp(argv[1], "rect")) {
        RECT r; GetWindowRect(h, &r);
        printf("%ld,%ld %ldx%ld\n", (long)r.left, (long)r.top,
               (long)(r.right - r.left), (long)(r.bottom - r.top));
        return 0;
    }
    if (!strcmp(argv[1], "title")) {
        char buf[512]; GetWindowTextA(h, buf, (int)sizeof buf);
        printf("%s\n", buf);
        return 0;
    }
    if (!strcmp(argv[1], "key")) {
        if (argc < 4) return usage();
        WPARAM vk;
        if (argv[3][0] == '0' && (argv[3][1] == 'x' || argv[3][1] == 'X'))
            vk = (WPARAM)strtoul(argv[3], NULL, 16);
        else
            vk = (WPARAM)toupper((unsigned char)argv[3][0]);
        /* PostMessage rather than SendInput: this must work while another app
           has focus, or the keypress would go to the wrong window. */
        PostMessageA(h, WM_KEYDOWN, vk, 0);
        PostMessageA(h, WM_KEYUP, vk, 0);
        printf("posted key 0x%llX to %p\n", (unsigned long long)vk, (void *)h);
        return 0;
    }
    if (!strcmp(argv[1], "move")) {
        if (argc < 7) return usage();
        int x = atoi(argv[3]), y = atoi(argv[4]);
        int w = atoi(argv[5]), hh = atoi(argv[6]);
        SetWindowPos(h, HWND_TOP, x, y, w, hh, SWP_SHOWWINDOW | SWP_FRAMECHANGED);
        RECT r; GetWindowRect(h, &r);
        printf("moved -> %ld,%ld %ldx%ld\n", (long)r.left, (long)r.top,
               (long)(r.right - r.left), (long)(r.bottom - r.top));
        return 0;
    }
    return usage();
}
