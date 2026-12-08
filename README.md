# WuBuCapture

Ultra-low-latency capture-card viewer for Windows. Media Foundation capture →
Vulkan presenter (D3D11 fallback), with the present path tuned down to whole
milliseconds on the reference rig. Built for game capture (consoles over HDMI)
and for measuring *why* a picture judders — most of the code after the capture
thread exists to answer that question honestly.

> **~WuBu~ AGI** — one system, many repositories. This is a **Windows media tool**
> (ultra-low-latency capture). The Body is [WuBuOS](https://github.com/waefrebeorn/WuBuOS),
> the Brain wubuwizard, the Compiler WuBuNOS.

## The honest latency budget

A capture viewer cannot be faster than its card. On the reference rig
(MS2131 USB3 card, stock firmware):

| stage | cost |
|---|---|
| card + driver + Media Foundation queue | ~16 ms (measured, `mfq` in the title) |
| this app | ~1.5 ms (tear present) |
| vsync blank-paced present | +~16 ms (one refresh of hold) |

So expect **~17–18 ms glass-to-glass in tear mode** (tearing possible on a
fixed-refresh panel) and **~33 ms blank-paced** (tear-free, one refresh later).
Anyone promising single-digit total latency through a stock USB capture card
is not measuring. The card's stock firmware (~41 ms loopback in independent
measurements) is the floor; modified firmware exists but is out of scope here.

## "Works on my machine" — read this first

This tool was built and tuned on **one specific desk**. It will run anywhere
Windows 10/11 runs, but several choices encode that desk's facts. If your rig
differs, the sections below tell you which knobs exist for exactly that reason.

The reference rig:

- **Displays:** three monitors. The app opens on the monitor under your
  cursor and fullscreen lands there (`F` resolves the monitor under the
  *cursor*, not the window). Exact refresh rationals are read with
  `QueryDisplayConfig` (integer `dmDisplayFrequency` truncates 59.936 → 59
  and that 0.064 Hz error accumulates into a visible hitch roughly once a
  second).
- **Capture devices:** two identical MacroSilicon MS2131 cards
  (`USB\VID_345F&PID_2131`), both named **"USB3 Video"** in Windows. Friendly
  names cannot tell them apart; the app auto-selects the *second* match,
  which is the HDMI source on this desk (the first is a camera aimed at the
  rig). Keys `0`–`9` hot-switch devices so you can find yours by eye.
- **Source:** a console (PS5) over HDMI. The nominal rate ("60 Hz") is a
  *request*, not a measurement — the card has its own clock. The app measures
  the real arrival interval and paces to it.

What will likely differ on your machine: device names and count, which index
is your game source, panel refresh rates (and whether source/panel rates are
an integer ratio — see Judder), and whether VRR engages. Everything below is
written so you (or an agent) can re-derive those facts on your own hardware.

## Quickstart

### Build

Requires Windows 10/11 and MSYS2 MinGW64 (`mingw-w64-x86_64-gcc`). One
gotcha that has bitten repeatedly: inside MSYS2, `gcc` may not be on PATH in
a fresh shell — a failed compile then silently leaves the *previous* binary
in place. Always export PATH and check the exe timestamp/size changed:

```bash
export PATH=/c/msys64/mingw64/bin:$PATH
gcc -O2 -std=c11 -Wall -Isrc -o WuBuCapture.exe \
  src/wubu_capture_mf.c src/wubu_panel.c src/wubu_qdc.c \
  src/wubu_rev.c src/wubu_sc.c src/wubu_telem.c src/wubu_stat.c \
  src/wubu_mode.c src/wubu_vk.c src/wubu_cadence.c src/wubu_osd.c \
  -lmfplat -lmf -lmfreadwrite -lmfuuid \
  -ld3d11 -ldxgi -ld3dcompiler \
  -lole32 -loleaut32 -luuid -luser32 -lgdi32 -lwinmm -ldxguid \
  -lvulkan-1 -lavrt -lm
```

`build.bat` runs the same line. `d3dcompiler_47.dll` ships with Windows
10/11; if the loader complains, copy it next to the exe from
`C:\Windows\System32\`. The Vulkan path needs the standard Vulkan loader
(any GPU driver provides it). `-lavrt` is for MMCSS thread scheduling.

### Run

```bash
./WuBuCapture.exe            # windowed, on the cursor's monitor
./WuBuCapture.exe --fs       # start borderless fullscreen on that monitor
./WuBuCapture.exe --d3d11    # force the legacy D3D11 renderer (escape hatch)
./WuBuCapture.exe --vsync    # blank-paced presents instead of tear-on-arrival
```

**One instance at a time.** Two instances open the same capture device and
steal throughput from each other; every measurement taken that way is
garbage. The app refuses a second instance.

### Controls

| Key | Action |
|-----|--------|
| `F` | Toggle borderless fullscreen on the cursor's monitor |
| `F2` | Cycle present mode (IMM ↔ FIFO; shown in the title as `[IMM]`/`[FIFO]`) |
| `F1` | Toggle the TV-look demo/effects pass (Vulkan path) |
| `V` | Swap the presentation clock (panel-locked ↔ source-locked) |
| `0`–`9` | Switch capture device by index |
| `ESC` | Quit |

State-changing keys answer **in the picture** (an on-screen pill), not only in
the title bar — if a key appears to do nothing, check the pill and the title.

## Pointing an AI agent at this

This codebase was built by agents, against measurements, on one desk. If you
hand it to an agent on *your* desk, give the agent your rig facts and the
rules below. The short version: **measure, don't quote rates, and never trust
a counter you can't name.**

Paste-ready briefing (fill in the brackets):

```
You are working on WuBuCapture (ultra-low-latency capture viewer, C11, Windows).
Extend the README rig facts for MY machine before changing code:

- Capture device(s): [Device Manager friendly names + USB VID/PID, how many]
- Game source: [console/device], nominal rate [e.g. 60 Hz]
- Displays: [model, resolution, exact refresh from Windows advanced display
  settings, which monitor the window should open on]
- GPU + driver version: [...]

Rules that took weeks to learn (do not rediscover them the hard way):
1. One instance only. Kill strays before every measurement.
2. The window title is telemetry. `work` = gap between presents (p95/max),
   `pres` = present-call duration, `lat a/b -> c/d` = frame age at draw and
   at Present-return. `ren` counts rendered frames, NOT presents — the
   honest rate is the periodic `dir: presented N surplus-dropped M
   repeats-held K` stderr line, sampled twice a known interval apart.
3. Never trust the source's quoted fps. Count distinct pictures (the app
   hashes every frame): `arrivals - identical repeats = real content rate`.
   A "60 fps" container can carry 30 fps of content (A A B B repeats).
4. Settle ~8 s before trusting data. Compare medians over ≥5 trials; call
   an effect real only if it clears the noise band (~1.5 dips/min here).
5. `gcc` must be on PATH (/c/msys64/mingw64/bin) or the build silently
   keeps the old binary. Confirm the new exe's size/timestamp.
6. If behaviour regresses, measure the known-good binary first
   (git worktree at the old sha, different exe name, run serially) before
   theorising. Re-read the source before contradicting the owner.
7. Tearing vs hold is a trade, not a bug: IMMEDIATE tears and is instant;
   FIFO/blank-paced holds one refresh. Let the owner pick with F2.
8. Do not change display modes while OBS is streaming (check its log first).
9. Frame generation, if you touch it: gate on proven-new pictures (frame
   hash identity), never on an estimated cadence, and pace from the capture
   arrival stamps, with phase from the wall clock.
```

### Environment knobs

| Variable | Effect |
|---|---|
| `WUBU_PRESENT=mailbox` | Reach the mailbox present mode (measurement only; rejected as default — reads as lag) |
| `WUBU_MCFI=0` | Disable frame generation on non-divisible panels |
| `WUBU_GEN_HZ=<n>` | Force the generated-frame target rate (`0` = off) |
| `WUBU_DUP_SAD=<levels>` | Duplicate threshold above byte-identity (`0` = identity only, the default) |
| `WUBU_FS=1` | Start fullscreen (same as `--fs`) |
| `WUBU_STAMP_LOG=1` | Write `build/runs/stamps.csv` arrival/present stamps |
| `WUBU_SAD_CSV` / `WUBU_SAD_LOG` | Per-frame motion CSV / log paths |
| `WUBU_BUFCNT=<n>` | Capture ring buffer count |
| `WUBU_MOTION_GATE=0` | Disable the static-scene motion gate |

CLI flags: `--fs`, `--d3d11`, `--vsync`, `--nogen` (see `src/wubu_capture_mf.c`
arg parsing for the full set).

## Judder: the arithmetic first

Most "judder" reports are not bugs. Compute `panel_rate / source_rate`:

- **Integer ratio** (60.000 on 60.000 or 119.880): presents can be perfectly
  even. Any judder left is elsewhere (card clock drift, panel response).
- **Non-integer ratio** (60.000 on 99.98 Hz = 1.667): repeats pattern 2,2,1
  forever — uneven *by definition*. No present mode fixes it. Your options:
  pick a panel mode that divides evenly, use VRR (panel follows presents),
  or enable frame generation (`WUBU_MCFI`, default on for this case) so
  content time advances evenly with generated in-between frames.
- **Fake rate:** the container says 60 Hz but the source only draws 30 fps
  (each picture sent twice). The app detects byte-identical repeats and
  holds them instead of dropping real frames; distinct-picture rate is in
  the title (`capid`). If it *measures* 60 and *feels* 30, check panel
  overdrive/response settings before touching pacing code.

The app prints `src/panel = <ratio> -> EVEN/UNEVEN` at startup — that one
line settles most arguments.

Diagnosing from the title: `work` p95/max far above the panel period means
presents are missing refreshes (holds). `[FIFO]` in the title means you are
one refresh behind by choice (F2 back to `[IMM]`). `cnet … p2` on a 60 fps
source means the cadence estimator mis-classified — check `capid`. `mfq`
is the card's own queue depth: its *minimum* is the live number (the spread
is session-cumulative and never resets).

## Architecture

```
Capture thread (MMCSS "Capture")
  Media Foundation SourceReader ──► triple-buffer ring (YUY2)
  hashes every frame (identity) ──► cadence tracker (proven-new gate)

Main thread
  panel lock (QueryDisplayConfig exact rational, matched by position)
  presenter: Vulkan by default (wubu_vk.c), D3D11 fallback (--d3d11)
  present modes IMMEDIATE (default) / FIFO via F2, token-bucket drop gate
  that is content-aware (repeats are held, unique frames never dropped)
```

Capture stays on Media Foundation — there is no Vulkan capture API on
Windows, and MF is already C. Only rendering moved. Limited-range YUY2 from
the card is decoded with TV-range BT.709 coefficients
(`(Y-16)*255/219`); decode is two-pass (integer fetch to a BGRA target, then
one filtered tap) because `tex.Load()` ignores samplers.

Modules (`src/`): `wubu_capture_mf` (main loop, capture, pacing),
`wubu_vk` (Vulkan presenter — the only TU including `<vulkan/vulkan.h>`),
`wubu_cadence` (frame identity / source-rate estimation), `wubu_panel`
(monitor under window/cursor), `wubu_qdc` (exact refresh via
QueryDisplayConfig), `wubu_sc` (DXGI frame statistics), `wubu_rev`
(hot-path constants resolved from measurements, each with provenance),
`wubu_telem` (CSV export), `wubu_stat` (p50/p95/p99), `wubu_mode`,
`wubu_osd` (on-screen pill + TV-look pass).

## Known truths (measured on the reference rig)

- Stock MS2131 USB output clock is not genlocked to its HDMI input; phase
  drifts and the card fabricates ~1.3 repeats/s on a still picture. The
  content-aware drop gate exists because of this.
- Independent Flip (compositor bypass) needs a borderless window exactly
  covering the monitor — and is then **invisible to OBS display capture**
  (same property that makes it fast). For streaming, stay windowed.
- Exclusive fullscreen (`SetFullscreenState`) is forbidden here: a wrong
  monitor resolution once produced a white frozen desktop. Borderless
  `WS_POPUP` at the monitor rect is the only fullscreen used.
- PresentMon needs elevation on this box; DXGI frame statistics in-process
  (`wubu_sc`) answer the same questions without it.

## License

WaefreBeorn Umbrella License v3.0
