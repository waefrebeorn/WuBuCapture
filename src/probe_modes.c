/*
 * probe_modes.c -- every mode each \\.\DISPLAYnn offers, with the INTEGER
 * dmDisplayFrequency that is the only rate field readable on this SDK.
 *
 * Why it matters: this rig's 60 fps capture source only tears/judders if the
 * panel's true rate differs from 60.000 Hz. The integer field is truncated
 * (59.936 -> 59) but it still DISTINGUISHES a true 60.000 Hz mode (prints 60)
 * from the 59.936 Hz mode (prints 59), so it is enough to answer "is there an
 * exactly-1:1 mode to switch to".
 *
 * Build: gcc -O2 -std=c11 -Wall -o probe_modes.exe src/probe_modes.c -luser32 -lgdi32
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <wingdi.h>
#include <stdio.h>

int main(void) {
    for (int n = 0; n < 8; n++) {
        WCHAR dev[32];
        _snwprintf(dev, 32, L"\\\\.\\DISPLAY%d", n + 1);
        DEVMODEW cur;
        memset(&cur, 0, sizeof cur);
        cur.dmSize = sizeof cur;
        if (!EnumDisplaySettingsW(dev, ENUM_CURRENT_SETTINGS, &cur)) continue;

        char deva[64];
        WideCharToMultiByte(CP_UTF8, 0, dev, -1, deva, sizeof deva, 0, 0);
        printf("%s  current %lux%lu @ %lu Hz  (%ld,%ld)  bits %lu\n",
               deva, (unsigned long)cur.dmPelsWidth, (unsigned long)cur.dmPelsHeight,
               (unsigned long)cur.dmDisplayFrequency,
               (long)cur.dmPosition.x, (long)cur.dmPosition.y,
               (unsigned long)cur.dmBitsPerPel);

        /* Unique (w,h,hz) tuples. */
        DWORD seen[512][3]; int nseen = 0;
        for (DWORD i = 0; ; i++) {
            DEVMODEW dm;
            memset(&dm, 0, sizeof dm);
            dm.dmSize = sizeof dm;
            if (!EnumDisplaySettingsW(dev, i, &dm)) break;
            DWORD key[3] = { dm.dmPelsWidth, dm.dmPelsHeight, dm.dmDisplayFrequency };
            int dup = 0;
            for (int k = 0; k < nseen; k++)
                if (seen[k][0] == key[0] && seen[k][1] == key[1] && seen[k][2] == key[2]) { dup = 1; break; }
            if (dup) continue;
            if (nseen < 512) { seen[nseen][0] = key[0]; seen[nseen][1] = key[1]; seen[nseen][2] = key[2]; nseen++; }
        }
        printf("  %d unique modes:", nseen);
        int col = 0;
        for (int k = 0; k < nseen; k++) {
            /* only show the native width family plus anything >= 1280 wide */
            if (seen[k][0] < 1280) continue;
            printf(" %lux%lu@%lu", (unsigned long)seen[k][0], (unsigned long)seen[k][1],
                   (unsigned long)seen[k][2]);
            if (++col % 5 == 0) printf("\n    ");
        }
        printf("\n");

        /* The question that decides the whole present path: is there an exact
           60-integer mode at this display's native size? */
        int found60 = 0, found59 = 0;
        for (int k = 0; k < nseen; k++) {
            if (seen[k][0] != cur.dmPelsWidth || seen[k][1] != cur.dmPelsHeight) continue;
            if (seen[k][2] == 60) found60 = 1;
            if (seen[k][2] == 59) found59 = 1;
        }
        printf("  native-size rates: %s%s%s\n\n",
               found59 ? "59(truncated 59.9xx) " : "",
               found60 ? "60(exact-or-59.94-family) " : "",
               (!found59 && !found60) ? "neither" : "");
    }
    return 0;
}
