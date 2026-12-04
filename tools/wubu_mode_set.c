/*
 * wubu_mode_set -- save / set / restore a display mode, reversibly.
 *
 * Why this exists: the HP ENVY 34 supports 3440x1440@100 as well as the @59.936
 * it currently runs, and the refresh period sets the granularity of every
 * vsync-paced frame this app presents (16.68 ms vs 10.00 ms). Testing that
 * properly means actually running the panel at 100 Hz for a measurement, which
 * must be undoable without a reboot.
 *
 *   wubu_mode_set save    <file>                 record the CURRENT mode
 *   wubu_mode_set set     <dev> <w> <h> <hz>     apply a matching mode (session only)
 *   wubu_mode_set restore <file>                 put back what save recorded
 *   wubu_mode_set list    <dev> <w> <h>          every refresh rate offered
 *
 * ChangeDisplaySettingsExW is called with dwflags = 0, so the change is NOT
 * written to the registry: a logoff/reboot restores the user's saved mode even
 * if this is never called again. That is deliberate -- a test tool must not be
 * able to permanently change the owner's display.
 */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void dev_name(char *out, size_t n, int index) {
    snprintf(out, n, "\\\\.\\DISPLAY%d", index);
}

static int find_mode(const char *dev, DWORD w, DWORD h, DWORD hz, DEVMODEW *out) {
    DEVMODEW dm;
    for (DWORD i = 0; ; i++) {
        ZeroMemory(&dm, sizeof dm);
        dm.dmSize = sizeof dm;
        if (!EnumDisplaySettingsW(NULL, i, &dm)) break;   /* primary device modes */
        if (dm.dmPelsWidth == w && dm.dmPelsHeight == h &&
            dm.dmDisplayFrequency == hz &&
            (dm.dmFields & DM_DISPLAYFREQUENCY)) {
            *out = dm;
            return 1;
        }
    }
    return 0;
}

static int wide_from_utf8(const char *s, WCHAR *out, size_t n) {
    return MultiByteToWideChar(CP_UTF8, 0, s, -1, out, (int)n) > 0;
}

int main(int argc, char **argv) {
    WCHAR dev[64];
    if (argc < 2) { fprintf(stderr, "usage: see header\n"); return 2; }

    if (!strcmp(argv[1], "save") && argc >= 3) {
        DEVMODEW dm; ZeroMemory(&dm, sizeof dm); dm.dmSize = sizeof dm;
        if (!EnumDisplaySettingsExW(NULL, ENUM_CURRENT_SETTINGS, &dm, 0)) {
            fprintf(stderr, "EnumDisplaySettings failed %lu\n", (unsigned long)GetLastError());
            return 1;
        }
        FILE *f = fopen(argv[2], "w");
        if (!f) return 1;
        fprintf(f, "%lu %lu %lu %lu\n", (unsigned long)dm.dmPelsWidth,
                (unsigned long)dm.dmPelsHeight, (unsigned long)dm.dmDisplayFrequency,
                (unsigned long)dm.dmBitsPerPel);
        fclose(f);
        printf("saved %lux%lu @ %lu Hz\n", (unsigned long)dm.dmPelsWidth,
               (unsigned long)dm.dmPelsHeight, (unsigned long)dm.dmDisplayFrequency);
        return 0;
    }

    if (!strcmp(argv[1], "set") && argc >= 6) {
        /* argv[2] is a device name like "\\.\DISPLAY1"; forward slashes in a
           shell argument are normalised to backslashes because MSYS mangles
           nothing here but users type them both ways. */
        char d[64]; snprintf(d, sizeof d, "%s", argv[2]);
        for (char *p = d; *p; p++) if (*p == '/') *p = '\\';
        if (!wide_from_utf8(d, dev, 64)) return 1;
        DEVMODEW dm;
        if (!find_mode(d, (DWORD)atoi(argv[3]), (DWORD)atoi(argv[4]),
                       (DWORD)atoi(argv[5]), &dm)) {
            fprintf(stderr, "no mode %sx%s@%s on %s\n", argv[3], argv[4], argv[5], d);
            return 1;
        }
        LONG r = ChangeDisplaySettingsExW(NULL, &dm, NULL, 0, NULL);
        printf("ChangeDisplaySettingsEx -> %ld (%s)\n", (long)r,
               r == DISP_CHANGE_SUCCESSFUL ? "ok" : "FAILED");
        return r == DISP_CHANGE_SUCCESSFUL ? 0 : 1;
    }

    if (!strcmp(argv[1], "restore") && argc >= 3) {
        unsigned long w = 0, h = 0, hz = 0, bpp = 0;
        FILE *f = fopen(argv[2], "r");
        if (!f) { fprintf(stderr, "cannot read %s\n", argv[2]); return 1; }
        if (fscanf(f, "%lu %lu %lu %lu", &w, &h, &hz, &bpp) != 4) { fclose(f); return 1; }
        fclose(f);
        DEVMODEW dm; ZeroMemory(&dm, sizeof dm); dm.dmSize = sizeof dm;
        dm.dmPelsWidth = (DWORD)w; dm.dmPelsHeight = (DWORD)h;
        dm.dmDisplayFrequency = (DWORD)hz; dm.dmBitsPerPel = (DWORD)bpp;
        dm.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT | DM_DISPLAYFREQUENCY | DM_BITSPERPEL;
        LONG r = ChangeDisplaySettingsExW(NULL, &dm, NULL, 0, NULL);
        printf("restore %lux%lu@%lu -> %ld (%s)\n", w, h, hz, (long)r,
               r == DISP_CHANGE_SUCCESSFUL ? "ok" : "FAILED");
        return r == DISP_CHANGE_SUCCESSFUL ? 0 : 1;
    }

    if (!strcmp(argv[1], "list") && argc >= 5) {
        char d[64]; snprintf(d, sizeof d, "%s", argv[2]);
        for (char *p = d; *p; p++) if (*p == '/') *p = '\\';
        if (!wide_from_utf8(d, dev, 64)) return 1;
        DEVMODEW dm; DWORD w = (DWORD)atoi(argv[3]), h = (DWORD)atoi(argv[4]);
        printf("%s %lux%lu refresh rates:\n", d, (unsigned long)w, (unsigned long)h);
        for (DWORD i = 0; ; i++) {
            ZeroMemory(&dm, sizeof dm); dm.dmSize = sizeof dm;
            if (!EnumDisplaySettingsW(NULL, i, &dm)) break;
            if (dm.dmPelsWidth == w && dm.dmPelsHeight == h && dm.dmDisplayFrequency)
                printf("  %lu Hz\n", (unsigned long)dm.dmDisplayFrequency);
        }
        return 0;
    }

    fprintf(stderr, "unknown command\n");
    return 2;
}
