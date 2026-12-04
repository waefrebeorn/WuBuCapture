/*
 * probe_topo.c -- print every ACTIVE display path: desktop rect, source size,
 * exact rational refresh, and the 60 Hz sync-interval verdict.
 *
 * Why: every latency/tearing decision in WuBuCapture depends on which panel the
 * window is on and whether 60.000 fps divides it evenly. Reading that by eye off
 * the Windows settings UI is how this project got the wrong rate twice.
 *
 * Build:
 *   gcc -O2 -std=c11 -Wall -o probe_topo.exe src/probe_topo.c -luser32 -lgdi32
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <wingdi.h>
#include <stdio.h>

static void verdict(double hz) {
    if (hz <= 0.0) { printf("    verdict: UNKNOWN rate -> cannot reason\n"); return; }
    /* panels-per-frame for a 60.000 fps source */
    double pf = hz / 60.0;
    int iv = (int)(pf + 0.5);
    double err = (iv > 0) ? (pf - (double)iv) / (double)iv * 100.0 : 0.0;
    printf("    panels per 60.000fps frame = %.6f", pf);
    if (pf < 1.0) {
        printf("  -> source FASTER than panel (must drop)\n");
        return;
    }
    if (err < 0.1 && err > -0.1)
        printf("  -> EVEN (sync interval %d, %.4f ms/frame)\n", iv, 1000.0 / hz * iv);
    else
        printf("  -> UNEVEN by %.4f%% (no integer cadence)\n", err);
    printf("    refresh period = %.6f ms   [Present(1) headroom at 60fps = %.3f ms]\n",
           1000.0 / hz, 1000.0 / hz);
}

int main(void) {
    UINT32 n_paths = 0, n_modes = 0;
    LONG rc = GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &n_paths, &n_modes);
    if (rc != 0) { printf("GetDisplayConfigBufferSizes failed %ld\n", (long)rc); return 1; }

    DISPLAYCONFIG_PATH_INFO *paths = calloc(n_paths, sizeof *paths);
    DISPLAYCONFIG_MODE_INFO *modes = calloc(n_modes ? n_modes : 1, sizeof *modes);
    if (!paths || !modes) return 1;
    rc = QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &n_paths, paths, &n_modes, modes, NULL);
    if (rc != 0) { printf("QueryDisplayConfig failed %ld\n", (long)rc); return 1; }

    printf("active paths: %u, mode infos: %u\n\n", (unsigned)n_paths, (unsigned)n_modes);
    for (UINT32 i = 0; i < n_paths; i++) {
        if (!(paths[i].flags & DISPLAYCONFIG_PATH_ACTIVE)) continue;
        DISPLAYCONFIG_RATIONAL rr = paths[i].targetInfo.refreshRate;
        double hz = (rr.Denominator ? (double)rr.Numerator / (double)rr.Denominator : 0.0);

        UINT32 smi = paths[i].sourceInfo.modeInfoIdx;
        LONG sx = 0, sy = 0, sw = 0, sh = 0;
        if (smi != 0xFFFFFFFF && smi < n_modes &&
            modes[smi].infoType == DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE) {
            sx = modes[smi].sourceMode.position.x;
            sy = modes[smi].sourceMode.position.y;
            sw = (LONG)modes[smi].sourceMode.width;
            sh = (LONG)modes[smi].sourceMode.height;
        }

        /* Friendly name of the target, for identifying the panel by eye. */
        DISPLAYCONFIG_TARGET_DEVICE_NAME tn;
        memset(&tn, 0, sizeof tn);
        tn.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_NAME;
        tn.header.size = sizeof tn;
        tn.header.adapterId = paths[i].targetInfo.adapterId;
        tn.header.id = paths[i].targetInfo.id;
        WCHAR mon[64] = L"?", dev[64] = L"?";
        if (DisplayConfigGetDeviceInfo(&tn.header) == 0) {
            wcsncpy(mon, tn.monitorFriendlyDeviceName, 63);
            wcsncpy(dev, tn.monitorDevicePath, 63);
            /* keep only the tail of the path: ...\DISPLAY#XXX#... */
            WCHAR *p = wcsrchr(dev, L'#');
            if (p) { WCHAR *q = dev; while (*p) *q++ = *p++; *q = 0; }
        }
        char mona[128] = "?";
        WideCharToMultiByte(CP_UTF8, 0, mon, -1, mona, sizeof mona, 0, 0);

        printf("[%u] desktop rect (%ld,%ld) %ldx%ld   %u/%u = %.6f Hz   %s\n",
               i, (long)sx, (long)sy, (long)sw, (long)sh,
               rr.Numerator, rr.Denominator, hz, mona);
        double pf = (hz > 0.0) ? hz / 60.0 : 0.0;
        printf("    panels/frame %.6f  frame-hold-if-iv1 %.3f ms  delta-to-60Hz %.4f Hz\n",
               pf, hz > 0.0 ? 1000.0 / hz : 0.0, hz - 60.0);
        verdict(hz);
        printf("\n");
    }

    /* Desktop metrics: DPI/scale can change what "exact fit" means for flip. */
    printf("primary %dx%d  virtual screen %dx%d\n",
           GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN),
           GetSystemMetrics(SM_CXVIRTUALSCREEN), GetSystemMetrics(SM_CYVIRTUALSCREEN));
    free(paths); free(modes);
    return 0;
}
