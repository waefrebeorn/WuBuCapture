/*
 * WuBuCapture — GPU YUV→RGB shader, borderless fullscreen, tearing present
 *
 * Key latency optimizations:
 *   - YUY2 uploaded directly to GPU, pixel shader does BT.709 conversion
 *   - Present(0, DXGI_PRESENT_ALLOW_TEARING) — no vsync wait ever
 *   - Borderless fullscreen (no swap chain resize = no freeze)
 *   - MsgWaitForMultipleObjects — wakes instantly on frame event
 *   - Lock-free triple buffer SPSC queue
 *
 * Build:
 *   gcc -O2 -std=c11 -o WuBuCapture.exe WuBuCapture.c \
 *     -lmfplat -lmf -lmfreadwrite -lmfuuid -ld3d11 -ldxgi -ld3dcompiler \
 *     -lole32 -loleaut32 -luuid -luser32 -lgdi32 -lwinmm -ldxguid
 */
#define COBJMACROS 1

#include <windows.h>
#include <mfapi.h>
#include "wubu_mode.h"
#include "wubu_telem.h"
#include "wubu_rev.h"
#include "wubu_panel.h"
#include "wubu_qdc.h"
#include "wubu_sc.h"
#include "wubu_vk.h"
#include "wubu_stat.h"
/* IDXGISwapChain2 (frame-latency waitable object). dxgi1_3.h is the header that
   declares the interface and its GUID; libdxguid provides the symbol. */
#include <dxgi1_3.h>

/* Attribute GUIDs this MinGW SDK does not declare. Values are the standard
   Media Foundation ones (mfapi.h defines MF_MT_FRAME_SIZE etc. but not these). */
/* DEFINE_GUID declares extern symbols that -luuid does not export for these,
   so define them file-locally as constants instead. */
static const GUID MF_MT_FRAME_SIZE_H_ =
    { 0xdad3ab78, 0x1990, 0x4080, { 0xa5,0x02,0x2c,0x1a,0x8e,0x2e,0x00,0xb4 } };
static const GUID MF_MT_FRAME_RATE_N_ =
    { 0x0c9696c5, 0x8bc1, 0x445c, { 0xa4,0x19,0x03,0x2a,0x6e,0x15,0xf0,0xdd } };
static const GUID MF_MT_FRAME_RATE_D_ =
    { 0x1c628831, 0x4672, 0x43a2, { 0x8e,0xab,0x88,0x51,0x7b,0x61,0xfb,0xbf } };

#include <mfidl.h>
#include <mfreadwrite.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <dxgi1_3.h>   /* IDXGISwapChain2: frame-latency waitable object */
#include <d3dcompiler.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <math.h>

static ID3D11Device *g_dev;
static ID3D11DeviceContext *g_ctx;
static IDXGISwapChain1 *g_swap;
static ID3D11RenderTargetView *g_rtv;
static ID3D11Texture2D *g_yuy2Tex;
static ID3D11ShaderResourceView *g_yuy2Srv;
/* Pass-1 target: source-resolution BGRA the scale pass reads from. */
static ID3D11Texture2D *g_srcTex;
static ID3D11RenderTargetView *g_srcRtv;
static ID3D11ShaderResourceView *g_srcSrv;
static ID3D11VertexShader *g_vs;
static ID3D11PixelShader *g_psYuy2;   /* pass 1: YUY2 -> BGRA at 1920x1080 */
static ID3D11PixelShader *g_psScale;  /* pass 2: BGRA -> window, bilinear   */
static ID3D11InputLayout *g_il;
static ID3D11Buffer *g_vb;
static ID3D11SamplerState *g_samp;

static HWND g_hwnd;
static volatile BOOL g_running = TRUE;
static int g_verbose = 0;          /* -v flag; default silent */

/* defined below; needed before InitD3D runs */
static int  g_exclusive = 0;
static UINT g_bbW = 0, g_bbH = 0;
static ID3D11RenderTargetView *g_bbRtv[2];
static UINT g_bbIndex = 0;      /* advances once per Present; see RenderFrame */
static UINT g_bbCount = 1;      /* back buffers DXGI actually gave us */
static void query_display_res(UINT *w, UINT *h);
/*
 * Per-stage timings of the PRESENT THREAD, declared up here because RenderFrame
 * (which fills them) is defined above the rest of the statistics. See the note
 * at the UpdateSubresource call for why upload and draw are separated.
 */
#define LAT_N 512
static double qpc_now(void);       /* defined below; QPC milliseconds */
static double g_upT[LAT_N];        /* UpdateSubresource (4 MB upload) */
static volatile LONG g_upN = 0;
/* MinGW 16.1's mfidl.h does not declare this one either. Value taken from the
   Windows SDK mfidl.idl (MFSampleExtension_DeviceTimestamp):
     EXTERN_GUID(..., 0x8f3e35e7, 0x2dcd, 0x4887, 0x86, 0x22, 0x2a, 0x58, 0xba,
                 0xa6, 0x52, 0xb0)
   MS docs: "This attribute's value is in the MFTIME domain, sharing an epoch
   with query performance counter (QPC) time and always expressed in 100ns
   units." That is what makes the TRUE capture->photon latency measurable:
   every other clock in this file starts when MF finally hands us the frame, so
   any queueing inside MF/driver is invisible to us. This one does not. */
static const GUID GUID_MFSampleExtension_DeviceTimestamp =
    {0x8f3e35e7, 0x2dcd, 0x4887, {0x86, 0x22, 0x2a, 0x58, 0xba, 0xa6, 0x52, 0xb0}};

static double g_drT[LAT_N];        /* everything else in RenderFrame  */
static volatile LONG g_drN = 0;
/* Device timestamp per capture buffer (QPC-epoch ms, 0 = driver gave none), and
   the resulting true capture->present latency in ms. */
static double g_bufDev[3];
static double g_devP[LAT_N];
static volatile LONG g_devPN = 0;
static double g_lastDevP = 0.0;

/*
 * Frame-latency waitable object (DXGI 1.3). Signalled when the swap chain can
 * accept a frame. Waiting on it BEFORE rendering is what stops Present from
 * parking for a full refresh. NULL if the QI failed, in which case the loop
 * falls back to presenting without the wait.
 */
static HANDLE g_latWait = NULL;
static UINT   g_latMax  = 1;      /* queue depth chosen for the waitable chain */
/* The one and only swap-chain flag word. Creation and ResizeBuffers MUST agree
   (DXGI errors out if a waitable chain is resized with different flags). */
static UINT swapchain_flags(void) {
    return DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING
         | DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
}
static int g_stream_mode = 1;      /* be a good neighbour to OBS by default */
/*
 * CLOCK OWNERSHIP — decided by measurement on DISPLAY3 (2560x1440 @ 119.998 Hz,
 * 1080p60 source), 2026-11-29.
 *
 * 0 = VSync: Present(sync interval 2). Each source frame nominally occupies two
 *     panel refreshes, so cadence is even ON PAPER. Measured, it is not: with a
 *     2-buffer flip chain, Present(2) blocks ~16.7 ms per call, so the loop cannot
 *     keep up with a 60 fps arrival stream and drops to ~50 fps. Present intervals
 *     came out bimodal 16.4 / 25.2 ms (stdev 4.07) -- the 25 ms pairs are a missed
 *     blank costing a full extra refresh. That is the stutter, and it is the
 *     "sync interval is a floor, not a schedule" trap.
 * 1 = tear: present on arrival, Present(0, ALLOW_TEARING), surplus slots to DWM.
 *     Measured on the same setup: 60.3 fps, present stdev 0.12 ms, max 17.1 ms,
 *     p95 latency 11.5 ms (vs 15.3). CPU 0.25 cores -- the spin tail is bounded by
 *     the revolver, so this is not a busy loop and does not build up a queue.
 *     A screen-level count of actual picture changes on DISPLAY3 agreed: 44.3 new
 *     pictures/s with 18 long holds, against 35.4/s with 53 long holds.
 *
 * So tearing is the default. --vsync restores the interval path for A/B.
 */
/*
 * DEFAULT IS NOW BLANK MODE (g_tear = 0), NOT TEAR MODE.
 *
 * The paragraph above is retained as the measurement it is, but it answered a
 * different question than the one the user is actually asking. It compares two
 * ways of NOT having a software grid; it never asks whether presenting
 * mid-refresh is acceptable. On this box it is not: the user reports visible
 * tearing in the picture itself, and ANY SyncInterval 0 present on a panel that
 * is not following us (no VRR) must tear, because the swap chain hands the new
 * frame to the scanout at an arbitrary point inside the refresh.
 *
 * Presenting on arrival still happens in both modes -- the frame is rendered the
 * instant it exists. The only difference is who decides when it is LATCHED:
 *   g_tear = 0  Present(sync interval) -> latched inside a blank. No tear.
 *   g_tear = 1  Present(0, ALLOW_TEARING) -> latched immediately. Tears, unless
 *               the panel does VRR (see the VRR note at the present site).
 *
 * --tear still selects it, because on a FreeSync/G-Sync panel that IS the
 * lowest-latency tear-free mode: MS documents that VRR engagement requires
 * tearing to be enabled, and this box's panels are all on DisplayPort
 * (WmiMonitorConnectionParams: VideoOutputTechnology=10) with VRR ranges
 * declared in EDID (HP ENVY 34: 40-100 Hz, LG ULTRAGEAR: 48-165 Hz).
 */
/*
 * DEFAULT PRESENT PATH: LOW-LATENCY (tear-enabled, present on arrival).
 *
 * This used to be 1 (tear) in the committed code with no instrumentation, and
 * then 0 (blank-paced) after the first measurements. It is 1 again deliberately,
 * because the measurements now say what each choice costs on THIS hardware:
 *
 *   tear/arrival:  frame age at Present-return 1.5 ms
 *   blank-paced:   frame age at Present-return 22-24 ms   (16 ms = one refresh)
 *
 * The 16 ms is not recoverable: with a fixed 59.936 Hz panel and one frame in
 * flight, a frame that arrives just after a blank waits a whole refresh, and
 * Present returns at that blank. Measured on this machine, exclusive fullscreen,
 * a frame-latency waitable object, queue depth 2, BufferCount 3 and Present(0,0)
 * all land in the same 22-24 ms band, so no swap-chain tuning removes it.
 *
 * Meanwhile the capture device delivers 61.9 fps into 59.936 Hz, so the panel
 * cannot show every frame anyway and tear mode drops a few. That is the price of
 * the 16 ms, and it is the better trade: --vsync gives the clean picture back.
 *
 * Reference for the trade-off, on this exact card: eumarcodev/lowlat-capture
 * measures 24.3 ms source->screen with tearing versus 26.5 ms with vsync, and
 * ships the tearing viewer.
 */
static int g_tear = 1;
static int g_fast = 0;   /* Present(0,0): no blank wait, no ALLOW_TEARING */
/*
 * VULKAN PRESENTER -- NOW THE DEFAULT (2026-12-04).
 *
 * It was a flag until it was measured, not until it was read about. Fullscreen
 * 3440x1440, 12 s, same harness and same card as the D3D11 numbers:
 *
 *   Vulkan  61.3 fps  lat 0.0/0.1 -> 1.5/2.7 ms  present 2.08 ms
 *   D3D11   61.4 fps  lat 0.0/0.1 -> 1.3/2.0 ms  present 1.13 ms
 *
 * Parity on the metric that matters, a verified picture (no channel swap, true
 * black, correct white) and a verified swapchain resize (1264x681 -> 3440x1440).
 * The interop seam underneath it was proven exact first: 0/65536 pixels wrong in
 * both directions (tools/vk_interop_probe.c).
 *
 * --d3d11 forces the old renderer back on; a Vulkan create or frame failure also
 * falls back automatically, so a driver regression cannot leave a black window.
 */
static int g_vk_gen = 0;  /* frame gen is presenting/pacing; the app's grid must stand down */
/*
 * Frame generation is ON by default now that it measures correctly: 61 fps source
 * -> 99.96-100.29 fps presented on this 99.982 Hz panel, tear-free (MAILBOX), at
 * 3/5 ms latency. It was opt-in (--gen) only while it was broken. The rate is
 * measured from the source and the panel, never assumed, so a 60 Hz panel or a
 * 144 Hz panel each get their own correct ratio. --nogen (or WUBU_GEN_HZ=0) turns
 * it off; F1 is the picture "store TV" look and is independent of this.
 */
/*
 * FRAME GENERATION IS OFF BY DEFAULT.
 *
 * Rejected on sight: 60 -> 100 Hz interpolation needs one source interval of lag so
 * both bracketing frames exist, which is 16.7 ms of latency on top of capture and
 * decode, and its phase jitter (sd 0.136) is itself judder. For a capture card on a
 * game console that trade is wrong -- latency is the thing you cannot buy back.
 *
 * Default is now one present per captured frame, on arrival, no pacing sleep and no
 * synthesised images. --gen (or F1, the TV demo) turns generation back on for
 * watching film, where 16.7 ms does not matter and even motion does.
 */
static int g_gen = 0;
static int g_demo = 0;   /* F1: store-TV demo (sharpen + colour + frame interpolation) */
static int g_vk = 1;
static wubu_vk *g_vkctx = NULL;
/* 0 = STRETCH the 16:9 source to fill the panel (previous behaviour, fills an
       ultrawide with no bars, costs 34% horizontal distortion on 21:9).
   1 = FIT, preserving aspect, pillarboxed. Toggled with the A key. */
static int g_fitMode = 0;
/*
 * CAPTURE IDENTITY COUNTER.
 *
 * A field-paired / interlaced source can deliver 60 samples per second that carry
 * only 30 distinct pictures. Neither the frame counter nor PresentMon can see that:
 * presents really do happen 60x/s and the display really does change 60x/s. So hash
 * each incoming frame and count how many are byte-identical to the previous one.
 * A high ratio here is the "measures 60, looks like 30" fingerprint.
 */
static volatile LONG g_capIdentical = 0;
/*
 * Per-slot CONTENT IDENTITY, published by the capture thread for the presenter.
 * 1 = this frame is byte-identical to the one before it: the card repeated a
 * frame because its USB output clock is not locked to the HDMI input. A repeat
 * carries no new picture, so it must never consume a panel refresh -- spending
 * one on it is how a unique motion frame gets thrown away instead.
 */
static volatile LONG g_bufDup[3];
static int g_dupRun;              /* consecutive repeats held (run cap) */
static int g_sadLog;              /* WUBU_SAD_LOG=1: print the repeat metric */
static double g_dupSadThr = 0.0;  /* WUBU_DUP_SAD: extra similarity threshold */
static FILE *g_sadCsv;            /* WUBU_SAD_CSV=1 */

/*
 * WUBU_DUMP_AT=<seconds> dumps DUMP_N consecutive RAW card frames (YUY2, no scaling,
 * no TV pass, no compositor) once, that many seconds after the first frame. This is
 * the only way to see what the CARD actually delivered: a screen grab reads DWM's
 * composited copy, so it can never show a seam that our present path creates, nor
 * one the card baked in.
 */
#define DUMP_N 8
static uint8_t *g_dumpBufs[DUMP_N];
static int      g_dumpWanted, g_dumpNext, g_dumpArmed;
static double   g_dumpAt, g_dumpStart;   /* delay seconds, then first-frame stamp */
static unsigned long long g_prevCapHash = 0;
static int g_capDupArmed = 0;
static int g_winW = 1280, g_winH = 720;
static const int CAP_W = 1920, CAP_H = 1080;

/*
 * Display topology. The ONLY source of panel truth in this program.
 *
 * It is a separate module (wubu_panel.c) precisely because "what is the refresh
 * rate" was answered wrongly three different ways in one session, twice by
 * code that looked correct. Keeping the reader behind one opaque struct means
 * there is exactly one place where a rate can come from, and that place
 * documents the truncation limit it is subject to.
 */
static wubu_panel *g_panel = NULL;

/*
 * The panel we are actually presenting to, re-resolved at F-time.
 *
 * The user's instruction was explicit: "when I press F it's on the monitor I
 * want it, can detect then too." Detecting at STARTUP is what failed -- the
 * window had not been placed, so the monitor lookup returned a neighbour. So the
 * target is re-measured every time the window moves, against the display under
 * the cursor, and the pacing authority is re-locked to the number we just read.
 */
static char    g_targetDev[64] = {0};   /* ASCII: \\.\DISPLAYnn, see wubu_panel.h */
static double  g_targetHz = 0.0;
/* True fractional panel rate from QueryDisplayConfig (e.g. 59.936, not 59).
   0.0 == not yet resolved. Distinct from g_targetHz, which is the truncated
   integer field and is retained only as a reported fallback. */
static double  g_panelHzTrue = 0.0;
static unsigned g_syncInterval = 0;   /* 0 == no even integer cadence exists */

/* The monitor we last locked the cadence to. 0 = not yet locked. The main loop
   compares this against MonitorFromWindow() and re-locks on a change, because a
   plain window drag moves the window to a different display without going
   through F (which re-locks explicitly). */
static HMONITOR g_lockedMon = NULL;

/* Defined with the window code far below; needed by the main loop's first pass. */
static void relock_target_panel(BOOL useCursor);

/* Triple-buffered YUY2 frame pool */
static uint8_t *g_bufs[3];
static volatile LONG g_wrIdx, g_rdIdx, g_frIdx;
static HANDLE g_frameEvent;
static IMFSourceReader *g_reader;

/* BT.709 coefficients (<<10 fixed point) */
#define RV 1613
#define GU -192
#define GV -480
#define BU 1901

static const float g_verts[] = {
    -1, 1, 0, 0,  1, 1, 1, 0,  -1,-1, 0, 1,  1,-1, 1, 1
};

/* Passthrough VS */
static const char *g_vsSrc =
    "struct VIN{float2 p:POSITION;float2 u:TEXCOORD;};"
    "struct VOUT{float4 p:SV_POSITION;float2 u:TEXCOORD;};"
    "VOUT main(VIN i){VOUT o;o.p=float4(i.p,0,1);o.u=i.u;return o;}";

/*
 * TWO-PASS SCALING — the correct architecture for speed AND quality.
 *
 * MEASURED FAILURE OF THE ONE-PASS VERSION:
 *   Doing bilinear 4:2:2 resampling in the final pass needs 5 texture Load()
 *   calls per OUTPUT pixel. At 3440x1440 that is ~24.8M texel fetches every
 *   frame, on a GPU already ~99% busy with the game. Measured result: render
 *   rate collapsed to 47.3 fps while capture stayed at 59.3, dropping 163
 *   frames in 13.5s. Beautiful, and too expensive to run in real time.
 *
 * THE FIX:
 *   Pass 1 converts YUY2 -> BGRA ONCE, at the source's own 1920x1080, using
 *   the single-tap shader that was already proven correct by parity test
 *   (cos 0.99999). 2.07M pixels, 1 texel fetch each.
 *   Pass 2 is a plain hardware-bilinear blit from that 1920x1080 BGRA texture
 *   up to the window. 4.95M pixels, ONE sampler tap each, and because the
 *   source is now real RGB the sampler may filter all four components freely
 *   — so we get TRUE 4-tap bilinear on every channel instead of the
 *   luma-only approximation, at a fraction of the fetch cost.
 *
 *   Total texture work: ~7M ops instead of ~24.8M, and the image is sharper.
 */
/*
 * LIMITED -> FULL RANGE WITH BT.709 LIMITED COEFFICIENTS. THIS WAS THE
 * WASHED-OUT PICTURE.
 *
 * Measured on a captured frame of this window (ffmpeg signalstats: YMIN=16,
 * YMAX=235) -- exactly the legal limited-range bounds, which proves the card's
 * 16..235 codes were being written straight into a full-range backbuffer. On a
 * PC monitor that shows as black lifted to 6.3 % grey and white crushed to 92 %,
 * a grey veil over everything. The saturation was wrong by the same factor,
 * because the old constants (1.57520 / 0.18750 / 0.46875 / 1.85645) are the
 * FULL-range BT.709 ones.
 *
 * The card delivers YUY2, TV/limited range, bt709 (ffmpeg device probe:
 * "yuyv422 ... tv, bt470bg/bt709"). So luma is offset by 16/255 and scaled by
 * 255/219 = 1.1643836, then the limited-range BT.709 matrix applies:
 *   R = 1.164(Y-16) + 1.793(Cr-128)
 *   G = 1.164(Y-16) - 0.213(Cb-128) - 0.533(Cr-128)
 *   B = 1.164(Y-16) + 2.112(Cb-128)
 * Headroom above 235 (consoles do use it) is only clamped at the end.
 */
static const char *g_srcPsYuy2 =
    /*
     * Pass 1: raw YUY2 texel -> BGRA at native 1920x1080.
     *
     * CHROMA INTERPOLATION. 4:2:2 stores one U/V pair per TWO luma samples, so the
     * naive decode (px >> 1 and reuse the same chroma for both pixels, which is what
     * this did) puts a hard colour step at every 2-pixel boundary. That is the
     * documented behaviour of 4:2:2: "naive decoding produces hard chroma steps at
     * 2-pixel boundaries" (Unreal's EChromaInterpolation), and it shows up as colour
     * fringing / harsh edges on saturated, high-contrast detail -- the "crispiness".
     *
     * The standard fix is a 50/50 blend toward the NEXT chroma pair for the odd pixel
     * of each pair, which is exactly what Unreal's Enabled_ mode does. Luma is
     * untouched, so sharpness is preserved; only colour is smoothed where the source
     * genuinely had no colour resolution.
     *
     * NOTE: the original single-tap version was verified against a CPU reference.
     * The luma path and the colour matrix are unchanged; only the odd-pixel chroma
     * differs, by design.
     */
    "Texture2D tex:register(t0);"
    "float4 main(float4 pos:SV_POSITION, float2 uv:TEXCOORD):SV_TARGET{\n"
    "  int px = min(1919, (int)(uv.x * 1920.0));\n"
    "  int py = min(1079, (int)(uv.y * 1080.0));\n"
    "  int cx = px >> 1;\n"
    "  float4 t0 = tex.Load(int3(cx, py, 0));\n"
    "  float U = t0.g - 0.501961;\n"
    "  float V = t0.a - 0.501961;\n"
    "  if ((px & 1) != 0) {\n"
    "    float4 t1 = tex.Load(int3(min(cx + 1, 959), py, 0));\n"
    "    U = 0.5 * (t0.g + t1.g) - 0.501961;\n"
    "    V = 0.5 * (t0.a + t1.a) - 0.501961;\n"
    "  }\n"
    "  float Y = ((px & 1) == 0) ? t0.r : t0.b;\n"
    "  float R = (Y - 0.0627451) * 1.1643836 + 1.792741 * V;\n"
    "  float G = (Y - 0.0627451) * 1.1643836 - 0.213249 * U - 0.532909 * V;\n"
    "  float B = (Y - 0.0627451) * 1.1643836 + 2.112402 * U;\n"
    "  return float4(saturate(R), saturate(G), saturate(B), 1.0);\n"
    "}";

/* Pass 2: hardware-bilinear BGRA upscale to the window. One sampler tap. */
static const char *g_srcPsScale =
    "Texture2D tex:register(t0);"
    "SamplerState samp:register(s0);"
    "float4 main(float4 pos:SV_POSITION, float2 uv:TEXCOORD):SV_TARGET{\n"
    "  return tex.Sample(samp, uv);\n"
    "}";

static HRESULT InitD3D11(void) {
    HRESULT hr;
    ID3DBlob *vsB, *psB1, *psB2;
    hr = D3DCompile(g_vsSrc, strlen(g_vsSrc), 0, 0, 0, "main", "vs_4_0", 0, 0, &vsB, 0);
    if (FAILED(hr)) { fprintf(stderr, "VS compile: 0x%08X\n", hr); return hr; }
    hr = D3DCompile(g_srcPsYuy2, strlen(g_srcPsYuy2), 0, 0, 0, "main", "ps_4_0", 0, 0, &psB1, 0);
    if (FAILED(hr)) { fprintf(stderr, "PS1 compile: 0x%08X\n", hr); return hr; }
    hr = D3DCompile(g_srcPsScale, strlen(g_srcPsScale), 0, 0, 0, "main", "ps_4_0", 0, 0, &psB2, 0);
    if (FAILED(hr)) { fprintf(stderr, "PS2 compile: 0x%08X\n", hr); return hr; }

    D3D_FEATURE_LEVEL fl;
    hr = D3D11CreateDevice(0, D3D_DRIVER_TYPE_HARDWARE, 0,
        D3D11_CREATE_DEVICE_BGRA_SUPPORT, 0, 0, D3D11_SDK_VERSION,
        &g_dev, &fl, &g_ctx);
    if (FAILED(hr)) return hr;

    IDXGIDevice1 *dd = NULL;
    ID3D11Device_QueryInterface(g_dev, &IID_IDXGIDevice1, (void**)&dd);
    if (dd) {
        /*
         * MAXIMUM FRAME LATENCY: 1 by default, overridable via WUBU_LATENCY.
         *
         * This was hardcoded to 1. That is the minimum the API allows, and it
         * tells DXGI the CPU may never be more than ONE frame ahead of the
         * display. Combined with BufferCount=2 that is a very shallow queue: the
         * moment the GPU or the compositor is even slightly behind, there is no
         * slack to absorb it, so Present() itself blocks. That is consistent
         * with everything measured so far:
         *
         *   - our own work is 3.12 ms max against a 16.67 ms budget (19%), so we
         *     are not the thing taking the time;
         *   - yet present-to-present stretches to 38 ms with 100% presents:retires
         *     paired, i.e. no kernel drops -- time is spent WAITING, not lost;
         *   - a control app on the same box at the same rate shows sd 0.877 ms.
         *
         * Raising the latency gives the queue room to absorb jitter instead of
         * pushing the wait back into the Present call. The cost is up to N-1
         * extra frames of input latency, which for a preview is the right
         * trade against visible stutter -- but that is a judgement call, so it
         * is a runtime knob rather than a silent change.
         *
         * TESTED AND FALSIFIED 2026-10-02. Do not raise this.
         *
         * The docs are right that the default is 3 and that video playback
         * benefits from more. Applying that guidance here made things WORSE,
         * badly and reproducibly. Six 40 s trials per setting:
         *
         *   latency 1 (v45): dips/min 1.5-3.0, sd 0.615-0.923, worst gap 49.9 ms
         *   latency 4 (v46): dips/min 1.5-4.5 on trials 1-4, then 926.6 and
         *                      993.2 dips/min on trials 5-6, sd 68.9/72.7,
         *                      worst gap 3000.8 ms
         *
         * So the deeper queue does not absorb jitter here, it ACCUMULATES it:
         * with 4 frames in flight, frames are queued behind work that has not
         * been retired and the backlog runs away (3000 ms == three whole
         * refreshes of stall). The "queue more for video" guidance assumes the
         * consumer never falls behind; ours does, briefly.
         *
         * Latency 1 remains the measured-best setting. WUBU_LATENCY still
         * overrides so the experiment stays reproducible.
         */
        {
            const char *lz = getenv("WUBU_LATENCY");
            UINT lat = (lz && atoi(lz) >= 1) ? (UINT)atoi(lz) : 1;
            HRESULT hl = IDXGIDevice1_SetMaximumFrameLatency(dd, lat);
            if (g_verbose)
                fprintf(stderr, "dxgi: SetMaximumFrameLatency(%u) -> 0x%08lX\n",
                        lat, (unsigned long)hl);
        }
    }

    IDXGIAdapter *ad;
    IDXGIDevice1_GetAdapter(dd, &ad);
    IDXGIFactory2 *f;
    IDXGIAdapter_GetParent(ad, &IID_IDXGIFactory2, (void**)&f);

    /*
     * LET DXGI DO THE UPSCALE — the cheapest correct path.
     *
     * MEASURED LADDER OF FAILURES on this box (GPU already ~99% busy with the
     * game, so every extra GPU op we add costs us real frames):
     *   v2  one-pass nearest  Load()  -> 60 fps, but BLOCKY (not crispy)
     *   v5  one-pass bilinear 5x Load  -> 47.3 fps, 163 frames dropped  (too slow)
     *   v6  two-pass convert+scale     -> 49.3 fps, 121 dropped, BLACK   (still slow)
     *
     * The fix is to do LESS work, not more. We create the swap chain at the
     * SOURCE resolution (1920x1080) and set DXGI_SCALING_STRETCH, so the
     * display pipeline performs the 1920->3440 stretch for us with no shader,
     * no second pass, and no extra render target at all. We then render a
     * single 1920x1080 pass with the one-tap YUY2->BGRA shader.
     *
     * That is 2.07M pixels and 1 texel fetch each — versus v6's ~7M texture
     * ops — a ~5x reduction against the original, and the upscale is done by
     * fixed-function hardware rather than by us.
     */
    DXGI_SWAP_CHAIN_DESC1 scd = {0};
    if (g_exclusive) {
        /* Exclusive: the back buffer IS the display mode, so it must be the
           panel's native resolution. DXGI_SCALING_STRETCH then has nothing to
           do and we do the 1920->panel upscale in our own pass-2 shader. */
        query_display_res(&g_bbW, &g_bbH);
        scd.Width = g_bbW; scd.Height = g_bbH;
        scd.Scaling = DXGI_SCALING_NONE;
    } else {
        scd.Width  = CAP_W; scd.Height = CAP_H;   /* SOURCE res, not window res */
    }
    scd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    scd.SampleDesc.Count = 1;
    scd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    /*
     * BufferCount: 2 by default, overridable at runtime for A/B.
     *
     * Microsoft guidance for flip-model swapchains generally favours 3 buffers,
     * because with 2 the queue can be full when we come to Present and the call
     * then blocks until the GPU has consumed the oldest frame. A blocked Present
     * is EXACTLY the shape of the symptom under investigation: work time is
     * only ~3 ms, yet present-to-present stretches to 38 ms, which means the time
     * is being spent inside Present waiting on the queue rather than in our code.
     *
     * So this is now settable to compare 2 vs 3 without editing and rebuilding.
     * WUBU_BUFCNT=3 ./WuBuCapture sets it to 3. Default stays 2.
     */
    {
        const char *bc = getenv("WUBU_BUFCNT");
        scd.BufferCount = (bc && atoi(bc) >= 2) ? (UINT)atoi(bc) : 2;
    }
    scd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    if (!g_exclusive) scd.Scaling = DXGI_SCALING_STRETCH;  /* HW scales to window */
    /*
     * scd.Flags = DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;
     *
     * TESTED 2026-10-01 and FALSIFIED: removing this flag made the hitches
     * substantially WORSE, not better.
     *
     *   v39  (ALLOW_TEARING set, BufferCount 2): sd 2.793, 37 dips >25ms, max 38.6
     *   v40  (flag removed,      BufferCount 2): sd 3.711, 96 dips >25ms, max 55.4
     *
     * The reasoning that motivated the removal was sound but the measurement
     * refutes the conclusion: ALLOW_TEARING is only REQUIRED for
     * Present(0, DXGI_PRESENT_ALLOW_TEARING), yet the runtime evidently uses the
     * flag to select a different, better-behaved scheduling path even when
     * Present uses a non-zero interval. Leaving it unset pushed the chain onto
     * the legacy path, which is worse.
     *
     * This is the second time on this project that a plausible-sounding theory
     * about the runtime was wrong and only measurement settled it. Keep the
     * flag.
     */
    scd.Flags = swapchain_flags();

    /*
     * WHY THE FRAME-LATENCY WAITABLE OBJECT IS BACK, AFTER BEING "REJECTED".
     *
     * The note below records a real measurement: with SyncInterval 0 +
     * ALLOW_TEARING, presents retire immediately, the object is permanently
     * signalled, and the loop free-ran at 3871 fps. That measurement is correct
     * and it is about TEAR MODE, where Present never blocks and therefore has
     * nothing to throttle.
     *
     * It says nothing about BLANK mode, which is now the default -- and blank
     * mode has exactly the pathology Microsoft describes:
     *
     *   "In many cases, the system will reach a stable equilibrium where the
     *    game is always waiting almost a full extra frame between the time it
     *    renders and the time it presents each frame."
     *                        -- Reduce latency with DXGI 1.3 swap chains
     *
     * Measured here, 15 s, 1080p60 source, HP ENVY 34 @ 59.936 Hz:
     *   age at draw 7.0 ms  ->  age at Present-return 23.4 ms
     * i.e. Present sat there for 16.4 ms, a full refresh, on every frame --
     * because the previous frame was still in the queue. That 16 ms is our
     * latency gap against OBS, in the one place we control it.
     *
     * The documented fix is to wait for the swap chain to say it can accept a
     * frame BEFORE rendering, so the frame we hand over is built from data as
     * fresh as possible and Present returns immediately.
     *
     * DOCUMENTED TRAP: this flag "can't be added or removed using ResizeBuffers.
     * DXGI returns an error code if this flag is set differently from when the
     * swap chain was created." ResizeSwapChain therefore passes the SAME flag
     * word -- see resize_flags() below. Getting this wrong makes every resize
     * fail silently into a stretched, wrongly-sized chain.
     */

    if (g_verbose) fprintf(stderr, "swapchain: BufferCount=%u tearing=%d effect=FLIP_DISCARD\n",
                           scd.BufferCount, (scd.Flags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING) ? 1 : 0);
    /*
     * VULKAN MODE DOES NOT CREATE A DXGI SWAPCHAIN.
     *
     * A Win32 window can carry exactly ONE swapchain, and that counts swapchains
     * from other APIs: "A window can only have one swapchain (counting even other
     * API's swapchains like OpenGL and DXGI)" -- Khronos/StackOverflow, and measured
     * here as VK_ERROR_NATIVE_WINDOW_IN_USE_KHR from vkCreateSwapchainKHR. With the
     * DXGI chain present, Vulkan could only ever get IMMEDIATE (tearing); the moment
     * this chain is not created, FIFO is accepted and the presenter can be
     * vsync-locked, which is what removes the tear.
     *
     * Everything the D3D11 renderer needs from the chain is initialised in the
     * skipped block, so g_bbW/g_bbH are set from the client rect here instead --
     * the Vulkan path only uses them as the size to hand back to vk.
     */
    if (g_vk) {
        RECT rc;
        GetClientRect(g_hwnd, &rc);
        g_bbW = (UINT)(rc.right - rc.left);
        g_bbH = (UINT)(rc.bottom - rc.top);
        g_bbCount = 1;
        g_swap = NULL;
        if (g_verbose)
            fprintf(stderr, "vk mode: no DXGI swapchain (Vulkan owns the window) %ux%u\n", g_bbW, g_bbH);
        goto after_swapchain;
    }
    hr = IDXGIFactory2_CreateSwapChainForHwnd(f, (IUnknown*)g_dev, g_hwnd, &scd, 0, 0, &g_swap);
    if (FAILED(hr)) return hr;
    IDXGIFactory_MakeWindowAssociation(f, g_hwnd, DXGI_MWA_NO_ALT_ENTER);

    /*
     * FRAME-LATENCY WAITABLE OBJECT.
     *
     * Earlier note kept for its measurement, because it was true for the mode it
     * was taken in: on DISPLAY3 with SyncInterval 0 + ALLOW_TEARING the object is
     * permanently signalled and the loop free-ran at 3871 fps. That is TEAR mode,
     * where Present retires immediately and there is nothing to throttle.
     *
     * In BLANK mode (the default now) the same object is the documented cure for
     * "always waiting almost a full extra frame between render and present",
     * which this build MEASURED: age at draw 7.0 ms, age at Present-return
     * 23.4 ms -- 16.4 ms parked inside Present on every single frame.
     *
     * Note it is the PER-SWAPCHAIN latency that matters for a waitable chain, so
     * IDXGISwapChain2::SetMaximumFrameLatency is used here; the older
     * IDXGIDevice1::SetMaximumFrameLatency above does not apply to this chain.
     */
    {
        IDXGISwapChain2 *sc2 = 0;
        HRESULT hq = IDXGISwapChain1_QueryInterface(
                        g_swap, &IID_IDXGISwapChain2, (void**)&sc2);
        if (SUCCEEDED(hq) && sc2) {
            /*
             * QUEUE DEPTH IS AN EXPERIMENT, NOT A BELIEF.
             *
             * MS documents 1 as "the least possible latency" for a waitable
             * chain, on the assumption of a game that renders continuously and
             * wants Present not to park. This pipeline is NOT that: it renders
             * only when a capture frame arrives, so the waitable object gates the
             * draw on "previous frame retired", and MEASURED here that puts the
             * frame on screen almost exactly two refreshes after it was
             * delivered (age at draw 20.6 ms, Present-return 21.8 ms, 59.936 Hz).
             *
             * With one more slot the wait returns at once, the draw happens on
             * arrival, and the frame should latch on the NEXT blank instead of
             * the one after -- roughly one refresh less. WUBU_LAT selects the
             * depth; 0 means "no wait at all, let Present(1) block".
             */
            UINT lat = 0;   /* 0 = no wait object, Present(1) does the pacing */
            const char *e = getenv("WUBU_LAT");
            if (e) lat = (UINT)atoi(e);
            g_latMax = lat;
            HRESULT hs = (lat > 0) ? IDXGISwapChain2_SetMaximumFrameLatency(sc2, lat) : S_OK;
            if (lat > 0) g_latWait = IDXGISwapChain2_GetFrameLatencyWaitableObject(sc2);
            IDXGISwapChain2_Release(sc2);
            fprintf(stderr, "swapchain2: SetMaximumFrameLatency(%u) -> 0x%08lX  "
                            "waitable object %s\n",
                    lat, (unsigned long)hs,
                    (lat == 0) ? "disabled (Present blocks instead)"
                               : (g_latWait ? "acquired" : "NULL"));
        } else {
            fprintf(stderr, "swapchain2: QueryInterface failed 0x%08lX -- blank-paced "
                            "mode will present without the wait (extra frame of latency)\n",
                    (unsigned long)hq);
        }
    }

    /*
         * GetBuffer returns an HRESULT and only writes *ppv on success. Leaving the
         * out-param uninitialised and feeding it straight to CreateRenderTargetView
         * is exactly how exclusive mode segfaulted: a failed GetBuffer(1) left
         * `bb2` as stack garbage and the RTV creation dereferenced it. So we
         * initialise, check, and bail out cleanly instead.
         */
        ID3D11Texture2D *bb = 0;
        HRESULT hbb = IDXGISwapChain1_GetBuffer(g_swap, 0, &IID_ID3D11Texture2D, (void**)&bb);
        if (FAILED(hbb) || !bb) {
            fprintf(stderr, "GetBuffer(0) failed 0x%08lX\n", (unsigned long)hbb);
            return FAILED(hbb) ? hbb : E_FAIL;
        }
        hbb = ID3D11Device_CreateRenderTargetView(g_dev, (ID3D11Resource*)bb, 0, &g_rtv);
        ID3D11Texture2D_Release(bb);
        if (FAILED(hbb)) return hbb;

        if (g_exclusive) {
            /*
             * Ask DXGI how many back buffers it ACTUALLY gave us rather than
             * assuming the BufferCount we requested. We requested 2, but
             * GetBuffer(1) came back 0x887A0001 — this driver/driver-mode pair
             * handed us a single-buffer chain. Assuming 2 made us dereference an
             * unwritten buffer (the "half-black frame" failure mode), so we read
             * the real count and build exactly that many RTVs. g_bbCount then
             * bounds the index in RenderFrame.
             */
            DXGI_SWAP_CHAIN_DESC got;
            memset(&got, 0, sizeof got);
            HRESULT hd = IDXGISwapChain1_GetDesc(g_swap, &got);
            g_bbCount = (SUCCEEDED(hd) && got.BufferCount > 0) ? got.BufferCount : 1;
            if (g_bbCount > 2) g_bbCount = 2;
            fprintf(stderr, "[x] swapchain back buffers=%u (requested 2)\n", g_bbCount);

            ID3D11Texture2D *bb2 = 0;
            HRESULT hg = IDXGISwapChain1_GetBuffer(g_swap, 1, &IID_ID3D11Texture2D, (void**)&bb2);
            if (SUCCEEDED(hg) && bb2) {
                HRESULT hr2 = ID3D11Device_CreateRenderTargetView(g_dev,
                                    (ID3D11Resource*)bb2, 0, &g_bbRtv[1]);
                ID3D11Texture2D_Release(bb2);
                if (FAILED(hr2)) return hr2;
            } else {
                /* Single-buffer chain: every present reuses the same surface. */
                g_bbCount = 1;
            }
            g_bbRtv[0] = g_rtv;

        /* Leave the desktop: from here the swap chain drives the display.
                   Passing NULL for the mode change means "use the current mode", which
                   is what we want — the back buffer is already at panel resolution.
                   We deliberately do NOT pass DXGI_FULLSCREEN_EXCLUSIVE_OR_WINDOWED:
                   that flag silently downgrades to windowed on failure, and we need the
                   failure to be visible so we can report it instead of thinking we are
                   exclusive when DWM is still in the path. */
                HRESULT hfs = IDXGISwapChain_SetFullscreenState(g_swap, TRUE, 0);
        if (FAILED(hfs)) {
            fprintf(stderr, "SetFullscreenState failed 0x%08lX\n", (unsigned long)hfs);
            g_exclusive = 0;
        } else {
            fprintf(stderr, "exclusive fullscreen %ux%u\n", g_bbW, g_bbH);
        }
    }

    /*
     * BACK BUFFER RENDER TARGETS — FOR EVERY MODE, NOT JUST EXCLUSIVE.
     *
     * The old code built g_bbRtv[] only inside the exclusive branch. In the normal
     * windowed path g_bbRtv[] stayed all-NULL while the render code drew into
     * g_rtv, i.e. back buffer 0, on EVERY frame. With DXGI_SWAP_EFFECT_FLIP_DISCARD
     * and BufferCount 2 that is wrong: after Present, buffer 0 becomes the FRONT
     * buffer, so drawing into it again makes the driver wait for it to be released.
     * That is a per-frame stall inside the present path, and it is the mechanism
     * behind the old "resizing broke the picture" / half-black artefacts.
     *
     * So read the real buffer count and build one RTV per buffer, in all modes.
     */
    if (!g_exclusive) {
        DXGI_SWAP_CHAIN_DESC got;
        memset(&got, 0, sizeof got);
        UINT n = (SUCCEEDED(IDXGISwapChain1_GetDesc(g_swap, &got)) && got.BufferCount > 0)
                    ? got.BufferCount : 1;
        if (n > 2) n = 2;
        g_bbRtv[0] = g_rtv;                  /* buffer 0's RTV already exists */
        /* (no buffer 1: flip model renders index 0 only -- see the note below) */
        /*
         * In the FLIP MODELS the application always renders into buffer 0: DXGI owns
         * the rotation and GetBuffer(0) hands back whichever buffer is currently the
         * back buffer. GetBuffer(1) is NOT available on this driver
         * (0x887A0001 DXGI_ERROR_NOT_CURRENTLY_AVAILABLE), which the exclusive branch
         * also hit and worked around by falling back to a single buffer.
         *
         * So windowed mode deliberately uses ONE back-buffer RTV and g_bbCount = 1.
         * Rotating between two RTVs here was never correct -- the old code indexed
         * g_bbRtv[g_bbIndex % g_bbCount] with g_bbCount = 1 and an all-NULL array, so
         * every draw went through the NULL fallback. Stating the model plainly removes
         * that trap instead of leaving it to a fallback.
         */
        g_bbCount = 1;
        g_bbW = got.BufferDesc.Width  ? got.BufferDesc.Width  : (UINT)g_winW;
        g_bbH = got.BufferDesc.Height ? got.BufferDesc.Height : (UINT)g_winH;
        if (g_verbose)
            fprintf(stderr, "windowed: chain buffers=%u, flip model -> render index 0 only, "
                            "%ux%u\n", n, g_bbW, g_bbH);
    }
after_swapchain:
    ID3D11Device_CreateVertexShader(g_dev, ID3D10Blob_GetBufferPointer(vsB), ID3D10Blob_GetBufferSize(vsB), 0, &g_vs);
    ID3D11Device_CreatePixelShader(g_dev, ID3D10Blob_GetBufferPointer(psB1), ID3D10Blob_GetBufferSize(psB1), 0, &g_psYuy2);
    ID3D11Device_CreatePixelShader(g_dev, ID3D10Blob_GetBufferPointer(psB2), ID3D10Blob_GetBufferSize(psB2), 0, &g_psScale);

    D3D11_INPUT_ELEMENT_DESC ld[] = {
        {"POSITION",0,DXGI_FORMAT_R32G32_FLOAT,0,0,D3D11_INPUT_PER_VERTEX_DATA,0},
        {"TEXCOORD",0,DXGI_FORMAT_R32G32_FLOAT,0,8,D3D11_INPUT_PER_VERTEX_DATA,0},
    };
    ID3D11Device_CreateInputLayout(g_dev, ld, 2, ID3D10Blob_GetBufferPointer(vsB), ID3D10Blob_GetBufferSize(vsB), &g_il);

    D3D11_BUFFER_DESC bd = {sizeof(g_verts), D3D11_USAGE_IMMUTABLE, D3D11_BIND_VERTEX_BUFFER};
    D3D11_SUBRESOURCE_DATA sd = {g_verts};
    ID3D11Device_CreateBuffer(g_dev, &bd, &sd, &g_vb);

    /* Raw YUY2 texture: 2 pixels per texel, 4 bytes each -> width is CAP_W/2 */
    D3D11_TEXTURE2D_DESC td = {0};
    td.Width = CAP_W / 2;
    td.Height = CAP_H;
    td.MipLevels = 1; td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    ID3D11Device_CreateTexture2D(g_dev, &td, 0, &g_yuy2Tex);
    ID3D11Device_CreateShaderResourceView(g_dev, (ID3D11Resource*)g_yuy2Tex, 0, &g_yuy2Srv);

    D3D11_SAMPLER_DESC sam = {D3D11_FILTER_MIN_MAG_MIP_LINEAR,
        D3D11_TEXTURE_ADDRESS_CLAMP, D3D11_TEXTURE_ADDRESS_CLAMP};
    sam.MaxAnisotropy = 1;
    ID3D11Device_CreateSamplerState(g_dev, &sam, &g_samp);

    /* Pass-1 render target: BGRA at the source's own 1920x1080. Sampled by
       pass 2. This is what makes hardware bilinear legal on all 4 channels —
     * by the time the sampler runs, the pixels are real RGB, not subsampled
     * YUY2, so there is no chroma phase error to get wrong. */
    D3D11_TEXTURE2D_DESC sd2 = {0};
    sd2.Width = CAP_W;
    sd2.Height = CAP_H;
    sd2.MipLevels = 0; sd2.ArraySize = 1;   /* 0 = full chain, see GenerateMips */
    sd2.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    sd2.SampleDesc.Count = 1;
    sd2.Usage = D3D11_USAGE_DEFAULT;
    sd2.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
    sd2.MiscFlags = D3D11_RESOURCE_MISC_GENERATE_MIPS;
    ID3D11Device_CreateTexture2D(g_dev, &sd2, 0, &g_srcTex);
    ID3D11Device_CreateRenderTargetView(g_dev, (ID3D11Resource*)g_srcTex, 0, &g_srcRtv);
    ID3D11Device_CreateShaderResourceView(g_dev, (ID3D11Resource*)g_srcTex, 0, &g_srcSrv);

    ID3D10Blob_Release(vsB); ID3D10Blob_Release(psB1); ID3D10Blob_Release(psB2);
    IDXGIFactory2_Release(f); IDXGIAdapter_Release(ad); IDXGIDevice1_Release(dd);
    return S_OK;
}

/*
 * FRAME REPEAT — the fix for 60 fps content on a 100 Hz panel.
 *
 * THE PROBLEM, measured: this panel runs 100 Hz (10.000 ms) while the source
 * is 60.00 fps (16.67 ms). The previous loop SKIPPED a present whenever no new
 * capture frame had arrived. With the source slower than the panel that is
 * backwards: we simply left grid slots empty, so presents landed at
 * alternating 16.7 ms / 13.3 ms. Measured jitter 4.7 ms with intervals
 * ranging 9.3-20.7 ms — a perfectly paced 100 Hz stream that looks like 45 fps
 * with random hitching. This is precisely the "measures 60, feels 30-45"
 * report.
 *
 * THE FIX: present on EVERY panel slot, repeating the most recent frame when
 * no new one has arrived. That is what a game does when its frame rate is
 * below the refresh rate. The display then samples a perfectly even 10.000 ms
 * cadence, the eye sees no judder at all, and we never spend GPU re-uploading
 * an unchanged texture. Latency is unchanged: we always present the newest
 * frame that exists.
 *
 * We also do not do this when the source is FASTER than the panel (e.g. 120
 * fps on 60 Hz) — there we must drop, or the present queue grows without
 * bound. The decision is made once, from the two measured rates.
 */
static int g_repeat = 1;   /* panel faster than source -> repeat, don't skip */

/*
 * EXCLUSIVE FULLSCREEN — bypasses DWM entirely.
 *
 * WHY: DXGI refused to report frame statistics on our window:
 *     GetFrameStatistics -> 0x887A0001 (DXGI_ERROR_NOT_CURRENTLY_AVAILABLE)
 * That is not a bug in our probe; that error is what a COMPOSITED window
 * returns, because the frame never goes to the panel directly — DWM owns it.
 * So we were flying blind: every "smoothness" number we had was measured
 * before the compositor, i.e. on the one part of the chain we control, while
 * the judder lives after it.
 *
 * In exclusive mode the swap chain IS the display mode. DWM is out of the
 * path, GetFrameStatistics starts working, and we can finally measure the
 * real scanout instead of guessing at it.
 */
/* Native resolution of the monitor the window is on, for exclusive mode. */
static void query_display_res(UINT *w, UINT *h) {
    *w = CAP_W; *h = CAP_H;
    HMONITOR mon = MonitorFromWindow(g_hwnd, MONITOR_DEFAULTTONEAREST);
    MONITORINFOEXW mi; memset(&mi, 0, sizeof mi); mi.cbSize = sizeof mi;
    if (!mon || !GetMonitorInfoW(mon, (MONITORINFO *)&mi)) return;
    DEVMODEW dm; memset(&dm, 0, sizeof dm); dm.dmSize = sizeof dm;
    if (!EnumDisplaySettingsW(mi.szDevice, ENUM_CURRENT_SETTINGS, &dm)) return;
    if (dm.dmPelsWidth > 0 && dm.dmPelsHeight > 0) { *w = dm.dmPelsWidth; *h = dm.dmPelsHeight; }
}

/*
 * srcTimeMsMs is the capture arrival stamp. RenderFrame passes it down so the
 * presenter can measure the true source interval instead of the gap between its
 * own (deliberately blocking, refresh-spaced) calls.
 */
static void RenderFrame(uint8_t *yuy2, double srcTimeMsMs) {
    /*
     * The presenter thread gets the same treatment as the capture thread: "Games" is
     * MMCSS's low-latency class, and it keeps this thread on a core instead of letting
     * it be preempted mid-present (which shows up as a 2-refresh hold, not as a drop).
     */
    {
        static int mmOnce = 0;
        if (!mmOnce) {
            mmOnce = 1;
            DWORD mi = 0;
            HANDLE mh = AvSetMmThreadCharacteristicsA("Playback", &mi);
            if (!mh) mh = AvSetMmThreadCharacteristicsA("Games", &mi);
            fprintf(stderr, "mmcss: presenter thread %s\n",
                    mh ? "registered (Playback)" : "NOT registered");
        }
    }
    /*
     * VULKAN PATH. Uploads, decodes and PRESENTS in one call, so the D3D11
     * present site below must be skipped (it is guarded on g_vkctx).
     * Created lazily: the window handle is valid by the time the first frame
     * arrives, and a failure here falls back to D3D11 instead of leaving a
     * black window.
     */
    if (g_vk) {
        if (!g_vkctx) {
            char ve[256] = {0};
            /*
             * --gen: give every panel refresh its own frame. The rate and the present
             * mode must be known BEFORE the swapchain exists: this HWND refuses a
             * replacement swapchain while DXGI still owns the window (measured --
             * VK_ERROR_NATIVE_WINDOW_IN_USE_KHR), so reconfigure-by-rebuild is not
             * available and the intent goes over in the environment.
             */
            if (g_gen) {
                wubu_panel_display pd;
                double hz = wubu_panel_resolve(g_panel, g_hwnd, FALSE, &pd);
                if (hz > 1.0) {
                    char ev[64];
                    snprintf(ev, sizeof(ev), "WUBU_GEN_HZ=%.6f", hz);
                    _putenv(ev);
                    fprintf(stderr, "gen: panel %.3f Hz -> generating one frame per refresh\n", hz);
                } else {
                    fprintf(stderr, "gen: no panel rate resolved, staying at 1:1\n");
                }
            }
            g_vkctx = wubu_vk_create((void *)g_hwnd, CAP_W, CAP_H, g_fitMode, ve, (int)sizeof(ve));
            /*
             * The presenter paces on the panel's TRUE period. Nominal 16.6667 ms is
             * 0.1% fast of this panel's 16.6845 ms, and 0.1% of 60 fps is a stutter
             * every ~16 s even before the card's own 61.1 Hz median is considered.
             */
            if (g_vkctx) {
                double ph = (g_panelHzTrue > 1.0) ? (1000.0 / g_panelHzTrue) : 0.0;
                if (ph > 0.0) wubu_vk_set_panel_ms(g_vkctx, ph);
                else fprintf(stderr, "vk: no true panel rate; presenter will not pace\n");
            }
            if (!g_vkctx) { fprintf(stderr, "vk: create failed: %s -- staying on D3D11\n", ve); g_vk = 0; }
            else {
                if (g_gen && wubu_vk_get_gen(g_vkctx)) g_vk_gen = 1;
                printf("vk: %s\n", wubu_vk_note(g_vkctx));
                wubu_vk_set_demo(g_vkctx, g_demo);
                /* too late for --gen here: the swapchain already exists in the mode it
                   was created with. The rate is handed over before create instead. */
                (void)0;
            }
        }
        if (g_vkctx) {
            double pms = 0.0;
            int vrc = wubu_vk_frame(g_vkctx, yuy2, (int)(CAP_W * 2), g_fitMode, &pms, srcTimeMsMs);
            if (vrc == 1) wubu_vk_resize(g_vkctx, (int)g_bbW, (int)g_bbH);
            else if (vrc == 2) { fprintf(stderr, "vk: frame failed, falling back to D3D11\n"); wubu_vk_destroy(g_vkctx); g_vkctx = NULL; g_vk = 0; }
            return;
        }
    }
    /*
     * Raw YUY2 -> GPU. ONE UpdateSubresource, zero per-pixel math, zero Map.
     *
     * The pixel shader does all BT.709 conversion on the GPU.
     *
     * ── WHY THIS IS NOT A Map + 1080-row memcpy LOOP ──────────────────────
     * It used to be exactly that:
     *
     *     Map(g_yuy2Tex, D3D11_MAP_WRITE_DISCARD, ...)      <- 4 MB
     *     for (y = 0; y < 1080; y++) memcpy(dst + y*RowPitch, src + y*stride, 3840);
     *     Unmap(...)
     *
     * with the texture created D3D11_USAGE_DYNAMIC / CPU_ACCESS_WRITE. That
     * shape is the classic source of a periodic hitch, and it is measurably
     * ours rather than upstream: the app's own telemetry showed 41 present
     * dips >25 ms in 60 s while the CAPTURE intervals arriving over the same
     * window were steady (pearson r = 0.05, and 0 of 41 dips had a capture dip
     * within 3 frames). Upstream was exonerated; the stall was in here.
     *
     * Three separate costs, all of them per frame:
     *   1. Map(WRITE_DISCARD) on a 4 MB dynamic texture is not free -- the
     *      driver hands back a new allocation and must serialise against the
     *      GPU still reading the previous one. That wait is the long pole and
     *      it is unbounded, which is exactly what a 25-50 ms dip looks like.
     *   2. WRITE_DISCARD also forces the driver to rename the allocation, so
     *      the texture's memory is never the memory the GPU warmed.
     *   3. 1080 separate 3840-byte memcpys instead of one 4 MB copy: ~5x the
     *      call overhead for byte-identical output.
     *
     * The fix is not a faster loop, it is deleting the loop. The source stride
     * is CAP_W*2 == 3840 and the destination RowPitch for a (CAP_W/2)-wide
     * R8G8R8A8 texture is (CAP_W/2)*4 == CAP_W*2 == 3840. THEY ARE ALREADY
     * EQUAL -- which is why the old loop was copying row for row with no
     * padding to skip. When the strides match, UpdateSubresource does the
     * whole subresource in one driver-optimised upload, straight from the
     * capture buffer we already have in system memory, with no intermediate
     * mapped allocation and no rename.
     *
     * D3D11_USAGE_DEFAULT (not DYNAMIC) is the correct usage for a texture
     * written exclusively by UpdateSubresource; pairing DEFAULT with
     * CPU_ACCESS_WRITE is invalid and CreateTexture2D would fail.
     */
    D3D11_BOX box = {0, 0, 0, (UINT)(CAP_W / 2), (UINT)CAP_H, 1};
    double tUp0 = qpc_now();
    ID3D11DeviceContext_UpdateSubresource(g_ctx, (ID3D11Resource*)g_yuy2Tex,
                                          0, &box, yuy2,
                                          (UINT)(CAP_W * 2),   /* srcRowPitch */
                                          (UINT)(CAP_W * 2));  /* srcDepthPitch */
    /*
     * TIME THE UPLOAD, DO NOT ASSUME IT.
     *
     * UpdateSubresource on a D3D11_USAGE_DEFAULT texture is documented as the
     * right call for DEFAULT resources, and every "how to stream a video frame"
     * answer says so. But Default means the resource lives in GPU memory, so a
     * CPU-side update is a driver-mediated copy INTO memory the GPU may still be
     * reading from the previous frame's draw. The runtime has to make that safe,
     * and the safe thing costs whatever the previous frame has left to run.
     *
     * The measured symptom that points here: work p95 9.12 ms and max 16.62 ms
     * against a 16.68 ms refresh budget, i.e. the work sometimes eats an entire
     * refresh and the frame cannot be latched -- which DXGI then reports as a
     * hold or a drop (53 holds and 32 drops in 15 s on the HP panel).
     *
     * So this number is recorded per frame: g_upT (the upload) is separated from
     * g_drT (the draw) so the fix targets whichever one is actually slow.
     */
    double tUp1 = qpc_now();
    {
        LONG k = (InterlockedIncrement(&g_upN) - 1) & (LAT_N - 1);
        g_upT[k] = (tUp1 - tUp0) * 1000.0;
    }

    /*
     * NO ClearRenderTargetView HERE. It used to run every frame, before the draw.
     *
     * It is provably dead work: the draw is a 4-vertex TRIANGLESTRIP whose
     * positions span the whole 1920x1080 viewport, and the pixel shader always
     * writes every pixel it is given (YUY2 -> BGRA, no discard, no blending, no
     * depth test). So every pixel of g_rtv is overwritten by the very next call.
     * Clearing first is a full-screen 2.07 Mpixel RTV write that can never be
     * observed.
     *
     * It is not free: on a tiled GPU a clear is often the thing that forces the
     * previous frame's tile memory to resolve, and on a discrete card it is a
     * full 8 MB of write bandwidth per frame competing with the 4 MB texture
     * upload we JUST did. Both are on the same critical path as Present().
     *
     * Every dip in the measured window landed on a frame where we rendered
     * (24 of 24), so this path is the one that has to get cheaper.
     *
     * Removed rather than made conditional: there is no mode in which this
     * clear is visible, and a conditional would only invite someone to re-enable
     * it believing it mattered.
     */
    ID3D11DeviceContext_IASetInputLayout(g_ctx, g_il);
    ID3D11DeviceContext_IASetPrimitiveTopology(g_ctx, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    UINT st=16, of=0;
    ID3D11DeviceContext_IASetVertexBuffers(g_ctx, 0, 1, &g_vb, &st, &of);
    ID3D11DeviceContext_VSSetShader(g_ctx, g_vs, 0, 0);

        if (!g_exclusive) {
        /*
         * SINGLE PASS, DRAWING AT THE BACK BUFFER'S OWN SIZE.
         *
         * This used to hardcode a 1920x1080 viewport and lean on
         * DXGI_SCALING_STRETCH to blow that buffer up to the window. That is what
         * kept the buffers at source resolution and forced the compositor into the
         * path (PresentMon: Composed: Flip, 368/368 frames, 13.5 ms present->display).
         *
         * Now the swap chain buffers are resized to MATCH the window/display
         * (ResizeSwapChain does a real ResizeBuffers), and the viewport is the
         * buffer size, so there is no scaling step at all and Independent Flip
         * becomes reachable.
         *
         * We also draw into the CURRENT back buffer, rotating with Present. Drawing
         * into buffer 0 every frame meant writing to the buffer that had just become
         * the front buffer, which stalls the driver inside Present.
         */
        ID3D11RenderTargetView *bdst = g_bbRtv[0];
        if (!bdst) bdst = g_rtv;
        /*
         * VIDEO FIT MODE — user's choice, not mine.
         *
         *   STRETCH (default, and what this app had before): the 16:9 source fills
         *   the whole 21:9 panel. MEASURED on this box: a known-circular HUD ring
         *   renders 64x48 px = 1.333 ratio, i.e. a 34% horizontal stretch. It is
         *   geometrically wrong but it fills an ultrawide with no black bars, and
         *   filling the panel is what this was always doing, so it stays the default.
         *
         *   FIT: uniform scale, letterbox/pillarbox the remainder in black. Correct
         *   geometry, but on a 21:9 panel that means ~440 px of black each side.
         *
         * Press A to cycle. Nothing is resampled differently between them -- both are
         * one textured quad; the only difference is the destination rect.
         */
        float bw = (float)(g_bbW ? g_bbW : CAP_W);
        float bh = (float)(g_bbH ? g_bbH : CAP_H);
        float fx = 0.0f, fy = 0.0f, fw = bw, fh = bh;

        if (g_fitMode) {
            float sx = bw / (float)CAP_W;
            float sy = bh / (float)CAP_H;
            float sc = (sx < sy) ? sx : sy;          /* uniform -> no distortion */
            fw = (float)CAP_W * sc;
            fh = (float)CAP_H * sc;
            fx = (bw - fw) * 0.5f;
            fy = (bh - fh) * 0.5f;
            float black[4] = {0, 0, 0, 1};
            ID3D11DeviceContext_ClearRenderTargetView(g_ctx, bdst, black);
        }

                /*
         * WINDOWED PATH: TWO PASSES, NOT ONE.
         *
         * This branch used to bind g_psYuy2 and draw it straight into the back buffer
         * at WINDOW resolution. That shader indexes the source with tex.Load(int3(cx,
         * py, 0)) -- an integer texel fetch -- so every output pixel took the NEAREST
         * source pixel and the bound sampler was irrelevant (Load ignores samplers).
         * Binding g_samp here therefore never bought bilinear filtering: the picture
         * was nearest-neighbour in both upscale and downscale, which is the aliasing
         * and shimmer on edges.
         *
         * Correct architecture, the same one the exclusive branch already used:
         *   pass 1  decode YUY2 -> BGRA once, at the source's own 1920x1080
         *   pass 2  one trilinear tap per output pixel, from the mip chain
         * 2.07M + 4.95M fetches instead of one integer fetch per output pixel, and
         * the downsample is filtered instead of point-sampled.
         */
        ID3D11DeviceContext_PSSetShader(g_ctx, g_psYuy2, 0, 0);
        ID3D11DeviceContext_PSSetShaderResources(g_ctx, 0, 1, &g_yuy2Srv);
        ID3D11DeviceContext_OMSetRenderTargets(g_ctx, 1, &g_srcRtv, 0);
        D3D11_VIEWPORT vp1 = {0, 0, (float)CAP_W, (float)CAP_H, 0, 1};
        ID3D11DeviceContext_RSSetViewports(g_ctx, 1, &vp1);
        ID3D11DeviceContext_Draw(g_ctx, 4, 0);
        /* GenerateMips requires the texture to be unbound as an output. */
        ID3D11DeviceContext_OMSetRenderTargets(g_ctx, 0, 0, 0);
        ID3D11DeviceContext_GenerateMips(g_ctx, g_srcSrv);
        ID3D11DeviceContext_PSSetShader(g_ctx, g_psScale, 0, 0);
        ID3D11DeviceContext_PSSetShaderResources(g_ctx, 0, 1, &g_srcSrv);
        ID3D11DeviceContext_PSSetSamplers(g_ctx, 0, 1, &g_samp);
        ID3D11DeviceContext_OMSetRenderTargets(g_ctx, 1, &bdst, 0);
        D3D11_VIEWPORT vp = {fx, fy, fw, fh, 0, 1};
        ID3D11DeviceContext_RSSetViewports(g_ctx, 1, &vp);
        ID3D11DeviceContext_Draw(g_ctx, 4, 0);
        } else {
        /*
         * EXCLUSIVE FULLSCREEN: two passes.
         *   pass 1  raw YUY2 -> BGRA at 1920x1080 into g_srcTex (source res)
         *   pass 2  g_srcTex -> back buffer at panel res, hardware bilinear
         *
         * Pass 2 is a plain 1-fetch-per-output-pixel textured blit — no chroma
         * math, nothing expensive — and it has to exist at all because in
         * exclusive mode the back buffer IS the display mode, so DXGI cannot do
         * the fixed-function stretch for us the way DXGI_SCALING_STRETCH does in
         * windowed mode.
         */
        ID3D11DeviceContext_PSSetShader(g_ctx, g_psYuy2, 0, 0);
        ID3D11DeviceContext_PSSetShaderResources(g_ctx, 0, 1, &g_yuy2Srv);
        ID3D11DeviceContext_OMSetRenderTargets(g_ctx, 1, &g_srcRtv, 0);
        D3D11_VIEWPORT vp1 = {0, 0, (float)CAP_W, (float)CAP_H, 0, 1};
        ID3D11DeviceContext_RSSetViewports(g_ctx, 1, &vp1);
        ID3D11DeviceContext_Draw(g_ctx, 4, 0);

        /* Which back buffer to draw into.
                 *
                 * IDXGISwapChain1::GetCurrentBackBufferIndex does not exist anywhere in
                 * this MinGW dxgi.h, so we cannot ask DXGI. For a FLIP_DISCARD chain
                 * with BufferCount==2 the back index is fully determined: it advances
                 * by one on every successful Present. g_bbIndex therefore tracks it
                 * exactly (seeded at 0), and we draw into the buffer that the NEXT
                 * Present will hand to the display — never the front one, which is
                 * what produced the "half-black" frames when this was guessed wrong. */
        /*
         * ALWAYS BUFFER 0 -- see "NO BACK-BUFFER ROTATION" at the Present site.
         * D3D11 flip chains rotate the physical surfaces behind GetBuffer(0), so
         * a hand-maintained index picks a surface DXGI is about to scan out.
         */
        ID3D11RenderTargetView *dst = g_bbRtv[0];
        /* The black clear belongs to the EXCLUSIVE branch only. It used to be
           declared once above and shared by both paths; when the redundant clear
           in the single-pass path was deleted, the declaration went with it and
           this line stopped compiling. Scope it to its only user.

           This one is also dead work by the same argument (full-viewport strip,
           opaque shader, no blending) but it is on the exclusive path, which is
           NOT the default and is not on the measured critical path -- so it
           stays. Do not "fix" it without re-measuring that path. */
        float c[4] = {0,0,0,1};
        ID3D11DeviceContext_ClearRenderTargetView(g_ctx, dst, c);
        ID3D11DeviceContext_PSSetShader(g_ctx, g_psScale, 0, 0);
        ID3D11DeviceContext_PSSetShaderResources(g_ctx, 0, 1, &g_srcSrv);
        ID3D11DeviceContext_PSSetSamplers(g_ctx, 0, 1, &g_samp);
        ID3D11DeviceContext_OMSetRenderTargets(g_ctx, 0, 0, 0);
        ID3D11DeviceContext_GenerateMips(g_ctx, g_srcSrv);
ID3D11DeviceContext_OMSetRenderTargets(g_ctx, 1, &dst, 0);
        D3D11_VIEWPORT vp2 = {0, 0, (float)g_bbW, (float)g_bbH, 0, 1};
        ID3D11DeviceContext_RSSetViewports(g_ctx, 1, &vp2);
        ID3D11DeviceContext_Draw(g_ctx, 4, 0);
        }

    /*
     * FRAME PACING — tear-free by construction, not by vsync.
     *
     * MEASURED: vsync (Present(1,0)) on this 59.94Hz panel was a REGRESSION —
     * it blocked the render loop, fps fell to ~39 and the window went black,
     * because Present(1,0) waits for the vertical blank and our frame arrival
     * is already ~16.7ms: every Present landed a hair late and the frame queue
     * stalled. The dup counters caught it (ren fell behind cap).
     *
     * The correct fix for tear-free 59.94 here is Present(0) with a NEWEST-frame
     * guarantee, not a vsync wait: we only ever present a genuinely new
     * captured frame (see the lastRi check in the main loop), so the frame we
     * show is always the freshest one the device produced, and because source
     * rate and panel rate are both ~60Hz the image changes once per refresh.
     * ALLOW_TEARING is required on the swap chain for this path to be honored.
          *
          * RenderFrame NO LONGER presents. Presentation is owned by the paced main
          * loop, which must present on every panel slot (including slots where the
          * source had nothing new). Presenting here as well would emit two frames
          * per slot and reintroduce the judder we just removed.
          */
          {
             /*
              * UPLOAD + DRAW, as the present thread experiences them. One number:
              * the drawing commands are submitted to the same immediate context, so
              * splitting them further would only measure our own function-call
              * overhead. The upload is measured separately above because that is the
              * one that can block on GPU work from the previous frame.
              */
             double tEnd = qpc_now();
             LONG k = (InterlockedIncrement(&g_drN) - 1) & (LAT_N - 1);
             g_drT[k] = (tEnd - tUp1) * 1000.0;
          }
          }

/*
 * ── FRAME PACING ─────────────────────────────────────────────────────────
 *
 * THE BUG THIS FIXES (measured: 60.4 fps average but perceived 30-45).
 *
 *   The source is 60.00 fps. This panel is 59.9355582 Hz. Those two numbers
 *   never coincide, so presenting one frame per captured sample eventually
 *   lands a frame after the refresh has already started. With flip-model
 *   Present(0, ALLOW_TEARING) the runtime then CANCELS the remaining screen
 *   time of the previous present and replaces it. The average stays 60, but
 *   some frames are shown for 16.6ms and others for 0ms — which the eye reads
 *   as judder, not smoothness. Research is explicit: "a strict 60 fps cap
 *   drifts against 59.94 Hz and produces a repeating hitch as frames
 *   desynchronize... cap to 59.94 to align cadence with the display."
 *
 *   Presenting on ARRIVAL cannot fix this, because arrival phase drifts
 *   against the panel phase.
 *
 * THE FIX: present on an ABSOLUTE CLOCK locked to the panel's real refresh
 * period. Every present lands at the same phase relative to vblank, so each
 * frame is displayed for exactly one refresh interval.
 *
 * MEASURED NUMBERS, not the 59.94 assumed for most of this project's history:
 * the panel runs 59936/1000 = 59.9360 Hz (16.6845 ms), read at runtime via
 * wubu_qdc (see src/probe_qdc.c). The source is 60.000. The beat between them
 * is 60.000 - 59.936 = 0.064 fps, i.e. one surplus source frame every ~15.6 s.
 * That beat is inherent: no pacer can make 60.000 and 59.936 an integer ratio.
 * It is also not what the hitches were -- see PRESTIGE_HANDOFF_v47.md.
 *
 * Implementation notes:
 *   - The panel's true fractional rate is read at runtime (wubu_qdc), so nothing
 *     here is hardcoded to a particular monitor.
 *   - CREATE_WAITABLE_TIMER_HIGH_RESOLUTION gives sub-millisecond scheduling,
 *     which is required at a ~16.7 ms period where the ~15.6 ms default timer
 *     granularity would be unusable.
 *   - Due times are absolute (n * period from t0) so error never accumulates.
 */
static HANDLE   g_presTimer = NULL;
static int g_periodLocked = 0;

/* Telemetry ring: one record per presented frame, exported to CSV so the
   timing suite can be analysed offline instead of guessed at from counters. */
static wubu_telem *g_telem = NULL;
static double g_telemT0 = 0.0;
static double g_lastPresT = 0.0;

/*
 * WARM-UP GATE.
 *
 * Measured: 8 of 10 recorded dips landed inside the first 4 seconds, which is
 * capture-device init, Media Foundation setup and shader compilation, not
 * gameplay. Those are real startup costs but they are not steady-state
 * behaviour, and leaving them in the ring makes every percentile and every dip
 * count describe a system that never actually ran.
 *
 * So: hold the clock still until the pipeline is genuinely live, then reset
 * every series and the ring in one go. Everything recorded after the gate is
 * steady state, and the numbers finally mean what they claim to mean.
 */
static volatile LONG g_warmupDone = 0;

static double g_lastAge = 0.0;
static long   g_csvEvery = 0;      /* export every N seconds; 0 = never */

/*
 * CSV WRITER THREAD.
 *
 * The export used to run inline on the render loop and it was the single worst
 * thing in the program: a synchronous ~600 KB file write every 10 s, which
 * showed up in the telemetry as frame dips at EXACTLY 10.000 s intervals. The
 * measurement apparatus was manufacturing the defect it was measuring.
 *
 * Now it runs here, below normal priority, and only touches the ring behind the
 * module's lock, so a stall in the filesystem can never reach the pacer.
 */
static DWORD WINAPI telemetry_writer(LPVOID unused) {
    (void)unused;
    /* Below normal: this thread must never compete with the pacer. */
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    HANDLE stop = CreateEventW(NULL, TRUE, FALSE, NULL);
    while (stop && WaitForSingleObject(stop, (DWORD)(g_csvEvery * 1000)) == WAIT_TIMEOUT) {
        wubu_telem_export_csv(g_telem, "wubu_telemetry.csv");
    }
    if (stop) CloseHandle(stop);
    return 0;
}
static double g_csvNext = 0.0;

/*
 * Present-deadline period. Starts at 0.0, meaning "NOT YET KNOWN".
 *
 * This used to be initialised to 16.6833 -- a hardcoded 59.94 Hz that was
 * overwritten on the first loop iteration but was READABLE before then. Any
 * early return between the two would have paced a 60 fps source against an
 * invented number. Zero is the honest unknown: wait_until_pres() and the pacer
 * both treat it as "no grid yet" and the first relock establishes the real one.
 */
static double g_presPeriodMs = 0.0;
static double   g_nextPres = 0.0;

static double qpc_now(void);   /* defined below, used by the pacer */

/*
 * Read the TRUE refresh period of the monitor our window is ON.
 *
 * ── THIS FUNCTION USED TO LIE, AND THE LIE COST A SESSION ────────────────
 * The old body had:
 *     #if defined(dmDisplayFrequencyFractional)   <-- ALWAYS FALSE
 *     ...
 *     return 16.6833;   // "sane 59.94 Hz fallback"
 *
 * dmDisplayFrequencyFractional is a STRUCT FIELD, not a macro, so
 * "#if defined(field)" can never be true. The fractional branch therefore never
 * compiled, EnumDisplaySettingsW was never even reached on that path, and the
 * program printed "59.940 Hz" for a whole session -- a hardcoded literal
 * dressed as a measurement. Worse, the 0.06 Hz of invented precision looked
 * authoritative, so every downstream decision trusted it.
 *
 * It is now IMPOSSIBLE for this function to invent a rate:
 *   - the real reader lives in wubu_panel.c, where the truncation limitation is
 *     documented and proven (see src/devfreq_diag.c);
 *   - failure returns 0.0, an explicit "unknown", and the caller refuses to pace
 *     rather than substituting a plausible number.
 */
static double query_refresh_ms(void) {
    wubu_panel_display d;
    double hz = wubu_panel_resolve(g_panel, g_hwnd, FALSE, &d);
    if (hz > 0.0 && g_verbose)
        fprintf(stderr, "panel: %s %ux%u @ %.0f Hz (integer field; may be truncated)\n",
                d.device_a, d.width, d.height, hz);
    return hz;   /* 0.0 == unknown. Never a fabricated 59.94. */
}

/*
 * PER-ITERATION WORK TIME.
 *
 * WHY THIS EXISTS
 * Present(g_swap, 1, 0) BLOCKS until the vertical blank. That makes the loop
 * self-clocking, and it also means a frame that overruns the budget does not
 * run late -- it MISSES the blank it was aiming at and Present then waits for
 * the NEXT one. A single overrun therefore costs a full extra refresh period
 * (2x ~= 33.4 ms) instead of the ~8 ms it actually overran by. That is the
 * difference between a hitch the user barely sees and one they absolutely see.
 *
 * So "are we over budget" is the question, and until now nothing measured it.
 * The telemetry recorded the OUTCOME (present interval) and blamed upstream for
 * it, which is why upstream looked suspicious for a whole session. The cost of
 * the work was never recorded at all.
 *
 * This is that number: upload + draw + state, i.e. everything we do between
 * returning from one Present and entering the next. If p99 of this approaches
 * 16.68 ms we are about to start missing blanks, and the fix is to make the
 * work cheaper -- not to touch the pacer.
 */
/* 512 == LAT_N, which is declared further down with the other telemetry rings.
   Spelled as a literal here only because this block sits above that #define;
   keep them equal. */
static double g_work[512];
static volatile LONG g_workN = 0;

/* Sleep until the next absolute present deadline. Returns 0 on timeout. */
/*
 * HYBRID PACER: sleep most of the way, then spin the last millisecond.
 *
 * THE BUG THIS FIXES (measured during gameplay):
 *     present interval p50 16.96ms but MIN 0.83ms and MAX 76.6ms
 *     9 intervals >1.5x median, stddev 3.37ms
 * A 0.83ms interval means we presented twice back-to-back: the previous
 * deadline was serviced late, the next one was already overdue, and we caught
 * up with no regard for the grid. That is the "massive lag" spike.
 *
 * WHY SLEEPING THE WHOLE PERIOD CAUSES IT:
 * A sleeping thread does not wake when it wants to — the scheduler only runs
 * it at the next tick, and it must then win the CPU back from whatever is
 * running. Voicemeeter (78k CPU-sec), Audiodg (23k) and NVIDIA Broadcast all
 * compete for exactly that. The high-resolution waitable timer also degrades
 * when asked to sleep longer than the system timer period: its own
 * documentation warns the precision drops, and that is why we saw multi-
 * millisecond and occasionally 70ms wake-ups.
 *
 * THE FIX (standard practice, cited by the Windows timer literature):
 * sleep with the high-resolution timer only down to ~1.2ms before the
 * deadline, then SPIN on QueryPerformanceCounter for the remainder. A running
 * thread cannot be descheduled, so the final approach is exact. The sleep
 * still yields the CPU for ~94% of the period, so this costs almost nothing.
 *
 * Deadlines stay ABSOLUTE (g_nextPres += period), so no drift accumulates and
 * a late wake-up cannot permanently shift the grid.
 */
/* Source format SPEC constants: the media type we explicitly request. */
#define WUBU_SRC_W   1920
#define WUBU_SRC_H   1080
#define WUBU_SRC_HZ  60.0

/* The revolver: every runtime constant lives in a detected chamber, not here. */
static wubu_rev *g_rev = NULL;
static int g_revLoaded = 0;

/*
 * Pacing authority. The panel is 59.936 Hz (59936/1000, real mode -- NOT
 * 60000/1001; see src/probe_qdc.c for the measurement) and the source is
 * 60.00 Hz, so these two 16.6x ms clocks beat against each other at
 * 60.00 - 59.936 = 0.064 fps. Pacing to the SOURCE therefore guarantees that
 * roughly once every 1/0.064 = 15.6 seconds the panel has nowhere to put a frame
 * and the previous frame is HELD for one refresh. A held frame reads to the eye
 * as a stutter, and no amount of clean Present cadence removes it.
 *
 *   --pace source (default)  present every source frame; expect a periodic hold
 *   --pace panel             present per panel refresh; drop surplus source
 *                            frames instead of ever holding one
 */
static int g_paceToPanel = 0;
static double    g_revSpinTailMs = 1.2;   /* mirrored from the cylinder        */
static unsigned  g_warmupTarget = 90;    /* resolved from the cylinder        */
static double    g_dipThresholdMs = 25.0;/* resolved from the cylinder        */

/* Negotiated media type, filled in during SetCurrentMediaType and read by the
   revolver loader. Globals (not statics) so the loader can see them without
   threading a parameter through the negotiation path. */
double    g_negotiatedFps = 0.0;

/*
 * MEASURED source frame interval, in ms. 0.0 == not yet measured.
 *
 * WHY THIS EXISTS -- this is the v20 regression, found by diffing behaviour.
 *
 * v20 (the build the user considers clean) logged, at runtime:
 *
 *     pacing locked to measured SOURCE 16.5970 ms (60.252 Hz)
 *
 * i.e. it MEASURED the interval frames were actually arriving at and retuned its grid
 * to that, discarding the nominal rate. The measured 16.5970 ms is ~0.5% SLOWER than
 * the panel's 16.6845 ms, so its grid always landed LATE relative to the blank, and a
 * late frame merely waits a little for the next blank -- it can never miss one. That
 * is why v20 holds a worst gap of 18.20 ms (under one extra refresh) with 0.0 dips/min.
 *
 * Every later build threw this away and paced to the nominal 60.000 forever. A nominal
 * 60.000 grid is nominally 16.6667 ms, ~0.1% FAST of the true panel period, and -- as
 * v54/v56 measured -- the sleep+spin pacer overshoots early anyway (16.195 / 16.335 ms
 * actual). Early is the direction that loses blanks.
 *
 * So: measure what the source REALLY delivers and pace to that. It is the only number
 * that accounts for capture-device clock skew and MF jitter, both of which are real
 * here (the capture path was measured delivering lumpy ~2 ms sd intervals).
 */
static double g_measuredSrcMs = 0.0;
unsigned  g_negotiatedW = 0, g_negotiatedH = 0;

/*
 * MMCSS registration for the pacing/present thread.
 *
 * The PS5 runs the game; THIS machine is only the preview. So unlike a local
 * game, boosting this thread cannot starve the thing the player is controlling
 * — it can only compete with the PC's own audio and streaming processes,
 * which is exactly what we want to beat.
 *
 * "Playback" is the correct MMCSS task for us, not "Games": the task profiles
 * describe a viewer who does not notice short glitches, which is precisely a
 * video preview renderer. Priority is requested as ABOVE_NORMAL within the
 * task rather than taking the High (23-26) band, which would run above almost
 * every normal thread on the box and can itself cause stutter in OBS.
 *
 * avrt is loaded dynamically so a missing DLL degrades to "no MMCSS" instead
 * of failing to start.
 */
static HANDLE g_mmcss = NULL;

static void enter_mmcss(void) {
    if (g_mmcss) return;
    typedef HANDLE (WINAPI *PFN)(LPCWSTR, LPDWORD);
    HMODULE avrt = LoadLibraryW(L"avrt.dll");
    if (!avrt) { if (g_verbose) fprintf(stderr, "mmcss: avrt.dll missing\n"); return; }
    PFN set = (PFN)GetProcAddress(avrt, "AvSetMmThreadCharacteristicsW");
    if (!set) { if (g_verbose) fprintf(stderr, "mmcss: entrypoint missing\n"); return; }
    DWORD idx = 0;
    g_mmcss = set(L"Playback", &idx);
    if (g_verbose)
        fprintf(stderr, "mmcss: Playback task=%lu handle=%p\n",
                (unsigned long)idx, (void *)g_mmcss);
}

static int wait_until_pres(void) {
    double now = qpc_now();
    double deadline = g_nextPres;
    /* A zero period means "grid not established yet". Advancing by zero would
       pin every deadline to the same instant and spin forever, so establish a
       provisional grid from the SOURCE rate instead -- which is the one cadence
       we know without asking a display. The first successful relock replaces it. */
    double period = (g_presPeriodMs > 0.0) ? g_presPeriodMs : 1000.0 / 60.0;
    g_nextPres += period / 1000.0;              /* absolute, no drift */

    double remain = deadline - now;
    if (remain <= 0.0) return 0;                /* already late: present now */

    double sleepS = remain - g_revSpinTailMs / 1000.0;
    if (sleepS > 0.0) {
        LARGE_INTEGER due;
        due.QuadPart = -(LONGLONG)(sleepS * 10000000.0);   /* 100ns units */
        SetWaitableTimer(g_presTimer, &due, 0, 0, 0, FALSE);
        /* Bounded wait: if we are descheduled past the deadline we must not
           block forever, so cap the sleep and fall into the spin. */
        DWORD ms = (DWORD)(sleepS * 1000.0) + 2;
        WaitForSingleObject(g_presTimer, ms);
    }

    /* Spin the tail. Deadline-relative, so an overslept sleep simply spins
       zero iterations and we present immediately. */
    for (;;) {
            /* Compare in seconds, so we do not depend on a QPC frequency symbol
               being declared before this function. */
            if (qpc_now() >= deadline) break;
            YieldProcessor();      /* pause hint: keeps us out of the scheduler's way */
        }
    return 0;
}
static LARGE_INTEGER g_qpcFreq;
static volatile LONG g_capFrames = 0;      /* samples pulled from the device */
static volatile LONG g_renFrames = 0;      /* frames we actually presented   */
static volatile LONG g_dupRenders = 0;     /* woke up, but index had not moved */
static double g_capLast = 0, g_renLast = 0;

/*
 * Upstream (capture-arrival) health, maintained by the CAPTURE thread.
 *
 * This used to be recomputed inside TickTitle() on the PRESENT thread, which
 * meant the deadline thread was doing O(n log n) work for a number that is
 * diagnostic only and that nobody looks at between title updates. Now the
 * capture thread refreshes it on its own cadence and the present thread only
 * reads three doubles.
 */
static double g_capJitAvg = 0, g_capJitSd = 0, g_capJitMax = 0;

/* Plain frame counter, incremented by the capture thread with no I/O attached,
   so the present thread can do the printing. See the note in CaptureThread. */
static volatile LONG g_capFrameCount = 0;

/* Rolling window of per-frame AGE: time from "sample pulled off the device"
   to "we are about to draw it". This is the number that actually corresponds
   to what the player perceives, and it is the only honest latency metric. */
   /* LAT_N lives near the top: RenderFrame needs it, and RenderFrame is above. */
   static double g_lat[LAT_N];
static volatile LONG g_latN = 0;
/*
 * FRAME AGE AT TWO POINTS, BECAUSE ONE NUMBER CANNOT ANSWER THE QUESTION.
 *
 *   g_lat  = age when the frame is handed to the GPU (capture stamp -> draw).
 *   g_latP = age when Present() RETURNS (capture stamp -> on its way to the
 *            panel). That is the number a viewer experiences, and the only one
 *            directly comparable with OBS or with the capture card's own
 *            passthrough (MS2131 stock firmware adds a measured ~41.6 ms).
 *
 * Reporting only the first hides everything the display path adds -- a blocked
 * Present, DWM composition, or a swap chain that never reached independent-flip
 * mode. Both are kept so "the app adds X ms" is never a guess.
 */
static double g_latP[LAT_N];
static volatile LONG g_latPN = 0;
static double g_lastAgeP = 0.0;
/*
 * CPU time inside the immediate context, split by stage. D3D11 submission is
 * deferred, so this is not GPU time -- it is the time the PRESENT THREAD spends
 * blocked in the driver, which is exactly what competes with the refresh
 * deadline. If UpdateSubresource blocks (Default resource still in use by the
 * previous draw) it shows up here and nowhere else.
 */
/* Declared near the top of the file; kept here only as the documentation of
   what they mean. The definitions live beside LAT_N so RenderFrame can use them. */
/* DXGI's own account of what the display pipeline did with each present. This
   is external evidence, not a counter we maintain: see src/wubu_sc.c. */
static wubu_sc *g_sc = NULL;
/* Timestamp of when each triple-buffer slot was filled by the capture thread,
   so the render thread can measure how old the frame it is drawing actually is. */
static double g_bufT[3];
static int    g_stampLog;   /* WUBU_STAMP_LOG=1 -> dump capture arrival stamps */
/* Raw (system clock at read) - (sample's own capture time), in ms, and its
   running min/max. The epoch may be offset; the SPREAD is what is real. */
static double g_bufMf[3];
static double g_mfMin = 1e18, g_mfMax = -1e18;
/* Interval between consecutive samples ARRIVING at the capture thread. If this
   is uneven the stall is upstream (capture card / USB); if it is steady while
   our present intervals are not, the stall is ours. This is the measurement
   that finally separates the two, which a single latency number never could. */
static double g_capIv[LAT_N];
static volatile LONG g_capIvN = 0;
static double lastCapT = 0.0;
static LARGE_INTEGER g_qpcFreq;

static double qpc_now(void) {
    LARGE_INTEGER t; QueryPerformanceCounter(&t);
    return (double)t.QuadPart / (double)g_qpcFreq.QuadPart;
}

/*
 * Refresh the upstream-jitter figures. Called from the capture thread roughly
 * once a second, where an O(n) pass costs nothing because that thread spends
 * ~98% of its life blocked in ReadSample anyway.
 *
 * Deliberately NOT called from the present thread. That separation is the whole
 * point: work that a deadline thread must not pay for belongs to a thread that
 * is not on the deadline.
 */
static void update_cap_jitter(void) {
    LONG cn = g_capIvN; if (cn > LAT_N) cn = LAT_N;
    if (cn <= 2) return;
    g_capJitAvg = wubu_stat_mean(g_capIv, cn);
    g_capJitSd  = wubu_stat_stddev(g_capIv, cn);
    g_capJitMax = wubu_stat_max(g_capIv, cn);
}

/*
 * DELETED: measured_source_period_ms() and its qsort.
 *
 * This used to qsort up to 512 arriving-sample intervals and then take the MEAN
 * of them -- an O(n log n) sort feeding a statistic that does not depend on
 * order at all, so the entire sort and its 4 KB stack scratch were computing a
 * value nobody read. Worse, the comment directly beneath the sort explained why
 * the MEDIAN is the wrong choice here, while the sort that would have produced a
 * median sat two lines above it.
 *
 * The pacing authority now comes from the revolver's source-rate chamber and the
 * panel from wubu_panel, so this function had no callers left. Deleting it is the
 * honest fix: there is no rate to measure any more that is not measured
 * somewhere that matters (the negotiated media type, and the display itself).
 */


/* Present-to-present intervals. Variance here IS the judder; average fps hides it. */
static double g_iv[LAT_N];
static volatile LONG g_ivN = 0;
static double lastPres = 0;

static void TickTitle(void) {
    static LONG prevN = 0;
    static LONG prevPres = 0;
    /*
     * THE fps COUNTER WAS COUNTING THE WRONG THING, AND IT MISLED A WHOLE
     * INVESTIGATION.
     *
     * It used to divide ELAPSED TIME BY g_renFrames -- the number of frames we
     * actually RENDERED. But the main loop iterates once per PANEL SLOT, and it
     * only renders when a new capture frame has arrived. Those are different
     * counts, so the quotient is not a frame rate at all.
     *
     * Measured contradiction, same run, same second:
     *     title bar  : 49.5 fps
     *     our own CSV: 59.85 Hz  (mean pres_iv 16.707 ms)
     *     kernel ETW : 59.9 display flips/s   (DxgKrnl id 215)
     * Two independent measurements agree on ~60. The title bar was the odd one
     * out, and it is the number a human reads to decide whether the app is
     * healthy. A wrong indicator is worse than no indicator.
     *
     * Fix: divide by the PRESENT count, which is the loop's own rate and the
     * thing actually being paced. Rendering is reported separately as
     * ren/dup, because "we drew 50 of 60 slots" is a real and useful fact about
     * a 60 fps source on a 59.94 Hz panel -- it just is not the frame rate.
     */
    LONG n = g_ivN;
    if (n - prevPres < 20) return;      /* ~3 updates/sec at 60fps */
    double now = qpc_now();
    double dts = now - g_renLast;
    g_renLast = now;
    double fps = dts > 0 ? (double)(n - prevPres) / dts : 0.0;
    prevPres = n;

    /*
     * ── THIS FUNCTION WAS A PERIODIC HITCH, AND IT WAS OURS ──────────────
     * It used to declare THREE 512-double arrays on the stack (12 KB) and run
     * THREE qsorts of up to 512 elements each -- on the PRESENT thread, every
     * 20 frames, i.e. three times a second. A sort that size is not free, and
     * 12 KB of fresh stack is first-touch page faults the first time through.
     *
     * That is a textbook manufactured dip: a bounded, repeating, on-thread cost
     * sitting between the pacer and Present(). The ETW trace shows the symptom
     * (periodic outliers); this was the cause.
     *
     * The fix is not "do it less often" -- that only moves the stall. The fix is
     * to remove the work from the thread that has a deadline:
     *   - the arrays become file-scope, allocated ONCE, so no per-call stack
     *     traffic and no first-touch faults;
     *   - the p95 is computed by a single selection pass instead of a full sort,
     *     which is O(n) and touches each element once;
     *   - the cap-jitter block, which is diagnostic-only and never shown to the
     *     user, is computed on the CAPTURE thread's own cadence via
     *     update_cap_jitter() instead of here.
     * The result is identical and the present thread does no O(n log n) work at
     * all.
     */

    /* Latency stats over the rolling window. */
        LONG cnt = g_latN; if (cnt > LAT_N) cnt = LAT_N;
        double lavg = 0, lp95 = 0;
        if (cnt > 0) {
            lavg  = wubu_stat_mean(g_lat, cnt);
            lp95  = wubu_stat_percentile(g_lat, cnt, 0.95);

        }

        /* Age at Present-return: draw age plus everything the display path
           charged us. The delta against `lat` is the upload+draw+blocked-Present
           cost, which is the part of the pipeline this code owns. */
        double pavg = 0, pp95 = 0;
        {
            LONG pc = g_latPN; if (pc > LAT_N) pc = LAT_N;
            if (pc > 0) {
                pavg = wubu_stat_mean(g_latP, pc);
                pp95 = wubu_stat_percentile(g_latP, pc, 0.95);
            }
        }

        /* Present-interval stats: the honest smoothness number. Low jitter == smooth. */
        LONG ic = g_ivN; if (ic > LAT_N) ic = LAT_N;
        double ijit = 0, imin = 0, imax = 0;
        if (ic > 2) {
            /* mean omitted: the cadence is locked to the target, so it carries no
               information the target itself does not. stdev/min/max do. */
            ijit = wubu_stat_stddev(g_iv, ic);
            imin = wubu_stat_min(g_iv, ic);
            imax = wubu_stat_max(g_iv, ic);
        }

        /* Upstream health is maintained by update_cap_jitter() on its own
           cadence -- see the note above. Read it, do not recompute it here. */
        double cavg = g_capJitAvg, cjit = g_capJitSd, cmax = g_capJitMax;

        /*
         * WORK TIME vs THE BUDGET. This is the number that predicts hitches.
         *
         * Present(SyncInterval=1) blocks until the vertical blank, so the loop
         * has exactly one refresh period (16.68 ms here) to finish everything
         * between one Present returning and the next being called. Work that
         * exceeds that does not merely run late -- it misses the blank, and the
         * present interval jumps to a full extra refresh (2x ~= 33.4 ms).
         *
         * So print work p95 and max against the period. When max approaches or
         * crosses the period, the hitches are arithmetic, not mysterious.
         */
        LONG wc = g_workN; if (wc > LAT_N) wc = LAT_N;
        double w95 = 0, wmax = 0;
        if (wc > 2) {
            w95  = wubu_stat_percentile(g_work, wc, 0.95);
            wmax = wubu_stat_max(g_work, wc);
        }

        /* Upload vs the rest of the frame, p95/max. See the note at the
           UpdateSubresource call: if the upload owns the budget, the upload is
           the bug. */
        double u95 = 0, umax = 0, d95 = 0, dmax = 0;
        {
            LONG uc = g_upN; if (uc > LAT_N) uc = LAT_N;
            if (uc > 2) {
                u95  = wubu_stat_percentile(g_upT, uc, 0.95);
                umax = wubu_stat_max(g_upT, uc);
            }
            LONG dc = g_drN; if (dc > LAT_N) dc = LAT_N;
            if (dc > 2) {
                d95  = wubu_stat_percentile(g_drT, dc, 0.95);
                dmax = wubu_stat_max(g_drT, dc);
            }
        }

        /* TRUE capture->present latency, from the driver's own stamp. n/a when
           the driver does not provide it -- never a fabricated zero. */
        double dmean = 0, dp95 = 0;
        {
            LONG dc = g_devPN; if (dc > LAT_N) dc = LAT_N;
            if (dc > 2) {
                dmean = wubu_stat_mean(g_devP, dc);
                dp95  = wubu_stat_percentile(g_devP, dc, 0.95);
            }
        }
        char devbuf[64];
        if (dmean > 0.0) snprintf(devbuf, sizeof devbuf, "cap2dis %.1f/%.1f", dmean, dp95);
        else             snprintf(devbuf, sizeof devbuf, "cap2dis n/a");
        /* MF queueing: (system time at our read) - (the sample's own capture
           time). The offset of the two epochs is unknown, so print min and the
           spread: min is the best case the driver ever gave us, spread is how
           much extra queueing it added on top at worst. */
        char mfq[56] = "mfq n/a";
        if (g_mfMax > -1e17)
            snprintf(mfq, sizeof mfq, "mfq %.1f+%.1f", g_mfMin, g_mfMax - g_mfMin);

        /*
         * WHAT THE CONTENT IS ACTUALLY DOING (Vulkan path only).
         *
         * The capture source reports its own frame rate, and a console drawing 30
         * fps inside a 60 Hz signal reports 60. This field is measured from the
         * pixels: cnet = real content rate, p = repeat period (2 means A A B B),
         * h = the learned rhythm made the call, d = max/mean 16x16 block diff.
         */
        char cnet[80] = "cnet n/a";
        if (g_vkctx) {
            wubu_vk_content ct;
            wubu_vk_content_get(g_vkctx, &ct);
            if (ct.contentHz > 0.0)
                snprintf(cnet, sizeof cnet, "cnet %.1fHz p%d%s d%.1f/%.1f",
                         ct.contentHz, ct.period, ct.held ? "h" : "",
                         ct.maxBlockDiff, ct.meanBlockDiff);
            else
                snprintf(cnet, sizeof cnet, "cnet . d%.1f/%.1f", ct.maxBlockDiff, ct.meanBlockDiff);
        }
        /*
         * PRESENTED frames per second -- what the PANEL receives.
         *
         * With frame generation this is the panel/source ratio times the source
         * rate (1.667x here), and quoting only the source rate is exactly how a
         * working generator looks like it does nothing. Measured over ~1 s.
         */
        {
            if (g_vkctx && wubu_vk_get_gen(g_vkctx)) {
                static ULONGLONG t0p; static unsigned long long p0;
                ULONGLONG nowp = GetTickCount64();
                unsigned long long pn = wubu_vk_presents(g_vkctx);
                if (!t0p) { t0p = nowp; p0 = pn; }
                else if (nowp > t0p + 900) {
                    double pf = (double)(pn - p0) * 1000.0 / (double)(nowp - t0p);
                    int l = (int)strlen(cnet);
                    snprintf(cnet + l, sizeof(cnet) - l, " pfps %.1f %s", pf, wubu_vk_present_mode(g_vkctx));
                    t0p = nowp; p0 = pn;
                }
            }
        }

        char buf[480];
        /* What DXGI says the display pipeline did (src/wubu_sc.c). */
        char scbuf[96];
        wubu_sc_note(g_sc, scbuf, sizeof scbuf);
        /*
         * NAME THE CLOCK. A bare "tgt 0.00ms" reads like a broken counter; it
         * actually means "no software pacer -- something else owns the timing".
         * Say which, because the two zero-period modes look nothing alike on
         * screen: one is tear-free and waits for a blank, the other tears.
         */
        char clock[40];
        if (g_presPeriodMs > 0.0)
            snprintf(clock, sizeof clock, "%s%.2fms",
                     g_paceToPanel ? "tgt(panel) " : "tgt(src) ", g_presPeriodMs);
        else
            snprintf(clock, sizeof clock, "%s", g_tear ? "tear/arrival"
                                                   : g_fast ? "fast/present0"
                                                            : "blank-paced");

        snprintf(buf, sizeof buf,
            "WuBuCapture  %.1f fps (ren %ld/dup %ld)  lat %.1f/%.1f -> %.1f/%.1f"
            "  pres %.2f/%.1f/%.1f  work %.1f/%.1f  up %.2f/%.2f dr %.2f/%.2f"
            "  cap %.2f/%.1f  capid %ld  %s  %s  %s  %s  %s",
            /* fps, rendered, duplicate-slots,
               age-at-draw mean/p95, age-at-Present-return mean/p95,
               pres stdev, pres min, pres max, work p95, work max,
               upload p95/max, draw p95/max,
               cap stdev, cap max, identical-capture-frames, clock,
               DXGI present statistics, driver-stamped capture->present */
            fps, (long)g_renFrames, (long)g_dupRenders,
            lavg, lp95, pavg, pp95, ijit, imin, imax, w95, wmax,
            u95, umax, d95, dmax, cjit, cmax,
            (long)g_capIdentical, clock, scbuf, devbuf, mfq, cnet);
        if (g_vkctx) {
            size_t L = strlen(buf);
            snprintf(buf + L, sizeof buf - L, "  [%s]", wubu_vk_present_short(g_vkctx));
        }
        SetWindowTextA(g_hwnd, buf);

        /*
         * The capture-frame heartbeat moved HERE from CaptureThread().
         * Console I/O belongs to whichever thread is not on a deadline. This one
         * is already inside its 20-frame budget doing a handful of O(n) passes,
         * and a blocked write is visible in the ETW trace rather than silently
         * starving the capture device.
         */
        if (g_verbose) {
            static LONG prevCap = 0;
            LONG c = g_capFrameCount;
            if (c - prevCap >= 600) {
                prevCap = c;
                fprintf(stderr, "capture: %ld frames\n", (long)c);
            }
        }
    }

/*
 * MMCSS: ask Windows' multimedia scheduler for a real-time-ish class for these threads.
 *
 * Measured capture arrivals average 59.961 fps against a 59.936 Hz panel -- a 0.04%
 * difference, so the rate is right -- but the GAPS swing 3.95 .. 33.96 ms (sd 2.80 ms).
 * Steady-state jitter of that size does not come from the card, which clocks its output
 * off its own crystal; it comes from these threads sharing the CPU with everything else
 * on a 2080 SUPER box that is also doing OBS and desktop work. AvSetMmThreadCharacteristics
 * is the documented way to stop that: the "Capture" task gives low-latency, high-priority
 * scheduling with a guaranteed share, and "Games" does the same for the presenter.
 *
 * If the jitter is ours this collapses it and 60 fps looks like 60 fps at ~2 ms latency,
 * with no buffer and no synthesised frames. If it does not move, the jitter is upstream
 * (card/USB/Media Foundation) and buffering becomes the only option left.
 */
static void mmcss_join(const char *task, DWORD *taskIdx, HANDLE *hMM) {
    *taskIdx = 0; *hMM = NULL;
    if (!task) return;
    *hMM = AvSetMmThreadCharacteristicsA(task, taskIdx);
}
static void mmcss_leave(HANDLE hMM) { if (hMM) AvRevertMmThreadCharacteristics(hMM); }

static DWORD WINAPI CaptureThread(void *arg) {
    DWORD mmIdx = 0; HANDLE hMM = NULL;
    mmcss_join("Capture", &mmIdx, &hMM);
    fprintf(stderr, "mmcss: capture thread %s (task index %lu)\n",
            hMM ? "registered as Capture" : "NOT registered", (unsigned long)mmIdx);
    (void)arg;
    while (g_running) {
        DWORD si, fl; LONGLONG ts; IMFSample *sp = NULL;
        HRESULT hr = IMFSourceReader_ReadSample(g_reader,
            MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, &si, &fl, &ts, &sp);
        if (FAILED(hr) || !sp) { Sleep(1); continue; }

        IMFMediaBuffer *mb = 0;
        /*
         * TRUE CAPTURE TIME, BEFORE THE SAMPLE IS RELEASED.
         *
         * MFSampleExtension_DeviceTimestamp is the driver's own stamp, in the
         * QPC epoch, 100ns units (MS docs: "sharing an epoch with query
         * performance counter (QPC) time and always expressed in 100ns units").
         * Our g_bufT stamp is taken AFTER ReadSample returns, so it cannot see
         * however many frames MF or the driver were sitting on -- which is
         * precisely the latency the viewer feels and the part we cannot fix from
         * the present side. This is the number to compare against OBS and
         * against the card's own HDMI passthrough.
         *
         * Not every driver populates it. A wrong-but-plausible value is worse
         * than none, so the delta is sanity-gated where it is used (0.1..2000ms)
         * and reported as n/a otherwise.
         */
        UINT64 devTs = 0;
        HRESULT hdt = IMFSample_GetUINT64(sp, &GUID_MFSampleExtension_DeviceTimestamp, &devTs);
        /*
         * THE SAMPLE'S OWN TIME -- THE MISSING HALF OF THE LATENCY BUDGET.
         *
         * MFSampleExtension_DeviceTimestamp is absent on this device, and every
         * present-side experiment (vsync 22 ms, Present(0,0) 24 ms, waitable
         * object 23 ms, exclusive fullscreen 21.8 ms) landed in the same place,
         * which means the delay is NOT in how we present. IMFSample::GetSampleTime
         * is a different thing and IS set by a capture source: it is the media
         * time at which the frame was captured.
         *
         * Compare it against the system clock at the instant we read the sample
         * and the difference is exactly how much time the frame spent in the
         * driver/MF queue before we ever saw it -- the part no amount of D3D
         * tuning can remove. The epoch may not match MFGetSystemTime()'s, so the
         * raw delta is not trusted as an absolute; what IS trustworthy is its
         * running MINIMUM (the least-queued frame we ever saw) and its SPREAD,
         * and the app prints both so the claim can be checked.
         */
        LONGLONG stTime = 0;
        HRESULT hst = IMFSample_GetSampleTime(sp, &stTime);
        double sysMs = (double)MFGetSystemTime() / 10000.0;
        IMFSample_ConvertToContiguousBuffer(sp, &mb);
        IMFSample_Release(sp);
        if (!mb) continue;

        BYTE *d = 0; DWORD ml, cl;
        IMFMediaBuffer_Lock(mb, &d, &ml, &cl);

        if (d && cl >= (DWORD)CAP_W * CAP_H * 2) {
            /*
             * REPEAT DETECTION: similarity, not equality.
             *
             * The card manufactures ~1.7 frames/s (its clock runs ~61.7 Hz against a
             * 60 Hz console), but a repeated frame does NOT return byte-identical: the
             * HDMI link adds noise and quantisation. The old exact-hash test therefore
             * caught only ~1.27 of them; every repeat that slid through was counted as
             * new and pushed a GENUINE motion frame out of the panel instead -- one
             * dropped frame every ~2 s, the regular hitch that survived every present
             * mode and every F1 setting.
             *
             * Sampled mean absolute difference separates them by an order of magnitude
             * (measured: noise-only repeat 0.6 grey levels, real motion 12.4), so 2.0 is
             * the threshold. The run cap keeps a locked-off static shot from freezing
             * the presenter. One pass, stride 257, same 16k samples as the hash.
             */
            int capDup = 0;
            int wi = g_wrIdx;
            {
                const unsigned char *p  = (const unsigned char *)d;
                const unsigned char *pv = g_bufs[g_rdIdx];   /* the frame published LAST */
                DWORD nb = (DWORD)CAP_W * CAP_H * 2;
                unsigned long long hh = 1469598103934665603ULL;
                long long sad = 0; long ns = 0;
                for (DWORD o = 0; o < nb; o += 257) {
                    hh ^= (unsigned long long)p[o];
                    hh *= 1099511628211ULL;
                    int dv = (int)p[o] - (int)pv[o];
                    sad += dv < 0 ? -dv : dv;
                    ns++;
                }
                double meanSad = ns ? (double)sad / (double)ns : 1e9;
                /* WUBU_DUP_SAD=<grey levels>: 0 = byte-identity only. Calibrated by
                   measurement, because too generous a threshold holds frames that ARE
                   new and the display rate collapses (a 2.0 threshold measured 46 fps). */
                int same = (hh == g_prevCapHash) || (meanSad < g_dupSadThr);
                capDup = (g_capDupArmed && same && g_dupRun < 2) ? 1 : 0;
                g_dupRun = capDup ? g_dupRun + 1 : 0;
                if (capDup) InterlockedIncrement(&g_capIdentical);
                g_prevCapHash = hh;
                g_capDupArmed = 1;
                if (g_sadLog && (g_capFrames % 300) == 0)
                    fprintf(stderr, "sad: %.3f  dup=%d\n", meanSad, capDup);
                /*
                 * WUBU_SAD_CSV=1 writes one row per card frame: motion metric, is-dup,
                 * and the arrival stamp. That is the only way to tell the two kinds of
                 * repeat apart -- a card that samples the same HDMI frame twice leaves
                 * the motion sequence uniform, a card that MISSES an HDMI frame leaves a
                 * motion spike right after the zero. The second one hitches the image no
                 * matter what the presenter does.
                 */
                if (g_sadCsv)
                    fprintf(g_sadCsv, "%.4f,%d,%.4f\n", meanSad, capDup, qpc_now() * 1000.0);
            }
            /* Copy YUY2 to write buffer — NO CPU conversion */
            g_bufDup[wi] = capDup;          /* presenter: do not spend a refresh on a repeat */
            memcpy(g_bufs[wi], d, (size_t)CAP_W * CAP_H * 2);
            {
                double nowT = qpc_now();
                g_bufT[wi] = nowT;               /* stamp: this frame is now "new" */
                /* Driver's own capture stamp, converted from MFTIME 100ns to the
                   same QPC millisecond clock qpc_now() uses. */
                g_bufDev[wi] = (SUCCEEDED(hdt) && devTs) ? (double)devTs / 10000.0 : 0.0;
                if (SUCCEEDED(hst) && stTime) {
                    double dt = sysMs - (double)stTime / 10000.0;
                    g_bufMf[wi] = dt;
                    if (dt < g_mfMin) g_mfMin = dt;
                    if (dt > g_mfMax) g_mfMax = dt;
                } else {
                    g_bufMf[wi] = 0.0;
                }
                static int devAnnounced = 0;
                if (!devAnnounced && g_verbose) {
                    devAnnounced = 1;
                    fprintf(stderr, "device timestamp: %s (0x%08lX)\n",
                            (SUCCEEDED(hdt) && devTs) ? "available -- true "
                                "capture->present latency is measured from it"
                                                      : "NOT provided by this driver",
                            (unsigned long)hdt);
                }
                LONG k = (InterlockedIncrement(&g_capIvN) - 1) & (LAT_N - 1);
                if (lastCapT > 0.0) g_capIv[k] = (nowT - lastCapT) * 1000.0;
                lastCapT = nowT;
            }
            /*
             * Motion gate: a tear shows as a STEP in the row-to-row temporal change,
             * which a still picture cannot contain. Armed only once the scene is
             * actually moving, so a pause screen does not waste the dump.
             */
            if (g_dumpWanted && g_dumpNext == 0) {
                static double tArm;
                double nowS = qpc_now();
                if (g_dumpStart <= 0.0) g_dumpStart = nowS;
                int moved = 0;
                if (nowS - g_dumpStart >= g_dumpAt) {
                    const unsigned char *cu = g_bufs[wi];
                    const unsigned char *pv = g_bufs[g_rdIdx];   /* the frame published LAST */
                    long acc = 0;
                    for (int o = 0; o < CAP_W * CAP_H * 2; o += 1009) {
                        int dd = (int)cu[o] - (int)pv[o];
                        acc += dd < 0 ? -dd : dd;
                    }
                    moved = (acc > 20000);
                    if (moved) tArm = nowS;
                }
                if (moved) g_dumpArmed = 1;
                if (g_dumpArmed && (!moved) && (nowS - tArm) > 2.0) g_dumpArmed = 0;
            }
            if (g_dumpWanted && g_dumpArmed && g_dumpNext < DUMP_N) {
                double nowS = qpc_now();
                {
                    if (!g_dumpBufs[g_dumpNext])
                        g_dumpBufs[g_dumpNext] = malloc((size_t)CAP_W * CAP_H * 2);
                    if (g_dumpBufs[g_dumpNext]) {
                        memcpy(g_dumpBufs[g_dumpNext], g_bufs[wi], (size_t)CAP_W * CAP_H * 2);
                        g_dumpNext++;
                        if (g_dumpNext == DUMP_N) {
                            char fn[128];
                            for (int q = 0; q < DUMP_N; q++) {
                                snprintf(fn, sizeof fn, "build/runs/card_f%02d.yuy2", q);
                                FILE *ff = fopen(fn, "wb");
                                if (ff) { fwrite(g_dumpBufs[q], 1, (size_t)CAP_W * CAP_H * 2, ff); fclose(ff); }
                                free(g_dumpBufs[q]); g_dumpBufs[q] = NULL;
                            }
                            fprintf(stderr, "dump: wrote %d raw card frames (isDup of last: %d)\n",
                                    DUMP_N, (int)g_bufDup[wi]);
                            g_dumpWanted = 0;
                        }
                    }
                }
            }
            InterlockedIncrement(&g_capFrames);

            /*
             * UPSTREAM HEALTH, REFRESHED HERE ON PURPOSE.
             * Once a second, on THIS thread. It used to run on the present
             * thread inside TickTitle(); see update_cap_jitter() for why that
             * was a periodic hitch. This thread is blocked in ReadSample ~98% of
             * the time, so an O(n) pass here is free, and it keeps the deadline
             * thread doing nothing but present.
             */
            {
                static LONG jitTick = 0;
                if (++jitTick >= 60) { jitTick = 0; update_cap_jitter(); }
            }

            /* Lock-free buffer swap */
            LONG ri = g_rdIdx, fi = g_frIdx;
            InterlockedExchange(&g_rdIdx, wi);
            InterlockedExchange(&g_wrIdx, fi);
            InterlockedExchange(&g_frIdx, ri);
            SetEvent(g_frameEvent);
            /*
             * NO I/O IN THE CAPTURE HOT LOOP, NOT EVEN UNDER -v.
             *
             * stderr is a synchronised console handle: a write to it can block
             * on the console host, and this thread is the one that must never
             * stall or OBS drops frames. The old code still wrote here whenever
             * -v was passed, and the verbose logs are exactly what a diagnostic
             * run uses -- so the instrumentation was perturbing the thing it
             * measured, on the one thread that cannot afford it.
             *
             * Instead: count frames and let the PRESENT thread (which has no
             * I/O to protect and a deadline it is already servicing) do the
             * printing. A stalled present is visible in the ETW trace; a stalled
             * capture thread is not.
             */
            {
                static LONG fc = 0; fc++;
                g_capFrameCount = fc;
            }
        } else if (d) {
            static int once = 0;
            if (!once++) {
                /* One-shot diagnostic on a cold path (a wrong-sized sample is
                   not per-frame), so a single stderr write is acceptable here. */
                fprintf(stderr, "small sample: %u (need %u)\n", cl, CAP_W*CAP_H*2);
            }
        }

        IMFMediaBuffer_Unlock(mb);
        IMFMediaBuffer_Release(mb);
    }
    return 0;
}

/* Device selection */
static IMFActivate **g_devices = NULL;
static UINT32 g_devCount = 0;
static WCHAR **g_devNames = NULL;

static void EnumDevices(void) {
    IMFAttributes *attr;
    MFCreateAttributes(&attr, 1);
    IMFAttributes_SetGUID(attr, &MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE,
        &MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID);
    MFEnumDeviceSources(attr, &g_devices, &g_devCount);
    IMFAttributes_Release(attr);

    g_devNames = (WCHAR**)calloc(g_devCount, sizeof(WCHAR*));
    if (g_verbose) {
        fprintf(stderr, "\n=== Video Capture Devices ===\n");
        for (UINT32 i = 0; i < g_devCount; i++) {
            UINT32 nl;
            IMFActivate_GetAllocatedString(g_devices[i], &MF_DEVSOURCE_ATTRIBUTE_FRIENDLY_NAME, &g_devNames[i], &nl);
            if (g_devNames[i])
                fwprintf(stderr, L"  [%u] %ls\n", i, g_devNames[i]);
            else
                fprintf(stderr, "  [%u] (unknown)\n", i);
        }
        fprintf(stderr, "Press number key 0-%u to switch device\n\n", g_devCount - 1);
    } else {
        /* Still need the names populated for the USB3 auto-select below. */
        for (UINT32 i = 0; i < g_devCount; i++) {
            UINT32 nl;
            IMFActivate_GetAllocatedString(g_devices[i], &MF_DEVSOURCE_ATTRIBUTE_FRIENDLY_NAME, &g_devNames[i], &nl);
        }
    }
}

static HRESULT InitMF(int devIdx) {
    if (devIdx < 0 || (UINT32)devIdx >= g_devCount) return E_INVALIDARG;

    HRESULT hr = MFStartup(MF_VERSION, MFSTARTUP_NOSOCKET);
    if (FAILED(hr)) return hr;

    /*
     * MF_LOW_LATENCY must be set on the SOURCE ACTIVATION attributes, BEFORE
     * ActivateObject.
     *
     * We previously set it on the already-created IMFSourceReader via
     * QueryInterface(IMFAttributes). That failed (hr was never even 0), and it
     * is wrong regardless: by the time the reader exists, the media source has
     * already been activated and its internal buffering/jitter-buffer policy
     * has already been decided. Setting it post-activation is a no-op.
     *
     * Without it, Media Foundation is free to buffer and re-time samples to
     * smooth delivery. That buffering is invisible in our frame counters —
     * frames still arrive on time — but it adds whole frames of age to
     * everything on screen. That is precisely the "video looks right but
     * everything feels laggy" symptom.
     *
     * Value is the documented one: {9c27891a-ed7a-40e1-88e8-b22727a024ee}.
     * This MinGW header does not export MF_LOW_LATENCY, so we declare it here.
     */
    {
        static const GUID MF_LOW_LATENCY_ =
            {0x9c27891a,0xed7a,0x40e1,{0x88,0xe8,0xb2,0x27,0x27,0xa0,0x24,0xee}};
        /* This SDK has no COBJMACROS helper for IMFActivate::GetAttributes.
           IMFActivate derives from IMFAttributes, so QueryInterface is the
           correct route (a hard cast would rely on vtable layout and has
           already bitten us once in this file). */
        IMFAttributes *act = 0;
        HRESULT ha = IMFActivate_QueryInterface(g_devices[devIdx], &IID_IMFAttributes,
                                                (void **)&act);
        if (SUCCEEDED(ha) && act) {
            HRESULT hs = IMFAttributes_SetUINT32(act, &MF_LOW_LATENCY_, 1);
            if (g_verbose)
                fprintf(stderr, "MF_LOW_LATENCY on activate attrs hr=0x%08lX\n",
                        (unsigned long)hs);
            if (FAILED(hs))
                fprintf(stderr, "warn: could not set MF_LOW_LATENCY (0x%08lX)\n",
                        (unsigned long)hs);
            IMFAttributes_Release(act);
        } else {
            fprintf(stderr, "warn: GetAttributes failed 0x%08lX\n", (unsigned long)ha);
        }
    }

    IMFMediaSource *src = NULL;
    hr = IMFActivate_ActivateObject(g_devices[devIdx], &IID_IMFMediaSource, (void**)&src);
    if (FAILED(hr) || !src) {
        fprintf(stderr, "ActivateObject failed: 0x%08X\n", hr);
        return E_FAIL;
    }
    if (g_devNames[devIdx])
        fwprintf(stderr, L"Selected: [%d] %ls\n", devIdx, g_devNames[devIdx]);
    else
        fprintf(stderr, "Selected: device [%d]\n", devIdx);

    /*
     * SOURCE READER CONFIGURATION — this is where MF's default latency lives.
     *
     * Passing NULL (what this used to do) takes MF's PLAYBACK defaults: the reader
     * keeps an internal queue to smooth delivery and can wait on a presentation
     * clock. For a live view that queue is pure added age, and it is invisible in
     * frame counters — frames still arrive "on time", they are just old.
     *
     * Only attributes listed in Microsoft's Source Reader Attributes page are used
     * here. (A widely-copied blog suggests MF_SOURCE_READER_IGNORE_CLOCK; it is not
     * a real attribute — it appears in neither the official list nor this SDK's
     * mfreadwrite.h — so it is deliberately NOT set.)
     *
     *   MF_LOW_LATENCY                  smallest generate->deliver delay
     *   MF_READWRITE_DISABLE_CONVERTERS do not insert an implicit colour-space or
     *                                   frame-rate converter in front of us
     *
     * Both are best-effort: the driver may ignore them, which is why every claim
     * about this path has to be measured rather than argued.
     */
    {
        IMFAttributes *rdattr = NULL;
        MFCreateAttributes(&rdattr, 2);
        static const GUID MF_LOW_LATENCY_RD_ =
            {0x9c27891a,0xed7a,0x40e1,{0x88,0xe8,0xb2,0x27,0x27,0xa0,0x24,0xee}};
        HRESULT ha1 = IMFAttributes_SetUINT32(rdattr, &MF_LOW_LATENCY_RD_, 1);
        HRESULT ha2 = IMFAttributes_SetUINT32(rdattr, &MF_READWRITE_DISABLE_CONVERTERS, 1);
        hr = MFCreateSourceReaderFromMediaSource(src, rdattr, &g_reader);
        IMFAttributes_Release(rdattr);
        if (g_verbose)
            fprintf(stderr, "reader attrs: MF_LOW_LATENCY hr=0x%08lX  "
                            "DISABLE_CONVERTERS hr=0x%08lX\n",
                    (unsigned long)ha1, (unsigned long)ha2);
    }
    IMFMediaSource_Release(src);
    if (FAILED(hr)) return hr;

    /*
     * MF_LOW_LATENCY — the knob we were never turning.
     *
     * Without this, Media Foundation is free to buffer and re-time samples
     * internally to smooth delivery. That buffering is invisible to us (the
     * sample still arrives on time) but it adds whole frames of age to every
     * picture, which is precisely the "lag that isn't frame drops" symptom.
     * Setting it tells MF to hand us samples the instant the device has them.
     *
     * MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING is deliberately left FALSE:
     * we do not want MF inserting a video processor, because we want the raw
     * YUY2 straight from the device and do the colour maths on our own GPU.
     */
/* Request YUY2 */
    IMFMediaType *mt;
    MFCreateMediaType(&mt);
    IMFAttributes_SetGUID(mt, &MF_MT_MAJOR_TYPE, &MFMediaType_Video);
    IMFAttributes_SetGUID(mt, &MF_MT_SUBTYPE, &MFVideoFormat_YUY2);
    IMFAttributes_SetUINT64(mt, &MF_MT_FRAME_SIZE, ((UINT64)CAP_W<<32)|CAP_H);
    /*
     * ASK FOR PROGRESSIVE, EXPLICITLY.
     *
     * This was never set, so the interlace flag on the requested type was whatever
     * the driver defaulted to. If the source is interlaced (1080i60) and a consumer
     * asks for 60 fps without declaring/processing interlacing, the standard result
     * is each field pair delivered as two "frames" that carry the SAME picture --
     * i.e. 60 presents per second of 30 distinct images. That is exactly the
     * "measures 60, looks like 30" symptom: frame counters and PresentMon are both
     * satisfied because the presents and the display changes really do happen 60
     * times a second; only the CONTENT repeats.
     *
     * MFVideoInterlace_Progressive = 2. If the card cannot deliver progressive it
     * will refuse this type and we find out, rather than silently getting a
     * field-paired stream.
     */
    IMFAttributes_SetUINT32(mt, &MF_MT_INTERLACE_MODE, 2 /* MFVideoInterlace_Progressive */);
    /*
     * Record what we actually negotiated. These feed the revolver, so the
     * pacing period is derived from the rate the DEVICE agreed to rather than
     * from a literal in this file. MF reports an exact rational, so the value
     * is exact -- unlike dmDisplayFrequency, which truncates.
     */
    /*
     * The source format is a SPEC, not a measurement: we construct this media
     * type ourselves and demand 1920x1080 @ 60/1, and SetCurrentMediaType
     * returns S_OK. Reading it back through IMFAttributes in this MinGW is not
     * reliable -- GetUINT32 on the two-UINT32 MF_MT_FRAME_SIZE blob returned
     * pointer garbage (3222091453x3222091494) -- so we do NOT pretend to detect
     * what we specified. These values are the format constants, and the
     * revolver records them as such rather than dressing them up as measured.
     */
    g_negotiatedW   = WUBU_SRC_W;
    g_negotiatedH   = WUBU_SRC_H;
    g_negotiatedFps = WUBU_SRC_HZ;
    if (g_verbose)
        fprintf(stderr, "source spec: %ux%u @ %.6f Hz (MF_SOURCE_READER "
                        "hr=0x%08lX)\n",
                g_negotiatedW, g_negotiatedH, g_negotiatedFps,
                (unsigned long)hr);

    IMFSourceReader_SetCurrentMediaType(g_reader, MF_SOURCE_READER_FIRST_VIDEO_STREAM, NULL, mt);
    IMFMediaType_Release(mt);

    g_bufs[0] = malloc((size_t)CAP_W*CAP_H*2);
    g_bufs[1] = malloc((size_t)CAP_W*CAP_H*2);
    g_bufs[2] = malloc((size_t)CAP_W*CAP_H*2);
    g_wrIdx = 0; g_rdIdx = 1; g_frIdx = 2;
    g_frameEvent = CreateEvent(0, 0, 0, 0);
    return S_OK;
}

static volatile int g_needResize = 0;

/*
 * WINDOW RESIZE — with DXGI_SCALING_STRETCH the back buffer must stay at the
 * SOURCE resolution (1920x1080) for the life of the swap chain. DXGI owns the
 * stretch to whatever the window happens to be, in fixed-function hardware.
 *
 * The previous implementation called ResizeBuffers(w, h) on every WM_SIZE,
 * which resized the back buffer to the WINDOW size and so defeated the whole
 * design — the picture stopped tracking the window and resizing broke. It also
 * passed ALLOW_TEARING as the ResizeBuffers flags argument, which is only
 * valid as a creation-time flag, and ClearState() on a path that runs mid-
 * stream.
 *
 * So: record the new client size, and let DXGI do the rest. No buffer churn,
 * no RTV rebuild, nothing to go wrong, and resize becomes free.
 */
static void ResizeSwapChain(int w, int h) {
    if (w <= 0 || h <= 0) { g_needResize = 0; return; }
    g_winW = w;
    g_winH = h;
    g_needResize = 0;

    /* In Vulkan mode there is no DXGI chain to resize: hand the new size to vk. */
    if (g_vkctx) {
        g_bbW = (UINT)w;
        g_bbH = (UINT)h;
        wubu_vk_resize(g_vkctx, (int)w, (int)h);
        return;
    }
    if (!g_swap || !g_ctx) return;

    /*
     * A REAL ResizeBuffers. The old version of this function was a stub that only
     * stored w/h, on the theory that DXGI_SCALING_STRETCH would do the work.
     *
     * That is what has been costing the whole low-latency path:
     *   - the back buffers stayed at the SOURCE size (1920x1080) while the window
     *     and the display were 2560x1440, so every frame had to be scaled by the
     *     compositor. PresentMon confirms PresentMode = "Composed: Flip" on 368 of
     *     368 frames -- DWM in the path, measured 13.5 ms present->display.
     *   - Independent Flip (the documented 1-frame path) requires the swap chain
     *     buffers to MATCH the output. With mismatched buffers it is unreachable by
     *     construction, so no amount of pacing work could ever fix the latency.
     *
     * ResizeBuffers requires every reference to the back buffers to be released
     * first, including the render targets and any binding in the context.
     */
    {
        ID3D11RenderTargetView *none = 0;
        ID3D11DeviceContext_OMSetRenderTargets(g_ctx, 1, &none, 0);
        ID3D11DeviceContext_Flush(g_ctx);
    }
    for (int i = 0; i < 2; i++) {
        if (g_bbRtv[i]) { ID3D11RenderTargetView_Release(g_bbRtv[i]); g_bbRtv[i] = 0; }
    }
    g_rtv = 0;

    /*
     * THE FLAGS ARGUMENT MUST MATCH THE CREATION FLAGS EXACTLY.
     *
     * Microsoft: with DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT, "This
     * flag can't be added or removed using ResizeBuffers. DXGI returns an error
     * code if this flag is set differently from when the swap chain was created."
     *
     * So this is one function, used by both the create path and here, and it can
     * never drift out of sync with itself. Before the waitable flag existed the
     * hand-written ALLOW_TEARING here was merely redundant; now it would break
     * every resize, and a broken resize means a wrongly-sized back buffer, which
     * means the compositor scales the picture and Independent Flip is lost -- a
     * latency regression that looks exactly like a pacing bug.
     */
    HRESULT hr = IDXGISwapChain_ResizeBuffers(g_swap, 0, (UINT)w, (UINT)h,
                                              DXGI_FORMAT_UNKNOWN,
                                              swapchain_flags());
    if (FAILED(hr)) {
        fprintf(stderr, "ResizeBuffers(%dx%d) failed 0x%08lX\n", w, h, (unsigned long)hr);
        return;
    }

    DXGI_SWAP_CHAIN_DESC got;
    memset(&got, 0, sizeof got);
    UINT n = (SUCCEEDED(IDXGISwapChain1_GetDesc(g_swap, &got)) && got.BufferCount > 0)
                ? got.BufferCount : 1;
    /*
     * Flip model: render index 0 only (see the note at the initial RTV setup).
     * Rebuild exactly that one RTV; GetBuffer(1) is not available here.
     */
    {
        ID3D11Texture2D *b = 0;
        if (SUCCEEDED(IDXGISwapChain1_GetBuffer(g_swap, 0, &IID_ID3D11Texture2D, (void**)&b)) && b) {
            ID3D11Device_CreateRenderTargetView(g_dev, (ID3D11Resource*)b, 0, &g_bbRtv[0]);
            ID3D11Texture2D_Release(b);
        }
    }
    g_bbCount = 1;
    g_rtv = g_bbRtv[0];
    g_bbW = (UINT)w;
    g_bbH = (UINT)h;
    /*
     * ResizeBuffers invalidates the frame-statistics baseline (the refresh
     * counters restart, and DXGI reports DISJOINT). Drop it explicitly so the
     * first post-resize sample cannot be read as a giant hold or drop.
     */
    if (g_sc) wubu_sc_reset(g_sc);
    if (g_verbose)
        fprintf(stderr, "ResizeBuffers -> %dx%d, chain buffers=%u, tearing flag kept, "
                        "rtv0=%s\n", w, h, n, g_bbRtv[0] ? "ok" : "MISSING");
}

/*
 * ── THE F-TIME FIX ───────────────────────────────────────────────────────
 * Re-detect the target display when the window MOVES, not only at startup.
 *
 * THE BUG THIS FIXES (the user's own words: "when I press F it's on the monitor
 * I want it, can detect then too"):
 *   Everything was detected ONCE, at startup, before the window had a position.
 *   A monitor lookup against a window with no rect falls back to NEAREST, which
 *   on this box returned DISPLAY23 -- a 120 Hz portrait display -- while the
 *   window actually sits on DISPLAY22, the 59 Hz main panel. So the app paced a
 *   60.000 fps source against a 120 Hz panel, believed 8.33 ms was the target,
 *   and every fix built on that number was fixing the wrong problem.
 *
 * WHAT IS ACTUALLY DONE HERE, IN ORDER:
 *   1. resolve the monitor the USER is pointing at (GetCursorPos), falling back
 *      to the primary -- never to a cached startup answer;
 *   2. read that device's refresh from the integer DEVMODE field, which is the
 *      only truthful signal on this SDK (proven in src/devfreq_diag.c);
 *   3. compute how many panel refreshes one source frame should occupy;
 *   4. re-lock the pacer to the number just measured;
 *   5. LOG THE DEVICE NAME EVERY TIME, so the log can never again disagree
 *      with the window's real position.
 *
 * If the refresh cannot be read, we say so and refuse to invent one. The old
 * code's answer to that situation was `return 16.6833`, which is a hardcoded
 * literal masquerading as a measurement.
 */
static void relock_target_panel(BOOL useCursor) {
    wubu_panel_display d;
    double hz = wubu_panel_resolve(g_panel, g_hwnd, useCursor, &d);

    /* Record which monitor we are now locked to, so the main loop's
       MonitorFromWindow() comparison can detect a later window move. Kept here
       (not at the call sites) so every path that locks stays in sync. */
    g_lockedMon = g_hwnd ? MonitorFromWindow(g_hwnd, MONITOR_DEFAULTTOPRIMARY) : NULL;

    /*
     * BOTH RATES FOR THE SAME DISPLAY, READ HERE AND NOWHERE ELSE.
     *
     * This used to write the true fractional rate ONCE, in the startup init
     * block, while g_syncInterval was rewritten here on every re-lock. The two
     * could then describe DIFFERENT monitors -- and did: after F the interval
     * came from the 59 Hz main panel (1) while the true rate was still the LG's
     * 119.998 Hz, so the pacer multiplied 8.3335 ms by 1 and presented 120 times
     * a second for a 60 fps source (measured, title read "120.0 fps"). That is
     * the same one-clock-invariant violation the sync-interval comment in the
     * init block describes, one level further down.
     *
     * Fix: resolve both from ONE monitor lookup in ONE place. Any caller that
     * re-locks (F, window move, clock toggle) therefore refreshes the pair.
     */
    unsigned qn = 0, qd = 0;
    double trueHz = wubu_qdc_refresh_hz(g_hwnd, &qn, &qd);
    g_panelHzTrue = (trueHz > 0.0) ? trueHz : 0.0;

    if (hz <= 0.0 && g_panelHzTrue <= 0.0) {
        g_targetHz = 0.0;
        g_syncInterval = 0;
        g_targetDev[0] = 0;
        fprintf(stderr, "PANEL: refresh rate UNREADABLE. Not guessing one. "
                        "Falling back to the tearing path, which needs no panel rate.\n");
        g_tear = 1;
        return;
    }

    /* Rate used for cadence maths: the exact rational when we have it, the
       truncated integer field only when QueryDisplayConfig refused. The band
       MUST match the source of the number -- see
       wubu_panel_sync_interval_exact() for why the wide band is only valid for
       a truncated integer reading. */
    double rate = (g_panelHzTrue > 0.0) ? g_panelHzTrue : hz;
    double src = (g_negotiatedFps > 1.0) ? g_negotiatedFps : 60.0;
    unsigned iv = (g_panelHzTrue > 0.0)
                    ? wubu_panel_sync_interval_exact(src, rate)
                    : wubu_panel_sync_interval(src, rate);

    /* ASCII copy: g_targetDev is narrow, so a wcsncpy here would be a type
       error and a plain strncpy from the WCHAR would be worse. Use the
       module's own ASCII field. */
    strncpy(g_targetDev, d.device_a, 63);
    g_targetDev[63] = 0;
    g_targetHz = hz;
    g_syncInterval = iv;

    if (g_panelHzTrue > 0.0) {
        fprintf(stderr, "PANEL LOCK: %s  %ux%u  %.4f Hz true (%u/%u)  (%.4f ms/refresh)\n",
                d.device_a, d.width, d.height, g_panelHzTrue, qn, qd, 1000.0 / rate);
    } else {
        fprintf(stderr, "PANEL LOCK: %s  %ux%u  %.0f Hz (INTEGER field only -- may be "
                        "truncated; QueryDisplayConfig refused)\n",
                d.device_a, d.width, d.height, hz);
    }
    fprintf(stderr, "  source %.3f fps -> %s\n", src,
            (g_panelHzTrue > 0.0) ? wubu_panel_ratio_note_exact(src, rate)
                                  : wubu_panel_ratio_note(src, rate));
    if (iv)
        fprintf(stderr, "  sync interval %u: each source frame occupies exactly "
                        "%u panel refresh(es). Even cadence.\n", iv, iv);
    else if (rate < src)
        fprintf(stderr, "  source is FASTER than the panel (%.4f panels per frame): "
                        "surplus frames cannot be shown, one must be dropped every "
                        "%.1f s. Inherent to the pairing, not a defect here.\n",
                rate / src, 1.0 / (src - rate));
    else
        fprintf(stderr, "  no even integer interval exists on this pairing; "
                        "the repeat pattern must alternate and judder is inherent.\n");


    /* Re-lock the pacer. Deadlines stay on the absolute grid so a re-lock never
       shifts phase -- it only changes the period from here forward.

       In vsync mode there IS no grid: Present(iv) blocks to the blank and that
       is the clock. Setting a period here would reintroduce the second,
       fictional clock that caused the hitches (see the note at the pace-authority
       site). Only the tearing path keeps a self-imposed deadline. */
    if (g_tear) {
        g_presPeriodMs = 1000.0 / hz * (double)(iv ? iv : 1);
        g_nextPres = qpc_now() + g_presPeriodMs / 1000.0;
    } else if (iv) {
        /* An EVEN panel cadence exists, so DXGI owns vsync and there is no grid. */
        g_presPeriodMs = 0.0;
    }
    /*
     * When iv == 0 there is NO EVEN PANEL CADENCE (60.000 fps on the 99.982 Hz
     * primary is 1.667 panels per frame). In that case we must NOT zero the grid:
     * the source owns the clock at its measured interval, and DXGI cannot be
     * relied on to space the presents -- with g_presPeriodMs left at 0 the loop
     * presented unthrottled and the measured interval collapsed to 0.192 ms.
     *
     * This used to be an unconditional `else { g_presPeriodMs = 0.0; }`, which
     * silently discarded the source-owned grid every time the panel was re-locked.
     * Leave it alone here and let the measured-source re-lock keep it.
     */
}

static void ToggleFS(void) {
    static WINDOWPLACEMENT wp = {sizeof(WINDOWPLACEMENT)};
    static int fs = 0;
    fs = !fs;
    if (fs) {
        GetWindowPlacement(g_hwnd, &wp);
        /*
         * Pick the monitor BEFORE moving, but from the CURSOR, not from the
         * window. The window's current centre is where it is now, which is
         * precisely the monitor the user is trying to LEAVE.
         */
        POINT pt; POINT ctr = { 0, 0 };
        if (GetCursorPos(&pt)) ctr = pt;
        HMONITOR mon = MonitorFromPoint(ctr, MONITOR_DEFAULTTOPRIMARY);
        MONITORINFO mi = {sizeof(mi)};
        if (!GetMonitorInfo(mon, &mi)) { fs = 0; return; }
        int w = mi.rcMonitor.right - mi.rcMonitor.left;
        int h = mi.rcMonitor.bottom - mi.rcMonitor.top;
        /* Refuse an implausible mode rather than driving a display into it.
           This is the exact trap that produced the DISPLAY24 white-screen
           freeze: a portrait resolution was requested on the main panel. */
        if (w < 640 || h < 480 || w > 16384 || h > 16384) {
            fprintf(stderr, "Refusing fullscreen to %dx%d -- implausible mode.\n", w, h);
            fs = 0;
            return;
        }
        /*
         * INDEPENDENT FLIP REQUIRES ALL THREE OF THESE, and getting any of them
         * wrong silently costs a whole DWM composition (~31 ms measured; roughly
         * one refresh of delay):
         *   1. no caption, border, sizing grip or system menu -> WS_POPUP only
         *   2. client area at the monitor's exact (0,0)
         *   3. client size exactly the monitor's native size
         * SWP_FRAMECHANGED is what actually makes the style change take effect on
         * the non-client area; without it the old frame can survive the call and
         * the window stays composited.
         */
        SetWindowLong(g_hwnd, GWL_STYLE, WS_POPUP);
        SetWindowPos(g_hwnd, HWND_TOP, mi.rcMonitor.left, mi.rcMonitor.top, w, h,
                     SWP_SHOWWINDOW | SWP_FRAMECHANGED);
        g_needResize = 1;
        g_winW = w; g_winH = h;
        if (g_verbose) {
            RECT wr; GetWindowRect(g_hwnd, &wr);
            DWORD st = (DWORD)GetWindowLong(g_hwnd, GWL_STYLE);
            fprintf(stderr, "Fullscreen: %dx%d at (%ld,%ld)  style=0x%08lX %s "
                            "(monitor wants (%ld,%ld) %dx%d)%s\n",
                    w, h, wr.left, wr.top, (unsigned long)st,
                    (st & WS_POPUP) ? "POPUP" : "NOT-POPUP",
                    mi.rcMonitor.left, mi.rcMonitor.top,
                    mi.rcMonitor.right - mi.rcMonitor.left,
                    mi.rcMonitor.bottom - mi.rcMonitor.top,
                    (wr.left == mi.rcMonitor.left && wr.top == mi.rcMonitor.top &&
                     wr.right - wr.left == w && wr.bottom - wr.top == h)
                        ? "  [exact fit -> independent flip eligible]"
                        : "  [NOT an exact fit -> DWM will compose this]");
        } else {
            fprintf(stderr, "Fullscreen: %dx%d\n", w, h);
        }
    } else {
        SetWindowLong(g_hwnd, GWL_STYLE, WS_OVERLAPPEDWINDOW|WS_VISIBLE);
        SetWindowPlacement(g_hwnd, &wp);
        RECT rc; GetClientRect(g_hwnd, &rc);
        g_needResize = 1;
        g_winW = rc.right; g_winH = rc.bottom;
        fprintf(stderr, "Windowed: %dx%d\n", g_winW, g_winH);
    }
    /* THE POINT OF THE WHOLE EXERCISE: the window has moved, so every display
       fact we cached is now suspect. Re-measure against the panel the WINDOW
       is actually on.

       useCursor = FALSE, and this is a real bug fix, not a preference. The
       fullscreen toggle MOVES the window to the cursor's monitor (see above),
       so afterwards the window's monitor and the cursor's monitor are only
       the same by luck. Passing TRUE here re-read the cursor's monitor AFTER
       the move, which picked a different panel than the one we just moved to:
       on this 3-monitor rig it locked DISPLAY23 (1440x2560 portrait, 120 Hz)
       while the window sat on DISPLAY22 (3440x1440, 99.982 Hz). The cadence was
       then computed for the wrong panel -- and at 99.982 Hz there is no even
       integer sync interval for a 60 fps source, so that error is exactly what
       produces the alternating 1-then-2-refresh judder the user reports.

       Follow the window. That is the display that will actually show it. */
    relock_target_panel(FALSE);
}

static LRESULT CALLBACK WndProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == WM_DESTROY) { g_running = FALSE; PostQuitMessage(0); return 0; }
    if (m == WM_KEYDOWN) {
        if (w == VK_ESCAPE) { g_running = FALSE; PostQuitMessage(0); return 0; }
        /*
         * IGNORE AUTO-REPEAT ON TOGGLES.
         *
         * Bit 30 of lParam is "the previous key state": it is set for the repeats
         * Windows generates while a key is held. Every key here is a TOGGLE, so
         * holding F1 for a moment strobed it ON/OFF/ON/OFF and left it wherever the
         * repeat count happened to land -- measured 6 state changes from one held
         * press. From the chair that reads as "F1 does nothing". Repeats are only
         * useful for held actions, and there are none here.
         */
        if (l & 0x40000000) return 0;
        /*
         * F1 -- the store-TV demo.
         *
         * Sharpness and colour always; frame interpolation only when wubu_cadence
         * has measured the content as slower than the output (period >= 2 -- the
         * A A B B case a PS5 produces when it says 60 and draws 30). Blending two
         * real 60 fps frames would smear them, so that is not done.
         */
        /*
         * F2 — cycle the Vulkan present mode live and show it in the title bar.
         *
         * Tearing is not a bug that can be fixed while staying instant: IMMEDIATE lets
         * the flip land mid-scan. MAILBOX cannot tear but the picture waits for a scan
         * to collect it. FIFO adds a whole refresh. Which of those looks worst on this
         * panel is an eyeball decision, so it is a key press, not a guess in the source.
         */
        if (w == VK_F2) {
            if (g_vkctx) {
                wubu_vk_cycle_present(g_vkctx);
                fprintf(stderr, "F2 -> present: %s\n", wubu_vk_present_name(g_vkctx));
            } else {
                fprintf(stderr, "F2 needs the Vulkan path (drop --d3d11)\n");
            }
            return 0;
        }
        if (w == VK_F1) {
            g_demo = !g_demo;
            if (g_vkctx) wubu_vk_set_demo(g_vkctx, g_demo);
            fprintf(stderr, "tv demo -> %s%s\n", g_demo ? "ON" : "OFF",
                    (g_demo && !g_vkctx) ? " (needs the Vulkan path)" : "");
            return 0;
        }
        if (w == 'F') { ToggleFS(); return 0; }
        /*
         * V — swap the presentation clock, no flags and no config file.
         *
         * TEAR  (default): present on arrival, Independent Flip, ~1 ms present->
         *       display. If the display is following our presents (G-Sync/FreeSync/
         *       VRR, which requires tearing to be enabled) this is also TEAR-FREE.
         *       VRR cannot engage without tearing, so leaving tearing on is a
         *       precondition for smooth, lag-free output, not a compromise.
         * VSYNC: Present(sync interval) — never tears even with no VRR, at the cost
         *       of up to a refresh of extra latency. Use it if the panel does not
         *       do VRR and the tearing bothers you more than the delay.
         */
        if (w == 'V') {
            g_tear = !g_tear;
            g_periodLocked = 0;      /* re-measure and re-arm the grid for the new mode */
            g_measuredSrcMs = 0.0;
            relock_target_panel(FALSE);
            fprintf(stderr, "clock -> %s\n", g_tear ? "TEAR (present on arrival, VRR-friendly)"
                                                   : "VSYNC (no tearing, extra latency)");
            return 0;
        }
        if (w == 'A') {
            g_fitMode = !g_fitMode;
            fprintf(stderr, "fit -> %s\n", g_fitMode
                    ? "FIT (pillarbox, correct geometry)"
                    : "STRETCH (fills the panel, 34% wide on 21:9)");
            return 0;
        }
        /* Number keys 0-9 to switch device */
        if (w >= '0' && w <= '9') {
            int idx = w - '0';
            if (idx < (int)g_devCount) {
                fprintf(stderr, "Switching to device %d...\n", idx);
                if (g_reader) { IMFSourceReader_Release(g_reader); g_reader = NULL; }
                InitMF(idx);
            }
        }
    }
    if (m == WM_SIZE) {
        int nw = LOWORD(l), nh = HIWORD(l);
        if (nw > 0 && nh > 0 && (nw != g_winW || nh != g_winH)) {
            g_winW = nw; g_winH = nh;
            g_needResize = 1;
        }
    }
    return DefWindowProc(h, m, w, l);
}


/*
 * SINGLE INSTANCE, ENFORCED.
 *
 * Measured failure: two WuBuCapture processes ran at the same time on this box and
 * nothing said so. Each took the same USB capture device, each created a Vulkan
 * swapchain for its own window, and every measurement after that was a blend of
 * two processes on one screen -- which is how "frame generation did not run" and
 * "8.7 fps" appeared with no code path to explain them.
 *
 * The classic FindWindow-by-title trick CANNOT work here: this app's title is live
 * telemetry ("... 61.3 fps ... cnet 61.3Hz ..."), so it changes every second and
 * never matches a fixed string. So: a named mutex decides ownership (kernel object,
 * no race), and the already-running window is found by CLASS, which is stable.
 * ("When your application initializes, create a mutex. If it already exists, find
 * the existing application and bring it to the foreground.")
 */
static HANDLE g_singleMutex = NULL;

static BOOL CALLBACK focus_first_instance(HWND h, LPARAM lp) {
    WCHAR cls[32];
    if (GetClassNameW(h, cls, 32) && wcscmp(cls, L"WBC2") == 0 && IsWindowVisible(h)) {
        *(HWND *)lp = h;
        return FALSE;   /* stop enumerating */
    }
    return TRUE;
}

static int claim_single_instance(void) {
    g_singleMutex = CreateMutexW(NULL, FALSE, L"Global\\WuBuCapture.SingleInstance.v1");
    if (g_singleMutex && GetLastError() == ERROR_ALREADY_EXISTS) {
        HWND found = NULL;
        EnumWindows(focus_first_instance, (LPARAM)&found);
        if (found) {
            if (IsIconic(found)) ShowWindow(found, SW_RESTORE);
            SetForegroundWindow(found);
        }
        fprintf(stderr, "WuBuCapture: already running (pid-owning window %p) -- focusing it and exiting\n",
                (void *)found);
        return 0;
    }
    return 1;
}

/*
 * Start fullscreen when asked (--fs, or WUBU_FS=1).
 *
 * This is the single biggest latency lever the app has and it is not a presenter setting.
 * Windowed, every present is composited by DWM, which costs about a frame no matter which
 * VK_PRESENT_MODE we pick -- and VRR cannot engage at all, so IMMEDIATE cannot become
 * tear-free either. Fullscreen (WS_POPUP over the whole monitor) allows independent flip,
 * which is what makes 1.5 ms present-return an actual 1.5 ms to the glass.
 */
static int g_startFS = 0;

int WINAPI WinMain(HINSTANCE hi, HINSTANCE hp, LPSTR cmd, int show) {
    if (cmd && strstr(cmd, "--fs")) g_startFS = 1;
    { const char *e = getenv("WUBU_FS"); if (e && *e && *e != '0') g_startFS = 1; }
    /* Owner check before ANY device, window or GPU object exists. */
    if (!claim_single_instance()) return 0;

    setvbuf(stdout, NULL, _IONBF, 0);
    setvbuf(stderr, NULL, _IONBF, 0);
    (void)hp;(void)show;

    /* --- args: -v verbose, --full-gpu never yield, --dev N pick device --- */
    int wantDev = -1;
    if (cmd) {
        if (strstr(cmd, "-v")) g_verbose = 1;
        if (strstr(cmd, "--full-gpu")) g_stream_mode = 0;
        const char *cs = strstr(cmd, "--csv");
        if (cs) g_csvEvery = atol(cs + 5);
        /* EXPORT INTERVAL IS PART OF THE MEASUREMENT. A ~400 KB write every
           10 s produced frame dips at exactly the export interval (proven by
           A/B: --csv 10 -> 7 periodic dips, --csv 200 -> 0). Default is a
           coarse 120 s so telemetry never perturbs what it is measuring. */
        if (strstr(cmd, "--tear")) g_tear = 1;
        if (strstr(cmd, "--fast")) g_fast = 1;     /* Present(0,0): no blank wait, no tear */
        if (strstr(cmd, "--vk")) g_vk = 1;         /* Vulkan decode+scale+present (default) */
        if (strstr(cmd, "--d3d11")) g_vk = 0;      /* escape hatch: old D3D11 renderer */
        if (strstr(cmd, "--demo")) g_demo = 1;     /* start with the F1 store-TV demo on */
        if (getenv("WUBU_STAMP_LOG")) g_stampLog = 1;
        if (getenv("WUBU_SAD_LOG")) g_sadLog = 1;
        if (getenv("WUBU_SAD_CSV")) {
            g_sadCsv = fopen("build/runs/sad.csv", "w");
            if (g_sadCsv) fprintf(g_sadCsv, "sad,dup,ms\n");
        }
        {   const char *dt = getenv("WUBU_DUP_SAD");
            if (dt) g_dupSadThr = atof(dt); }
        {   const char *dAt = getenv("WUBU_DUMP_AT");
            if (dAt) { g_dumpWanted = 1; g_dumpAt = atof(dAt); g_dumpStart = 0.0; } }
        if (strstr(cmd, "--gen")) g_gen = 1;                  /* opt in: TV demo / film */
        if (strstr(cmd, "--nogen") || strstr(cmd, "--1to1")) g_gen = 0;   /* one present per source frame (default) */
        if (strstr(cmd, "--vsync")) g_tear = 0;   /* opt back into Present(sync interval) */
        /*
         * WHICH CLOCK DRIVES US -- MEASURED, AND THE ANSWER IS "NOT OURS".
         *
         * The self-pacer was removed as the default after measuring both ways on
         * DISPLAY22 with the telemetry-export artifact eliminated:
         *
         *   self-paced to the true panel period : mean 16.195 ms, sd 2.860, worst 49.44
         *   DXGI owns vsync (no self-pacer)     : mean 16.684 ms, sd 0.575, worst 31.65
         *   v20, the user's known-good baseline : mean 16.519 ms, sd 1.252, worst 18.20
         *
         * True panel period is 1000/59.936 = 16.6845 ms. The self-paced mean of
         * 16.195 ms is ~3% FASTER than the panel: the grid fires early every
         * slot, walks steadily earlier across the display, and eventually lands
         * just AFTER a blank -- which costs a full extra refresh (49.44 ms).
         * Handing the clock to DXGI snaps the mean onto the panel period exactly
         * (16.684 measured vs 16.6845 expected) and halves the jitter.
         *
         * So on a panel we have measured, we do not imitate the panel with a
         * timer set exactly equal to it -- we bias it SLOW. See the "biased
         * slow" note at the assignment below for why arriving late is safe and
         * arriving early is not.
         *
         * --pace source selects the raw source period for A/B, and the TEARING
         * path still needs a self-imposed clock because nothing else imposes
         * one there.
         */
        if (strstr(cmd, "--pace panel") || strstr(cmd, "--pace source"))
            g_paceToPanel = 1;      /* opt-in A/B only */
        else
            g_paceToPanel = 0;      /* DEFAULT: DXGI owns vsync */
        /*
         * WINDOWED IS THE DEFAULT. Exclusive fullscreen is OFF unless asked
         * for explicitly with -fs.
         *
         * REVERTED 2026-10-01. Making exclusive the default was wrong and it
         * froze the machine: query_display_res() returned a bogus 1440x2560
         * portrait mode instead of the panel's 3440x1440, and
         * SetFullscreenState then switched the display into that garbage
         * mode — white screen, unresponsive desktop.
         *
         * The underlying idea (take DWM out of the presentation path) is still
         * sound, but driving it through a mode change is not something to ship
         * as a default when the mode we would request is not yet proven
         * correct. It stays opt-in and experimental.
         */
        g_exclusive = 0;
        if (strstr(cmd, "-fs")) g_exclusive = 1;
        char *d = strstr(cmd, "--dev ");
        if (d) wantDev = atoi(d + 6);
    }

    /*
     * STREAM MODE (default ON).
     *
     * This box is a 6-core Ryzen 3600 running a game + OBS + NVENC + Camo +
     * VoiceMeeter. When OBS is streaming, our process is a guest. Running the
     * whole process BELOW_NORMAL means the OS scheduler always prefers the
     * game and the encoder over us. Our own latency is unaffected because
     * both of our hot threads block on kernel waits (ReadSample / MsgWait)
     * for ~16ms at a time — they are never CPU-bound, they are wait-bound.
     * Priority only decides who wins when everything wants CPU at once.
     */
    if (g_stream_mode)
        SetPriorityClass(GetCurrentProcess(), BELOW_NORMAL_PRIORITY_CLASS);

    QueryPerformanceFrequency(&g_qpcFreq);
        g_renLast = qpc_now();

        /*
         * High-resolution waitable timer for frame pacing. The default Windows
         * timer granularity is ~15.6ms, which is unusable against a 16.683ms
         * refresh period — it would quantise every deadline to whole ticks and
         * reintroduce exactly the judder we are removing.
         */
        /*
         * PACING SOURCE — this is the fix for the remaining 1.6% phase error.
         *
         * dmDisplayFrequency truncates: this panel is really 59.94 Hz
         * (60000/1001) but the field reads 59, so the old code paced to
         * 16.949 ms against a panel whose true period is 16.683 ms. That
         * mismatch accumulates every frame and is a proven cause of dips.
         *
         * We cannot read the exact fraction on this toolchain: DXGI_MODE_DESC
         * is only in dxgitype.h, IDXGIOutputVtbl in dxgi.h has no
         * GetCurrentDisplayMember at all, and DEVMODEW has no
         * dmDisplayFrequencyFractional. Hand-rolling the vtable by ordinal
         * segfaulted or returned E_INVALIDARG, because these headers predate
         * the methods they are supposed to describe.
         *
         * So we do not need the panel rate at all: what we actually want is to
         * present one frame per SOURCE frame. The source is 60.000 Hz
         * (16.6667 ms), measured directly from the capture callback, and it is
         * within 0.06 Hz of the panel's 59.94 - so 1:1 presentation holds and
         * the residual drift costs one held frame every ~17 s.
         */
        /*
         * PACING PERIOD = the source's SPECIFIED rate, not a measured one.
         *
         * The device negotiates a fixed YUY2 1920x1080 @ 60/1, so 16.6667 ms
         * is a constant of the format, not something to be estimated.
         *
         * Measuring it was tried and rejected: feedback from the measured
         * arrival interval is unstable, because one long upstream gap inflates
         * the mean, which lengthens the period, which lowers the delivered rate
         * and drifts further. Three builds in a row landed on 16.16, 16.66 and
         * 17.98 ms median purely from that feedback. A spec constant cannot
         * drift.
         *
         * This also removes the panel-rate problem outright: dmDisplayFrequency
         * truncates 59.94 to 59, and pacing from that integer was a systematic
         * 1.6% phase error. We now pace from the source, which is within
         * 0.06 Hz of the panel, so presentation stays 1:1.
         */
        g_presTimer = CreateWaitableTimerExW(NULL, NULL,
            CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
        if (!g_presTimer)   /* pre-1803 fallback */
            g_presTimer = CreateWaitableTimerExW(NULL, NULL, 0, TIMER_ALL_ACCESS);
        /*
         * Load the cylinder. Every hot-path constant is now DETECTED, and the
         * negotiated media type feeds it, so the pacing period comes from the
         * source rate Media Foundation actually agreed to rather than a literal
         * typed into this file.
         */
        g_nextPres = qpc_now() + g_presPeriodMs / 1000.0;
        if (!g_tear && g_verbose)
            fprintf(stderr, "presentation clock: VSync (compositor-paced); "
                            "source %.3f Hz on panel %.3f Hz -- surplus frames "
                            "will be DROPPED, never held\n",
                    wubu_rev_get(g_rev, WUBU_CH_SOURCE_HZ, NULL),
                    wubu_rev_get(g_rev, WUBU_CH_PANEL_HZ, NULL));
        g_telem = wubu_telem_create(0);
        g_telemT0 = qpc_now();
        if (g_csvEvery > 0) {
            HANDLE w = CreateThread(NULL, 0, telemetry_writer, NULL, 0, NULL);
            if (w) CloseHandle(w);
        }

            /*
             * Repeat or drop? Compare the panel period against the source period.
             * Source is negotiated at exactly 60 fps (16.667 ms).
             *   panel faster than source -> repeat each frame to fill every slot
             *   panel slower than source -> we must drop, or presents queue unbounded
             */
            {
                const double srcPeriod = 1000.0 / 60.0;
                /* With no known period (0.0, meaning the panel read failed) we
                   must not compare: everything is "faster than source". Repeating
                   every frame is the safe direction, and the tearing path is
                   already forced in that case. */
                g_repeat = (g_presPeriodMs <= 0.0 || g_presPeriodMs < srcPeriod) ? 1 : 0;
            }
            if (g_verbose) {
                if (g_presPeriodMs > 0.0)
                    fprintf(stderr, "pacing to %.4f ms/frame (%.3f Hz)  src 60.000 Hz  repeat=%d\n",
                            g_presPeriodMs, 1000.0 / g_presPeriodMs, g_repeat);
                else
                    fprintf(stderr, "pacing: PERIOD UNKNOWN (panel read failed); "
                                    "tearing path, repeat=%d\n", g_repeat);
            }

    WNDCLASSEX wc = {sizeof(wc)};
    wc.style = CS_HREDRAW|CS_VREDRAW;
    wc.lpfnWndProc = WndProc;
    wc.hInstance = hi;
    wc.hCursor = LoadCursor(0, IDC_ARROW);
    wc.lpszClassName = TEXT("WBC2");
    RegisterClassEx(&wc);

    /*
     * The display-topology module is created BEFORE the window exists, because
     * it has no window dependency -- the reverse was the original defect: panel
     * detection needed an HWND, which did not exist yet, so it silently fell
     * back to a neighbour monitor.
     */
    g_panel = wubu_panel_create();
    if (g_panel) wubu_panel_set_verbose(g_panel, g_verbose);

    /*
     * PLACE THE WINDOW ON THE DISPLAY THE USER IS LOOKING AT, not at a
     * hardcoded negative offset. The old coordinates (-1440,-512) put the
     * preview on a portrait display to the left of the primary, which is how
     * the app ended up pacing against 120 Hz while the user watched a 59 Hz
     * panel. Startup placement is now decided by the same rule as F-time
     * placement, so both paths agree.
     */
    {
        POINT ctr = { 0, 0 };
        GetCursorPos(&ctr);
        HMONITOR mon = MonitorFromPoint(ctr, MONITOR_DEFAULTTOPRIMARY);
        MONITORINFO mi = { sizeof(mi) };
        int wx = 100, wy = 100;
        if (GetMonitorInfo(mon, &mi)) {
            int mw = mi.rcMonitor.right - mi.rcMonitor.left;
            int mh = mi.rcMonitor.bottom - mi.rcMonitor.top;
            int ww = (mw > 1400) ? 1280 : mw;
            int wh = (mh > 820)  ? 720  : mh;
            wx = mi.rcMonitor.left + (mw - ww) / 2;
            wy = mi.rcMonitor.top  + (mh - wh) / 2;
        }
        /*
         * Fullscreen at CREATE time when --fs was given, so the very first swapchain is
         * already borderless over the monitor. Doing it later re-creates the chain after
         * a few frames of composited window, and the flip-model path cannot engage at all
         * while a caption and border are present.
         */
        DWORD style = WS_OVERLAPPEDWINDOW | WS_VISIBLE;
        int fx = wx, fy = wy, fw = 1280, fh = 720;
        if (g_startFS && GetMonitorInfo(mon, &mi)) {
            style = WS_POPUP | WS_VISIBLE;
            fx = mi.rcMonitor.left; fy = mi.rcMonitor.top;
            fw = mi.rcMonitor.right - mi.rcMonitor.left;
            fh = mi.rcMonitor.bottom - mi.rcMonitor.top;
            fprintf(stderr, "start: fullscreen %dx%d (independent flip; VRR can engage)\n", fw, fh);
        }
        g_hwnd = CreateWindowEx(0, TEXT("WBC2"), TEXT("WuBuCapture - F fs, ESC quit"),
            style, fx, fy, fw, fh,
            0, 0, hi, 0);
    }

    CoInitializeEx(0, COINIT_APARTMENTTHREADED);
    EnumDevices();

    /* Find default device (2nd USB3 Video = PS5) */
    int defaultDev = -1;
    int usbIdx = 0;
    for (UINT32 i = 0; i < g_devCount; i++) {
        if (g_devNames[i] && wcsstr(g_devNames[i], L"USB3 Video")) {
            if (usbIdx++ == 1) { defaultDev = i; break; }
        }
    }
    if (defaultDev < 0) defaultDev = (g_devCount > 0) ? 0 : -1;
    if (wantDev >= 0 && wantDev < (int)g_devCount) defaultDev = wantDev;

    if (FAILED(InitD3D11())) { fprintf(stderr,"D3D11\n"); return 1; }
    if (defaultDev >= 0)
        InitMF(defaultDev);
    else {
        fprintf(stderr,"No capture device found\n");
        return 1;
    }

    /*
     * THREAD PRIORITY — THIS MATTERS FOR THE WHOLE MACHINE.
     *
     * We previously used THREAD_PRIORITY_TIME_CRITICAL (base priority 15).
     * Microsoft documents that any thread above base priority 11 "interferes
     * with the normal operation of the operating system". OBS and its NVENC
     * feed run at the default base priority 8, so a time-critical capture
     * thread literally PREEMPTS the encoder and produces "encoding overloaded"
     * plus random dropped frames in the stream.
     *
     * ABOVE_NORMAL (10) is the highest level that still yields to OBS.
     * Latency cost vs time-critical is unmeasurable at 60fps because the
     * thread is blocked in ReadSample ~98% of the time anyway.
     */
    HANDLE hCap = CreateThread(0, 0, CaptureThread, 0, 0, 0);
    SetThreadPriority(hCap, THREAD_PRIORITY_ABOVE_NORMAL);
    /* The main loop also does the memcpy upload — keep it out of OBS's way. */
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);

    while (g_running) {
            /*
             * Pace to the panel clock instead of to frame arrival. We wake on the
             * next present deadline, then present the NEWEST captured frame if one
             * arrived since the last tick. If the capture thread has not produced
             * anything new we deliberately skip the present rather than re-show a
             * stale frame — a duplicate held for a full refresh is exactly the
             * "frozen for one frame" judder we are eliminating.
             */
            enter_mmcss();

        /* Loaded lazily on the first loop iteration instead: the panel chamber
               needs a real HWND, and this init block runs BEFORE CreateWindowEx. */
            if (!g_revLoaded && g_hwnd) {
                g_revLoaded = 1;
                wubu_rev_verbose = g_verbose;
            g_rev = wubu_rev_create();
                wubu_rev_load(g_rev, g_hwnd,
                              g_negotiatedFps > 1.0 ? g_negotiatedFps : 0.0,
                              g_negotiatedW, g_negotiatedH);

                {
                /*
                 * The PANEL TRUTH comes from wubu_panel now, and it is
                 * re-resolved against the window's real position. The revolver's
                 * own panel_hz chamber still exists for the pacing math, but the
                 * value that decides the Present() sync interval is the one we
                 * just measured ourselves -- and if the two disagree, the panel
                 * module wins and says so, because a second reader is exactly
                 * how this bug got misdiagnosed twice.
                 */
                relock_target_panel(FALSE);

                double src_ms = wubu_rev_get(g_rev, WUBU_CH_PACING_MS, NULL);
                double pan_ms = wubu_rev_get(g_rev, WUBU_CH_PANEL_PERIOD_MS, NULL);
                /* The MEASURED-source re-lock lives in the main loop, not here.
                   This block is one-shot init (guarded by !g_revLoaded) and runs
                   before a single capture frame has arrived, so g_capIvN is 0 and
                   any measurement taken here would be meaningless. v20 logged its
                   lock after warmup, which is why it worked there. */
                if (g_measuredSrcMs > 0.0) src_ms = g_measuredSrcMs;
                if (g_targetHz > 0.0) {
                    double revHz = wubu_rev_get(g_rev, WUBU_CH_PANEL_HZ, NULL);
                    if (fabs(revHz - g_targetHz) > 0.5)
                        fprintf(stderr, "NOTE: revolver panel_hz %.0f disagrees with the "
                                        "measured %0.f Hz; using the measured value.\n",
                                revHz, g_targetHz);
                    pan_ms = 1000.0 / g_targetHz;
                }
                /*
                 * THE TRUE REFRESH RATE. g_targetHz is derived from
                 * EnumDisplaySettings' INTEGER dmDisplayFrequency, which reports
                 * 59 for this panel. The panel actually runs 59936/1000 =
                 * 59.936 Hz (measured; see src/probe_qdc.c). Pacing to 59 means
                 * a 16.9492 ms period against a real 16.6845 ms one: 0.2658 ms
                 * of error per slot, which accumulates into a fully missed
                 * blank every ~63 slots, i.e. a hitch about once per second,
                 * forever. The fractional DEVMODE field is unreadable on this
                 * toolchain (proven by src/devfreq_diag.c: dmSize clipped to
                 * 188, poison bytes past the struct untouched), so the rate has
                 * to come from QueryDisplayConfig's exact DISPLAYCONFIG_RATIONAL.
                 *
                 * If the read fails we KEEP the integer value and say so out
                 * loud. Substituting a remembered 59.94 or 16.6833 would be
                 * inventing a measurement, which is how this got wrong twice.
                 */
                unsigned qn = 0, qd = 0;
                double trueHz = wubu_qdc_refresh_hz(g_hwnd, &qn, &qd);
                if (trueHz > 0.0) {
                    g_panelHzTrue = trueHz;
                    pan_ms = 1000.0 / trueHz;   /* measured, e.g. 16.6845 ms */
                } else {
                    /*
                     * FAIL SAFE, DO NOT PACE. Previously this fell back to the
                     * truncated integer field, which is precisely the defect that
                     * caused the hitches: 59 Hz is not a rate this panel runs at,
                     * and pacing to it accumulates ~0.26 ms of error per slot into
                     * a missed blank about once a second, forever.
                     *
                     * A wrong clock is worse than no clock. With no grid the
                     * compositor's vsync IS the clock -- it cannot drift from the
                     * panel, because it IS the panel. So the honest unknown here
                     * degrades to "let Windows pace", not to "guess a number".
                     *
                     * Refusing to invent a rate is the whole point of this module.
                     */
                    g_panelHzTrue = 0.0;
                    pan_ms = 0.0;
                    fprintf(stderr,
                            "WARNING: true refresh rate unresolved (QueryDisplayConfig "
                            "failed). NOT pacing to the panel -- letting the compositor\n"
                            "         own vsync. The integer field says %0.f Hz, which is\n"
                            "         truncated and would drift ~0.26 ms per slot.\n",
                            g_targetHz);
                    g_paceToPanel = 0;
                }

                /*
                 * SYNC INTERVAL MUST COME FROM THE SAME RATE AS pan_ms.
                 *
                 * This was a real bug, measured: g_syncInterval was computed in
                 * relock_target_panel() from the TRUNCATED integer rate, while
                 * pan_ms here comes from the TRUE rational. On a 120 Hz portrait
                 * panel that gave
                 *
                 *     pan_ms  = 1000/59.936 = 16.6845   (a 60 Hz panel!)
                 *     iv      = 120/60       = 2
                 *     grid    = 16.6845 * 2  = 33.3689 ms
                 *
                 * i.e. two DIFFERENT displays' numbers multiplied together, and
                 * the app ran at half rate forever: measured mean 33.32 ms across
                 * 11 consecutive trials, 1202 samples each. That is the
                 * regression versus v20, which paces to the measured SOURCE.
                 *
                 * Deriving both from one rate makes that class of error
                 * impossible: if the interval came from the 59.936 panel it is 1,
                 * and 16.6845 * 1 is a real period.
                 */
                if (g_paceToPanel && g_panelHzTrue > 0.0) {
                    double src = (g_negotiatedFps > 1.0) ? g_negotiatedFps : 60.0;
                    g_syncInterval = wubu_panel_sync_interval_exact(src, g_panelHzTrue);
                }
                if (g_verbose)
                    fprintf(stderr, "panel true refresh: %s  [integer field said %u Hz]\n",
                            g_panelHzTrue > 0.0 ? "resolved" : "UNRESOLVED",
                            (unsigned)g_targetHz);
                if (g_verbose && g_panelHzTrue > 0.0)
                    fprintf(stderr, "  rational %u/%u = %.4f Hz = %.4f ms\n",
                            qn, qd, g_panelHzTrue, pan_ms);

                /*
                 * ── WHICH CLOCK DRIVES US ───────────────────────────────────
                 *
                 * The v43 experiment removed the self-pacer entirely and looked
                 * worse (77 dips/min). Re-running the SAME config gave 40.3, so
                 * that number was an outlier, and the theory written here at the
                 * time ("two clocks fight") was never actually supported.
                 *
                 * What the clean trials DO show, 6 x 40 s each, noise band 1.5:
                 *   grid on the TRUE panel period : 1.5-3.0 dips/min, sd ~0.72
                 *   no grid at all               : cannot be told apart from the
                 *                                      above, within noise
                 *
                 * So the self-pacer is not the fix either -- using the TRUE rate
                 * is (see above; 37 -> 1.5 dips/min). We keep --pace panel as the
                 * default because it is the measured-best configuration and it
                 * phase-locks submission to the blank, which is what lets the
                 * compositor interleave cleanly. But do not reintroduce the old
                 * claim that removing it is catastrophic: that was one bad run.
                 *
                 * Only the TEARING path truly needs a self-imposed clock, because
                 * nothing else imposes one there.
                 */
                if (g_tear) {
                    /* Nothing else imposes a frame clock here, so we must.
                       Use the SOURCE period: we are free-running, and pacing to a
                       panel rate would be pacing a free-run to a display. */
                    g_presPeriodMs = src_ms;
                } else if (g_paceToPanel) {
                    /*
                     * SELF-PACED: PERIOD MUST BE FASTER THAN THE PANEL, NOT SLOWER.
                     *
                     * I had this backwards at first and the +1%-slow experiment (v56)
                     * was built on the error. Getting the sign right:
                     *
                     *   grid FASTER than panel (v20: 16.5970, v59: 16.6438 vs
                     *   16.6845) -> we reach the wait a little BEFORE the blank, and
                     *   Present(g_swap, 1, 0) blocks the small remainder. The frame
                     *   is handed over exactly at the blank. Self-correcting.
                     *
                     *   grid SLOWER than panel (v54: 16.6845 = exactly equal;
                     *   v56: 16.8513 = +1%) -> we reach the wait AFTER the blank has
                     *   already gone by, so the frame misses it entirely and waits a
                     *   FULL extra refresh. This is the 33-50 ms dip. Worse still,
                     *   the gap only grows as the drift accumulates.
                     *
                     * So the bias must be < 1, and the "+1% slow" comment that used
                     * to sit here was exactly backwards. The measured-source re-lock
                     * is what actually supplies the correct sub-panel period, since
                     * a real capture device's delivered interval is naturally a hair
                     * under the panel's.
                     *
                     * Note the pacer can still wake early on its own (v54 posted a
                     * 16.195 mean against a 16.6845 request), which is the other half
                     * of why self-pacing is A/B-only and DXGI owns vsync by default.
                     */
                    /* Period is used as measured; see the re-lock below. If the
                       source measurement is unavailable, fall back to the panel
                       period rather than inventing a margin. */
                    g_presPeriodMs = pan_ms * (double)(g_syncInterval ? g_syncInterval : 1);
                } else if (g_syncInterval == 0 && g_measuredSrcMs > 0.0) {
                    /*
                     * NO EVEN PANEL CADENCE -> THE SOURCE OWNS THE CLOCK.
                     *
                     * 60.000 fps on the 99.982 Hz primary is 1.667 panels per frame,
                     * so wubu_panel_sync_interval() correctly returns 0 and DXGI has
                     * no even cadence to give us. The source interval is the only
                     * clock that can pace this correctly: wait 16.667 ms, submit once,
                     * and let DWM hold or drop the surplus panel slots.
                     *
                     * This branch used to be an unconditional
                     * `else { g_presPeriodMs = 0.0; }`, which ran EVERY iteration and
                     * wiped the grid the measured-source re-lock had just armed --
                     * so the arming had no effect and the presents ran unthrottled
                     * (measured interval collapsed to 0.000 ms, 2.6M presents/sec).
                     * That is why the source-owned clock appeared to do nothing.
                     */
                    g_presPeriodMs = g_measuredSrcMs;
                } else {
                    /* DXGI owns vsync on an evenly-divisible pairing: no grid. */
                    g_presPeriodMs = 0.0;
                }

                if (g_verbose)
                    fprintf(stderr, "pace authority: %s  %.4f ms  (sync interval %u, "
                                    "panel true %.4f Hz)\n",
                            g_tear ? "SOURCE (tearing, self-paced)"
                                   : (g_paceToPanel ? "PANEL (self-paced to true rate)"
                                                     : "COMPOSITOR (Present blocks to vblank)"),
                            g_presPeriodMs, g_syncInterval, g_panelHzTrue);
            }
                g_revSpinTailMs  = wubu_rev_get(g_rev, WUBU_CH_SPIN_TAIL_MS, NULL);
                g_warmupTarget   = wubu_rev_get_u(g_rev, WUBU_CH_WARMUP_FRAMES);
                g_dipThresholdMs = wubu_rev_get(g_rev, WUBU_CH_LAT_WARN_MS, NULL);
                if (g_csvEvery <= 0)
                    g_csvEvery = (long)wubu_rev_get(g_rev, WUBU_CH_EXPORT_SEC, NULL);

                if (g_verbose) {
                    char dump[1024];
                    wubu_rev_dump(g_rev, dump, sizeof dump);
                    fprintf(stderr, "revolver chambers:\n%s", dump);
                }
            }


            /*
             * WARM-UP GATE.
             *
             * Hold off presenting until the pipeline has actually produced
             * g_warmupTarget CAPTURED FRAMES, then arm telemetry and fall
             * through and present normally.
             *
             * Two bugs lived here and both showed up as dips at t=1.4-10 s:
             *  - the condition was INVERTED. It gated only once capFrames had
             *    already reached the target, which meant we skipped presenting
             *    during init and then began recording exactly as the transient
             *    was still settling.
             *  - it counted loop ITERATIONS rather than frames. With no Present
             *    during warm-up the loop spins fast, so 90 iterations took
             *    ~0.1 s instead of the intended ~1.5 s.
             */
            if (!g_warmupDone) {
                if ((LONG)g_capFrames < (LONG)g_warmupTarget) {
                    /*
                     * Still settling: do not present -- but DO pump messages.
                     *
                     * This branch used to `continue` straight out of the loop.
                     * Nothing pumped the window queue while we waited for the
                     * capture device to start, so if the card was slow (or held
                     * by another process) the loop spun for seconds with no
                     * message handling and Windows repainted the window as
                     * "(Not Responding)" -- observed during this session when OBS
                     * held the device. A capture stall must never look like a
                     * hung application.
                     *
                     * Sleep(1) rather than a spin: we are waiting on a device,
                     * not on a deadline, and burning a core here steals
                     * scheduling from the capture thread we are waiting for.
                     */
                    MSG wm;
                    while (PeekMessage(&wm, 0, 0, 0, PM_REMOVE)) {
                        TranslateMessage(&wm);
                        DispatchMessage(&wm);
                    }
                    Sleep(1);
                    continue;                 /* still settling: do not present */
                }
                g_lastPresT = 0.0;            /* drop the startup gap           */
                g_lastAge  = 0.0;
                wubu_telem_clear(g_telem);    /* ring starts at steady state    */
                g_warmupDone = 1;
                g_telemT0 = qpc_now();
                g_csvNext = g_telemT0 + (g_csvEvery > 0 ? g_csvEvery : 1e9);
                if (g_verbose) fprintf(stderr, "warmup done after %ld frames, "
                                               "telemetry armed\n", (long)g_capFrames);
            }

            double nowT = qpc_now();
                        /* Telemetry is recorded at the PRESENT site (see "ONE TELEMETRY ROW PER
                                       PRESENT" below), where do_present is known and the clock is fresh. */

            /* Periodic CSV export for offline analysis (graphs, percentiles). */
            if (g_csvEvery > 0 && nowT >= g_csvNext) {
                g_csvNext = nowT + g_csvEvery;
                wubu_telem_export_csv(g_telem, "wubu_telemetry.csv");
            }

            /*
             * Our QPC pacer exists ONLY for the tearing path, where nothing else
             * imposes a frame clock. Under vsync, Present(1) already blocks until
             * the panel refresh; pacing on top of that would double-throttle the
             * loop to 30 fps (two 16.67 ms periods per 33.3 ms refresh) and
             * manufacture its own judder. So the compositor owns the clock.
             */
            /*
             * WHO OWNS THE CLOCK. Exactly one, always.
             *
             * If g_presPeriodMs > 0 then OUR GRID owns it and we must actually
             * wait on it, because Present is called with SyncInterval 0 in that
             * mode (see the double-block note at the Present call). Skipping the
             * wait while presenting unthrottled was measured at mean 0.283 ms
             * -- a 3500 fps busy loop that presents the same buffer thousands of
             * times per frame period.
             *
             * If g_presPeriodMs == 0 then DXGI owns it: we present with the
             * interval and Present blocks to the blank, so no waiting is needed
             * (and waiting too would double-throttle, which is what the older
             * comment here was warning about -- correctly, for the case where the
             * grid was set but NOT enforced).
             */
            /*
             * THE GRID MUST PACE PRESENTS, NOT LOOP ITERATIONS.
             *
             * This loop is a free-running panel-slot loop: it iterates once per vsync,
             * so on the 99.982 Hz primary it comes round ~100 times a second. But the
             * grid period is the SOURCE interval, 16.667 ms. Waiting at the top of the
             * loop therefore sleeps on whichever iterations happen to fall on the
             * grid, and the iterations in between run free -- so the present interval
             * came out at 1.190 ms mean instead of 16.667, with the work spread across
             * ~14 skipped slots per present.
             *
             * When we own the clock the wait belongs immediately before the Present,
             * not at the top of the iteration: that is what makes the cadence a
             * property of the frames we actually show. So the top-of-loop wait is
             * skipped in that case, and wait_until_pres() is called at the present
             * site instead (see the "GRID Paces the Present" note there).
             *
             * When DXGI owns vsync there is no grid and no wait at all. And when
             * the SOURCE owns the clock (the 60 fps on 100 Hz case) the wait has
             * already been done at the present site. So the top-of-loop wait
             * applies only to the TEARING path, which has no present site wait.
             */
            /*
             * ── THE ONLY WAIT IN THE LOOP: BLOCK UNTIL A FRAME IS HERE ────
             *
             * This replaces a software frame-pacing grid that slept to an absolute
             * QPC deadline at the top of EVERY iteration. That grid was measured
             * (2026-12-03, HP ENVY 34 @ 59.936 Hz, 1080p60 source) to add
             * mean 7.7 ms / p95 14.8 ms of FRAME AGE before the frame was even
             * drawn -- which is exactly the arithmetic of "wait for the next slot":
             * a frame arriving just after a deadline waits ~a whole period, one
             * arriving just before it waits ~nothing, so the mean is half a period
             * (8.3 ms) plus our own upload/draw time. That number IS the latency
             * the user compares against OBS, and it is ours, not the card's.
             *
             * A grid cannot be right here anyway: the capture device's clock and
             * the display's blank are independent, so any fixed period presents a
             * frame at an arbitrary phase inside the refresh. With tearing on that
             * is a tear line crawling through the picture; with a sync interval it
             * is a missed blank every time the phase drifts past.
             *
             * So: no grid in the hot path. Block on the capture thread's own event
             * and let the DISPLAY's blank decide when the frame is shown.
             *   - BLANK mode (default): Present(1) below blocks to the next blank,
             *     so the swap lands inside a blank and there is no tear at all.
             *   - TEAR mode (--tear): present the instant it arrives, zero wait;
             *     tears unless the panel does VRR.
             *
             * The timeout is a liveness guard, not a pacer: if the source stalls
             * we must still pump messages or Windows marks the window
             * "Not Responding" and paints it white -- which is exactly what a
             * capture device held by another process did during this session.
             */
            {
                HANDLE waits[1] = { g_frameEvent };
                MsgWaitForMultipleObjectsEx(1, waits, 8,
                                            QS_ALLINPUT | QS_POSTMESSAGE,
                                            MWMO_INPUTAVAILABLE);
            }

            /*
             * RE-LOCK THE SELF-PACER TO THE MEASURED SOURCE (restored from v20).
             *
             * This is the single most important difference between the clean v20
             * and every build after it. v20 logged, at runtime:
             *
             *     pacing locked to measured SOURCE 16.5970 ms (60.252 Hz)
             *
             * It measured the interval frames ACTUALLY arrive at and retuned its
             * grid to that, instead of trusting the nominal 60.000 forever. The
             * measured value is ~0.5% SLOWER than the panel's 16.6845 ms, so the
             * grid lands LATE relative to the blank, and a late frame only waits a
             * little for the next blank -- it can never MISS one. That is why v20
             * holds 0.0 dips/min with an 18.20 ms worst gap.
             *
             * The nominal 60.000 is a request, not a measurement: the capture
             * device has its own clock and MF adds jitter on top.
             *
             * Gating: only after a real warmup, only ONCE (g_periodLocked), and
             * only if within 10% of nominal -- a wildly different value means the
             * source is not running, and pacing to a nonsense interval is worse
             * than pacing to the nominal one.
             */
            /*
             * Gate on a warmup that the loop can actually REACH.
             *
             * This was `g_capIvN > 120` and it never fired: the present-gated loop
             * iterates far faster than the capture thread delivers frames, so
             * g_capIvN crawled 90 -> 101 while the loop spun ~400 times, and
             * g_measuredSrcMs stayed 0.0 forever. Nothing downstream could work.
             *
             * 32 frames is ~0.53 s at 60 fps: long enough for the p50 of the ring
             * to be representative (LAT_N is 512, so 32 samples is well inside it)
             * and short enough to arm promptly.
             */
            if (!g_periodLocked && g_capIvN >= 32) {
                LONG cn = g_capIvN; if (cn > LAT_N) cn = LAT_N;
                /*
                 * THE PERIOD MUST BE THE MEAN, NOT THE p50.
                 *
                 * A frame period is a RATE quantity: the only unbiased estimate is
                 * total time over frames, i.e. the arithmetic mean of the intervals.
                 * Media Foundation delivers samples in batches, so the interval
                 * distribution is skewed. Measured on a genuinely 60.000 fps stream:
                 * p50 = 16.30 ms, mean ~16.67 ms. The p50 is 2.2% SHORT.
                 *
                 * A grid 2.2% faster than the source never actually reaches its
                 * deadline -- it is always already in the past -- so the pacer
                 * silently stops pacing and the loop presents the same picture twice.
                 * That is exactly the 61.3-62.4 fps we measured for a 60 fps source.
                 * p50 was used here only because this file has no median helper; the
                 * statistic itself was the bug.
                 */
                double meas = wubu_stat_mean(g_capIv, cn);
                double p50  = wubu_stat_percentile(g_capIv, cn, 0.50);
                double nominal = 1000.0 / ((g_negotiatedFps > 1.0) ? g_negotiatedFps : 60.0);
                if (meas > 0.5 && fabs(meas - nominal) / nominal < 0.10) {
                    g_measuredSrcMs = meas;
                    /* Only the SOURCE-paced path uses this; a panel-paced grid is
                       pinned to the panel and must not be retimed off the source.
                       And with an EVEN integer cadence we deliberately have no grid
                       at all (present on arrival), so do not resurrect one here. */
                    if (g_tear && g_syncInterval == 0 && g_presPeriodMs > 0.0) g_presPeriodMs = meas;
                    /*
                     * Also arm the grid here when NO EVEN PANEL CADENCE EXISTS.
                     * 60.000 fps on the 99.982 Hz primary is 1.667 panels per frame,
                     * so there is no integer sync interval and DXGI cannot be
                     * trusted to space the presents. The source must own the clock
                     * in that case (see the "SOURCE MUST OWN THE CLOCK" note at the
                     * present site). Arming it HERE -- after warmup, when the
                     * measurement exists, and before this iteration's own wait --
                     * is the only point where the deadline can be laid down
                     * correctly.
                     */
                    if (!g_tear && g_syncInterval == 0 && g_presPeriodMs <= 0.0) {
                        g_presPeriodMs = meas;
                        g_nextPres = qpc_now() + g_presPeriodMs / 1000.0;
                        if (g_verbose)
                            fprintf(stderr, "no even panel cadence (%.3f Hz panel / "
                                            "%.3f Hz source); SOURCE owns the clock at "
                                            "%.4f ms, Present(0), surplus slots to DWM\n",
                                    g_targetHz, g_negotiatedFps, g_presPeriodMs);
                    }
                    g_periodLocked = 1;
                    if (g_verbose)
                        fprintf(stderr, "pacing locked to measured SOURCE "
                                        "%.4f ms mean (%.3f Hz)  [p50 %.4f ms would be "
                                        "%.2f%% short]\n",
                                meas, 1000.0 / meas, p50,
                                100.0 * (p50 - meas) / meas);
                } else if (g_verbose) {
                    fprintf(stderr, "measured source %.4f ms unusable "
                                    "(nominal %.4f); keeping nominal pacing\n",
                            meas, nominal);
                }
            }

            /*
             * PER-ITERATION CLOCK AUTHORITY.
             *
             * The block in the init path decides this once, before any capture
             * frame has arrived, so g_measuredSrcMs is still 0.0 there and the
             * source-owned branch could never fire -- which is exactly why
             * `per=0.0000` at the present site no matter what the init block
             * decided. The decision that matters has to be re-made here, every
             * iteration, now that the measurement exists.
             *
             * Precedence, and only one clock may ever be active:
             *   0. frame-latency waitable -> nothing here; the wait blocks at Present
             *   1. tearing                -> SOURCE period (nothing else paces it)
             *   2. even panel cadence     -> nothing; DXGI owns vsync
             *   3. no even panel cadence  -> SOURCE period, measured
             */
            /*
             * CLOCK AUTHORITY, RE-DECIDED EVERY ITERATION. Exactly one clock.
             *
             *   default              g_presPeriodMs == 0 -> the BLANK paces us:
             *                        Present(sync interval) blocks until the next
             *                        refresh, so the swap lands inside a blank and
             *                        there is no tear. No software grid exists, so
             *                        nothing can add "wait for the next slot" age.
             *   --tear               g_presPeriodMs == 0 -> present on arrival with
             *                        SyncInterval 0 + ALLOW_TEARING. Zero added
             *                        wait; tears unless the panel does VRR.
             *   --pace source|panel  g_presPeriodMs >  0 -> our QPC grid paces us.
             *                        A/B / forensics only (see the v20 note above);
             *                        measured to add ~half a period of frame age.
             */
            if (g_paceToPanel) {
                double useHz = (g_panelHzTrue > 1.0) ? g_panelHzTrue : g_targetHz;
                if (g_syncInterval && useHz > 1.0)
                    g_presPeriodMs = (1000.0 / useHz) * (double)g_syncInterval;
                else
                    g_presPeriodMs = g_measuredSrcMs > 0.0
                        ? g_measuredSrcMs
                        : 1000.0 / ((g_negotiatedFps > 1.0) ? g_negotiatedFps : 60.0);
            } else {
                g_presPeriodMs = 0.0;
            }

            /*
             * RE-LOCK IF THE WINDOW CHANGED MONITOR.
             *
             * F (fullscreen) re-locks, but a plain window DRAG does not -- and the
             * window can end up on a different display than the one we locked at
             * startup. Measured: the app locked DISPLAY24 (1440x2560, 120 Hz, 2:1
             * EVEN) at launch, then the window sat at (1080,360)-(2360,1080) which
             * is DISPLAY22 (99.982 Hz). So it was pacing to 120 Hz while displaying
             * on a 99.982 Hz panel: the wrong rate, on the wrong display, with no
             * warning. It still read 60 fps, which is exactly why this is easy to
             * miss -- the cadence looks plausible either way.
             *
             * Cost is one MonitorFromWindow per iteration, which is a cheap call,
             * and the lock only fires on an actual change. Compare the HMONITOR
             * rather than the rate: two displays can share a rate, and the rate is
             * not what decides where the pixels go.
             */
            if (g_hwnd) {
                HMONITOR monNow = MonitorFromWindow(g_hwnd, MONITOR_DEFAULTTOPRIMARY);
                if (monNow && monNow != g_lockedMon) {
                    if (g_verbose)
                        fprintf(stderr, "window moved to a different monitor; "
                                        "re-locking cadence to it\n");
                    relock_target_panel(FALSE);
                    g_lockedMon = monNow;
                }
            }

            /* Pump any window messages that piled up while we slept. */
            MSG msg;
            while (PeekMessage(&msg, 0, 0, 0, PM_REMOVE)) {
                TranslateMessage(&msg);
                DispatchMessage(&msg);
            }

            if (g_needResize) ResizeSwapChain(g_winW, g_winH);

            LONG ri = g_rdIdx;
                    static LONG lastRi = -1;
                    int haveNew = (ri != lastRi);
                    if (haveNew) {
                        lastRi = ri;
                        /*
                         * WAIT FOR THE SWAP CHAIN **BEFORE** RENDERING.
                         *
                         * This is the whole DXGI 1.3 pattern, and the reason it is
                         * here and not at Present: a flip chain holds one frame in
                         * its present queue, so Present cannot return until the
                         * PREVIOUS frame has been retired by a refresh. Without
                         * this wait the measured shape is
                         *     age at draw 7.0 ms -> age at Present-return 23.4 ms
                         * i.e. 16.4 ms spent inside Present, with the frame we just
                         * built already stale by that much.
                         *
                         * Waiting first means the upload+draw happen at the moment
                         * the system can actually take a frame, so the pixels that
                         * go on screen were captured as recently as possible and
                         * Present returns immediately.
                         *
                         * TIMEOUT: 200 ms is not a period and must not become one;
                         * it only stops a lost wake-up from hanging the viewer.
                         * !g_tear: in tear mode presents retire at once, the object
                         * stays signalled, so waiting there is a no-op at best and
                         * the historical 3871 fps free-run at worst.
                         */
                        if (!g_tear && g_latWait)
                            WaitForSingleObjectEx(g_latWait, 200, TRUE);

                        double age = (qpc_now() - g_bufT[ri]) * 1000.0;
                        /* TEMP SEGMENT TRACE (gen work): where does the wall time go? */
                        LARGE_INTEGER _lt0, _lt1;
                        QueryPerformanceCounter(&_lt0);
                        /* Guard the very first frames: g_bufT can still be 0
                           there, which yields an absurd 7e8 ms and poisons the
                           percentiles. */
                        g_lastAge = (age > 0.0 && age < 1000.0) ? age : 0.0;
                        LONG k = (InterlockedIncrement(&g_latN) - 1) & (LAT_N - 1);
                        g_lat[k] = age;
                        /* g_bufT holds QPC SECONDS; wubu_vk_frame's contract is ms. */
                        /*
                         * Is the bursty arrival the card, or us?
                         *
                         * This loop runs on the CAPTURE thread and calls RenderFrame
                         * synchronously, so Media Foundation cannot hand over frame N+1
                         * until our GPU work for frame N is done. If render time is the
                         * jitter, this log shows gaps that track renderMs; if the card is
                         * uneven, gaps stay bursty while renderMs stays small and flat.
                         */
                        double tR0 = qpc_now();
                        /* Tell the presenter whether this frame carries a new picture.
                           grid_wait() holds repeats instead of presenting them, so the
                           one-drop-per-second the bucket used to take out of the stream
                           comes out of the card's clock slack instead of motion. */
                        if (g_vkctx) wubu_vk_source_dup(g_vkctx, (int)g_bufDup[ri]);
                        RenderFrame(g_bufs[ri], g_bufT[ri] * 1000.0);
                        if (g_stampLog) {
                            static FILE *sf = NULL;
                            static double lastStamp, lastGap;
                            if (!sf) { sf = fopen("build/runs/stamps.csv", "w");
                                       if (sf) fprintf(sf, "arrivalMs,gap,renderMs,presentMs\n"); }
                            double st = g_bufT[ri] * 1000.0;
                            lastGap = (lastStamp > 0.0) ? st - lastStamp : 0.0;
                            lastStamp = st;
                            /* presentMs is when the frame actually reached the swapchain;
                               arrivalMs is when the card handed it to us. The pair separates
                               "the card was late" from "we held a frame". */
                            if (sf) { fprintf(sf, "%.4f,%.4f,%.4f,%.4f\n",
                                              st, lastGap, (qpc_now() - tR0) * 1000.0,
                                              qpc_now() * 1000.0); fflush(sf); }
                        }
                        {
                            static int _tr = 0;
                            QueryPerformanceCounter(&_lt1);
                            LARGE_INTEGER _fq; QueryPerformanceFrequency(&_fq);
                            if (g_vk_gen && _tr < 20) {
                                _tr++;
                                fprintf(stderr, "loop[%d]: render %.2fms age %.1fms\n", _tr,
                                        (double)(_lt1.QuadPart - _lt0.QuadPart) * 1000.0 / (double)_fq.QuadPart, age);
                            }
                        }
                        InterlockedIncrement(&g_renFrames);
                    } else if (!g_repeat) {
                        InterlockedIncrement(&g_dupRenders);
                    }
                    /*
                     * Present on EVERY panel slot. When the source is slower than the
                     * panel we deliberately re-present the same texture: an even 10ms
                     * cadence reads as smooth, whereas skipping slots reads as judder.
                     * Re-presenting costs no upload — the texture is already on the GPU.
                     */
                    /*
                     * PRESENT ONCE PER SOURCE FRAME -- LIKE A GAME.
                     *
                     * The loop below is a free-running PANEL-SLOT loop: one iteration
                     * per vsync. Presenting unconditionally therefore presents at the
                     * PANEL rate, not the source rate. On the 99.982 Hz primary that
                     * produced a title reading "99.9 fps" for a 60.000 fps source --
                     * the same frame re-presented ~40% too often, which is exactly the
                     * "not a proper 60fps feed like a game" symptom.
                     *
                     * A game does not do this. At 60 fps content on a 100 Hz panel a
                     * game presents 60 times a second and lets the compositor hold or
                     * discard the surplus slots. So: only present on a slot where a NEW
                     * source frame actually arrived. Slots with no new data are
                     * skipped and DWM holds the last frame, which is the correct
                     * visual and costs no upload.
                     *
                     * The condition below is deliberately `!haveNew` only in vsync
                     * mode. The TEARING path must keep presenting every slot, because
                     * with tearing there is no compositor holding the frame for us and
                     * skipping would visibly stall the output.
                     */
                    {
                        double tNow = qpc_now();
                        /* Time from returning out of the previous Present to
                           entering this one: telemetry, message pump, resize
                           check, the GPU upload, the draw and all state. This
                           is the number that has to stay under one refresh
                           period, because Present(1) then blocks until the
                           blank. */
                        if (lastPres > 0.0) {
                            LONG w = (InterlockedIncrement(&g_workN) - 1) & (LAT_N - 1);
                            g_work[w] = (tNow - lastPres) * 1000.0;
                        }
                        /*
                         * ── THE CADENCE DECISION ─────────────────────────────────
                         * The sync interval is no longer a hardcoded 1. It is the
                         * integer number of panel refreshes that ONE source frame
                         * should occupy, computed from the panel we are actually
                         * on (wubu_panel_sync_interval) and re-locked at F-time.
                         *
                         * 60.000 fps on the 120 Hz portrait panel -> interval 2.
                         * That is the whole fix for the judder the user kept
                         * seeing: every source frame is shown for exactly two
                         * refreshes, forever, with no repeat/skip and no phase
                         * drift to accumulate.
                         *
                         * WHY v34's "just use vsync" WAS WORSE (246 dips): it used
                         * interval 1 on a 120 Hz panel. Interval 1 makes the
                         * compositor hold our 60 fps frame for 1 refresh and then
                         * present the NEXT source frame, which lands mid-refresh
                         * and has to be held again -- the compositor repeats
                         * arbitrarily, and an unpaced producer on top of that
                         * double-flushes the queue. The interval has to match the
                         * 2:1 content-to-refresh relationship or the cadence is
                         * wrong by construction. It was never "vsync's fault".
                         *
                         * g_syncInterval == 0 means no even integer cadence exists
                         * (e.g. 60 fps on a 100 Hz panel). We then deliberately
                         * fall back to 1, which is the only honest choice, and we
                         * have already told the user on stderr that the repeats
                         * will alternate and the judder is a property of the
                         * pairing rather than a bug here.
                         */
                        unsigned iv = g_syncInterval ? g_syncInterval : 1;
                        /*
                         * PRESENT MUST NOT DOUBLE-BLOCK.
                         *
                         * Measured: with the grid correctly set to 16.6669 ms
                         * (60 fps source on the true 119.998 Hz panel, interval 2),
                         * the observed present interval was 33.32-33.33 ms on every
                         * trial -- 2x.
                         *
                         * Arithmetic: wait_until_pres() already sleeps to our
                         * 16.67 ms deadline, then Present(g_swap, 2, 0) blocks for
                         * ANOTHER two refreshes (16.67 ms), because SyncInterval is
                         * a floor on vertical blanks, not a schedule. Two clocks
                         * each doing the same job = half rate. That is why v52 had
                         * the right number and still ran at 30 fps.
                         *
                         * Fix: when our grid owns the clock, present with
                         * SyncInterval 0 and let the grid space the frames. With no
                         * grid, hand the job to DXGI. Exactly one clock is active.
                         *
                         * SyncInterval 0 does NOT mean tearing. Tearing needs the
                         * separate DXGI_PRESENT_ALLOW_TEARING flag, which we only
                         * pass on the explicit --tear path. Without it a windowed
                         * flip-model swapchain still composites via DWM.
                         */
                        BOOL we_own_clock = (g_presPeriodMs > 0.0);

                        /*
                         * PRESENT ONCE PER SOURCE FRAME -- IN EVERY MODE.
                         *
                         * This used to be `g_tear || haveNew`: the tearing path
                         * presented on every loop iteration. With the old grid that
                         * made the present rate the GRID rate rather than the source
                         * rate, and without a grid it is an unthrottled present storm
                         * re-showing the same buffer (measured once at 4708 fps).
                         * One present per captured frame is the only meaningful rate:
                         * it is exactly what the panel is being asked to show.
                         *
                         * DXGI_ERROR_WAS_STILL_DRAWING must NOT skip the telemetry
                         * accounting below, so this only chooses whether to call
                         * Present at all; it is not an early return.
                         */
                        BOOL do_present = haveNew;

                        /*
                         * TEAR MODE SURPLUS GATE -- IMPLEMENTED, MEASURED, AND OFF.
                         *
                         * Idea: this device delivers ~61.9 fps into a 59.936 Hz panel,
                         * so presenting every arrival lets some presents land inside a
                         * refresh that already has a frame -- the visible tearing. DXGI's
                         * SyncRefreshCount looks like the perfect arbiter ("has a refresh
                         * begun since my last present?"), and it needs no timer.
                         *
                         * MEASURED 2026-12-03 AND IT CANNOT WORK: on this chain the
                         * counter advances AS A RESULT OF PRESENTING, not independently
                         * (observed frozen at 29283628 while the gate held presents). So
                         * blocking a present freezes the very counter the block is waiting
                         * on: a self-deadlock that presents nothing, leaves the window on
                         * its start-up title and stops the log after ResizeBuffers -- no
                         * error, no crash, just a silent livelock.
                         *
                         * A timer gate was measured earlier too and quantised the app to
                         * 36-39 fps, because the 16.26 ms arrival interval is shorter than
                         * any "one period" threshold. Both are dead ends; do not retry
                         * either without a working independent refresh reference.
                         */
                        if (g_tear && do_present) {
                            static int teerpace = -1;
                            if (teerpace < 0) {
                                const char *e = getenv("WUBU_TEARPACE");
                                teerpace = e ? atoi(e) : 0;
                            }
                            if (teerpace && g_sc)
                                do_present = wubu_sc_own_refresh(g_sc, g_swap);
                        }

                        /*
                         * GRID PACES THE PRESENT (A/B mode only).
                         *
                         * When our grid owns the clock the wait happens HERE, immediately
                         * before the submit, not at the top of the loop -- see "THE
                         * GRID MUST PACE PRESENTS, NOT LOOP ITERATIONS". That makes
                         * the cadence a property of presented frames: one wait, one
                         * submit, one source frame.
                         *
                         * Must be paired with haveNew: waiting on a slot we are about
                         * to skip would consume the deadline without a submit, and
                         * the next present would then find an already-expired
                         * deadline and fire immediately. That is exactly the
                         * 1.190 ms mean this fixes.
                         */
                        /*
                         * GEN MODE OWNS THE CLOCK.
                         *
                         * With frame generation the module presents more than once per
                         * source frame, so a grid that advances one slot per loop iteration
                         * desynchronises from the real presents: measured, the loop
                         * stretched to 114 ms between frames (8.7 fps) because the grid was
                         * waiting for presents it no longer made. The generated presents
                         * are their own pacing -- the swapchain queue will not run ahead of
                         * the panel -- so the app's grid stands down.
                         */
                        if (we_own_clock && do_present && !g_vk_gen)
                            wait_until_pres();

                        HRESULT pr = S_OK;
                        /* g_vkctx already presented inside RenderFrame. */
                        if (do_present && !g_vkctx) {
                            if (g_tear) {
                                /* TEAR MODE: zero wait, no blank. The lowest latency
                                   the API can give -- and it tears unless the panel
                                   follows our presents (VRR/G-Sync/FreeSync). */
                                pr = IDXGISwapChain_Present(g_swap, 0,
                                                            DXGI_PRESENT_ALLOW_TEARING);
                            } else if (g_fast) {
                                /*
                                 * FAST MODE -- Present(0, 0): QUEUE IMMEDIATELY, NEVER WAIT.
                                 *
                                 * The measured problem this attacks: vsync mode puts a frame
                                 * on screen 22-23 ms after MF hands it over, because Present
                                 * blocks until the PREVIOUS frame retires (a full refresh)
                                 * and the frame then latches on the blank after that. Two
                                 * blanks for one frame.
                                 *
                                 * SyncInterval 0 without DXGI_PRESENT_ALLOW_TEARING does not
                                 * tear in a windowed flip chain -- tearing requires the
                                 * separate flag -- it only tells DXGI "do not hold me for a
                                 * blank; discard this if something newer is already queued".
                                 * The frame therefore becomes visible to the presenter at the
                                 * moment it is ready, and it can still be latched on the
                                 * blank that is 5 ms away instead of the one 22 ms away.
                                 *
                                 * If it measures no better than vsync, DWM composition is
                                 * charging a full frame in exchange and this mode is
                                 * pointless -- measure before believing.
                                 */
                                pr = IDXGISwapChain_Present(g_swap, 0, 0);
                            } else if (we_own_clock) {
                                /* Our grid already spaced it. Interval 0 here or the
                                   grid and DXGI double-throttle (v52: exactly half
                                   rate, 33.32 ms, on every trial). */
                                pr = IDXGISwapChain_Present(g_swap, 0, 0);
                            } else {
                                /*
                                 * BLANK MODE -- THE DEFAULT. Present(sync interval)
                                 * blocks until the next refresh, so the swap is
                                 * latched inside a blank: no tearing, and no software
                                 * clock that can drift out of phase with the panel.
                                 * The only cost is that a frame arriving just after a
                                 * blank waits for the next one -- which is the physics
                                 * of a fixed-refresh display, not a bug.
                                 *
                                 * Interval 1 (one refresh per present) rather than
                                 * "refresh per frame": on a 120 Hz panel that gives 2x
                                 * headroom so a late frame never misses a blank, while
                                 * on a 59.9 Hz panel it is 1:1. Interval 2 on 120 Hz
                                 * (what this used to do) leaves ZERO headroom -- one
                                 * jittery arrival and Present blocks past the blank,
                                 * which is the measured 16.4/25.2 ms bimodal stutter.
                                 */
                                pr = IDXGISwapChain_Present(g_swap,
                                                            iv ? (UINT)iv : 1u, 0);
                            }
                        }
                        /*
                         * NO BACK-BUFFER ROTATION. THIS LINE WAS WRONG.
                         *
                         * It used to be
                         *     if (pr != DXGI_ERROR_WAS_STILL_DRAWING && pr != S_OK)
                         *         g_bbIndex = (g_bbIndex + 1) % g_bbCount;
                         * i.e. it advanced the render-target index only when
                         * Present FAILED, so on the normal path it never advanced
                         * and g_bbIndex stayed 0. Harmless in windowed mode (where
                         * g_bbCount == 1) and a double-buffer corruption in
                         * exclusive mode (g_bbCount == 2): every frame would be
                         * written to the same back buffer, so the picture alternates
                         * between a fresh frame and a stale one, and the stale one
                         * is the FRONT buffer being scanned out -- tearing plus
                         * judder that no amount of pacing can fix.
                         *
                         * The rotation is also unnecessary even if it had been
                         * inverted, because it is the D3D12 idiom, not the D3D11
                         * one. Microsoft's DXGI overview is explicit: "In Direct3D 10
                         * and Direct3D 11, you don't have to call
                         * IDXGISwapChain::GetBuffer to retrieve back buffer 0 after
                         * you call IDXGISwapChain1::Present1 because for convenience
                         * the identities of back buffers change." So the RTV built
                         * from GetBuffer(0) IS the current back buffer on every
                         * frame; DXGI rotates the physical surfaces behind it.
                         *
                         * Both render paths now use g_bbRtv[0] unconditionally and
                         * g_bbIndex is gone from the render path entirely.
                         */

                        /*
                         * Record the interval ONLY when we actually presented.
                         * Recording on skipped slots would mix 10 ms panel-slot
                         * iterations into the present-interval statistics and make
                         * the whole timing suite meaningless -- the metrics must
                         * describe presents, because presents are what the panel
                         * shows.
                         */
                        if (do_present) {
                                                    /*
                                                     * ONE TELEMETRY ROW PER PRESENT, NOT PER LOOP ITERATION.
                                                     *
                                                     * Recording here rather than at the top of the loop is
                                                     * required now: the loop is present-gated and spins past
                                                     * slots with no new frame, so a per-iteration record filled
                                                     * the 16384-row ring in ~5 ms and every t_ms came out equal
                                                     * (60.000) -- no time axis, and the timing suite reported
                                                     * nothing. Both the row and the interval must describe
                                                     * presents, because presents are what the panel shows.
                                                     */
                                                    LONG m = (InterlockedIncrement(&g_ivN) - 1) & (LAT_N - 1);
                                                    double tEnd = qpc_now();
                                                    if (lastPres > 0) g_iv[m] = (tEnd - lastPres) * 1000.0;
                                                    lastPres = tEnd;

                                                    /*
                                                     * ASK DXGI WHAT ACTUALLY HAPPENED.
                                                     *
                                                     * Everything above is our own account of
                                                     * what we asked for. GetFrameStatistics
                                                     * reports what the display pipeline did:
                                                     * whether this present got its own refresh,
                                                     * the latched-at-blank QPC time, and the
                                                     * refresh period the panel is really
                                                     * running at. See src/wubu_sc.c for the
                                                     * documented basis.
                                                     */
                                                    if (!g_sc) g_sc = wubu_sc_create();
                                                    if (g_sc) wubu_sc_sample(g_sc, g_swap, tEnd);

                                                    /*
                                                     * FRAME AGE AT PRESENT-RETURN.
                                                     *
                                                     * Everything between the draw and here is
                                                     * display-path cost the viewer pays: the
                                                     * driver's copy inside UpdateSubresource,
                                                     * the draw itself, and however long
                                                     * Present blocks. Measured separately from
                                                     * g_lat so a blocked Present is visible
                                                     * instead of being averaged into "work".
                                                     */
                                                    {
                                                        double ageP = (tEnd - g_bufT[ri]) * 1000.0;
                                                        if (ageP > 0.0 && ageP < 1000.0) {
                                                            g_lastAgeP = ageP;
                                                            LONG kp = (InterlockedIncrement(&g_latPN) - 1) & (LAT_N - 1);
                                                            g_latP[kp] = ageP;
                                                        }
                                                        /*
                                                         * THE NUMBER THE VIEWER FEELS.
                                                         *
                                                         * From the DRIVER's capture stamp to the moment we
                                                         * hand the frame over. Unlike every other latency in
                                                         * this file it includes MF/driver queueing, which is
                                                         * exactly the part that made "our pipeline looks
                                                         * fine" and "it still feels laggy" both true at
                                                         * once. Sanity-gated: the attribute is optional and a
                                                         * bogus epoch would otherwise poison the mean.
                                                         */
                                                        double devP = (g_bufDev[ri] > 0.0)
                                                                        ? (tEnd - g_bufDev[ri]) * 1000.0
                                                                        : 0.0;
                                                        if (devP > 0.1 && devP < 2000.0) {
                                                            g_lastDevP = devP;
                                                            LONG kd = (InterlockedIncrement(&g_devPN) - 1) & (LAT_N - 1);
                                                            g_devP[kd] = devP;
                                                        } else {
                                                            g_lastDevP = 0.0;
                                                        }
                                                    }

                                                    if (g_warmupDone)
                                                        wubu_telem_record(g_telem,
                                                            (g_telemT0 > 0.0 ? (tEnd - g_telemT0) * 1000.0 : 0.0),
                                                            lastCapT > 0.0 && g_capIvN > 0
                                                                ? g_capIv[(g_capIvN - 1) & (LAT_N - 1)] : 0.0,
                                                            g_lastPresT > 0.0 ? (tEnd - g_lastPresT) * 1000.0 : 0.0,
                                                            g_lastAgeP, 1);
                                                    g_lastPresT = tEnd;
                                                }
                    }
                    TickTitle();
                }

    g_running = FALSE;
    WaitForSingleObject(hCap, 2000);
    if (g_reader) IMFSourceReader_Release(g_reader);
    MFShutdown();
    free(g_bufs[0]); free(g_bufs[1]); free(g_bufs[2]);
    CloseHandle(g_frameEvent);
    CoUninitialize();
    return 0;
}
