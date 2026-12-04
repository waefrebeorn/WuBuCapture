#!/usr/bin/env bash
# WuBuCapture measurement harness -- ONE instance, serial, repeatable.
#
#   tools/measure.sh <label> [app flags...]
#
# Env:
#   SECS=20       seconds of measurement
#   MON_X/MON_Y   cursor position that selects the display (app picks the
#                 monitor under the cursor / window centre). Default = middle
#                 primary panel, HP ENVY 34 at (0,0), centre (1720,720).
#   FS=1          press F for borderless fullscreen before measuring (default 1)
#   NOPM=1        skip PresentMon
#
# Why PresentMon is not optional: our own counters can only describe what we
# asked the system to do. PresentMon reports what the system ACTUALLY did --
# PresentMode (Composed: Flip vs Hardware: Independent Flip), MsUntilDisplayed
# (present->photon) and MsInPresentAPI (time blocked in Present). Without those
# three, "it still tears and lags" cannot be turned into a number.
set -u
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
LABEL="${1:-run}"; shift || true
APPDIR="$ROOT/build/runs"
mkdir -p "$APPDIR"
LOG="$APPDIR/$LABEL.log"
CSV="$APPDIR/$LABEL.pm.csv"
OUT="$APPDIR/$LABEL.title"

CTL="$ROOT/tools/wubu_ctl.exe"
PM="${PRESENTMON:-/d/WuBu/tools/PresentMon-2.6.0-x64.exe}"
MON_X="${MON_X:-1720}"; MON_Y="${MON_Y:-720}"
SECS="${SECS:-20}"
DOFS="${FS:-1}"
NOPM="${NOPM:-0}"

# 1. exactly one instance (a second one opens the same capture device and
#    steals its throughput: measured work 6.8 -> 0.8 ms)
taskkill -F -IM WuBuCapture.exe >/dev/null 2>&1
sleep 1
N=$(tasklist -FI "IMAGENAME eq WuBuCapture.exe" 2>/dev/null | grep -c WuBuCapture)
if [ "$N" != "0" ]; then echo "REFUSING: $N WuBuCapture instance(s) still alive"; exit 1; fi
rm -f "$CSV"

# 2. cursor on the target display
"$CTL" cursor "$MON_X" "$MON_Y" >/dev/null
sleep 0.3

# 3. launch
: > "$LOG"
( cd "$ROOT" && ./WuBuCapture.exe -v "$@" >>"$LOG" 2>&1 & )
sleep 3
if [ "$DOFS" = "1" ]; then
  "$CTL" key WuBuCapture F >/dev/null
  sleep 2.5
fi
"$CTL" title WuBuCapture 2>/dev/null > "$OUT"

# 4. PresentMon alongside; started AFTER the app is up and settled so the CSV
#    contains steady state only
if [ "$NOPM" = "0" ] && [ -x "$PM" ]; then
  "$PM" --process_name WuBuCapture.exe --output_file "$CSV" \
        --terminate_after_timed --timed "$SECS" --stop_existing_session \
        >"$APPDIR/$LABEL.pm.log" 2>&1 &
  PMPID=$!
else
  PMPID=""
fi

# 5. sample the live title (it rewrites ~3x/s; keep the last few)
for i in $(seq 1 $((SECS/5))); do
  sleep 5
  "$CTL" title WuBuCapture 2>/dev/null >> "$OUT"
done

# 6. stop, and let the CSV flush
if [ -n "${PMPID:-}" ]; then wait "$PMPID" 2>/dev/null; fi
sleep 1
"$CTL" title WuBuCapture 2>/dev/null >> "$OUT"
taskkill -F -IM WuBuCapture.exe >/dev/null 2>&1
sleep 1

echo "=== $LABEL  flags: $*  fs=$DOFS ==="
echo "--- title samples ---"
cat "$OUT" 2>/dev/null

if [ -s "$CSV" ]; then
python - "$CSV" <<'PY'
import csv, sys, statistics as st
rows = list(csv.DictReader(open(sys.argv[1], newline='')))
if not rows:
    print("--- presentmon: no rows ---"); raise SystemExit
def num(r, k):
    try: return float(r.get(k) or 'nan')
    except ValueError: return float('nan')
k_bp = next((k for k in rows[0] if k in ('MsBetweenPresents','msBetweenPresents')), None)
k_ud = next((k for k in rows[0] if k in ('MsUntilDisplayed','msUntilDisplayed')), None)
k_ip = next((k for k in rows[0] if k in ('MsInPresentAPI','msInPresentAPI')), None)
modes = {}
for r in rows:
    m = r.get('PresentMode','?')
    modes[m] = modes.get(m,0)+1
print(f"--- presentmon: {len(rows)} frames ---")
for m,c in sorted(modes.items(), key=lambda x:-x[1]):
    print(f"  mode {c:5d}  {100*c/len(rows):5.1f}%  {m}")
for label,k in (("between presents",k_bp),("until displayed",k_ud),("in Present API",k_ip)):
    if not k: continue
    v = [x for x in (num(r,k) for r in rows) if x==x and x<10000]
    if not v: continue
    v.sort()
    p = lambda q: v[min(len(v)-1, int(q*(len(v)-1)))]
    print(f"  {label:16s} mean {st.fmean(v):7.2f}  p50 {p(.5):7.2f}  p95 {p(.95):7.2f}  max {v[-1]:7.2f}")
for col in ('SyncInterval','AllowsTearing'):
    d = {}
    for r in rows:
        d[r.get(col,'?')] = d.get(r.get(col,'?'),0)+1
    print(f"  {col:16s} " + "  ".join(f"{k}:{v}" for k,v in d.items()))
PY
else
  echo "--- presentmon: no csv ($CSV) ---"
  cat "$APPDIR/$LABEL.pm.log" 2>/dev/null | head -10
fi

echo "--- log (header) ---"
head -32 "$LOG"
