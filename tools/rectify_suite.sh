#!/bin/sh
# Rectify regression suite (self-improvement #19): every rectify change must
# pass ALL sims before it is kept. Born from the Otsu regression (bin49),
# which passed sim1-eyeball but broke harshFB.
# Assets are generated deterministically by tools/suite_assets.py into a
# persistent cache dir (regenerated only if missing); ground-truth finder
# coords come from coords.json (projective DLT of the sim warps).
# Usage: rectify_suite.sh [path-to-zephyr-binary]
set -u
BIN="${1:-/tmp/zephyr_cur}"
A="${SUITE_ASSETS:-/opt/data/cache/scratch/wubu/suite}"
HERE=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
fails=0
checks=0
if [ ! -f "$A/coords.json" ]; then
  echo "generating suite assets in $A ..."
  PYTHONPATH=/opt/data/shitpost-box/pylibs python3 "$HERE/suite_assets.py" "$BIN" "$A" || exit 2
fi
check() { # name tol
  name=$1; tol=$2
  photo="$A/$name.png"
  case "$name" in
    sim1|hardsim|rot38-hull|rot215-hull|scen_gradient|scen_motion|scen_motion9|scen_motion13|scen_motion21|scen_motion25|scen_occlude|scen_curve|scen_lowlight|scen_glare) side="$A/posterA.png.shapes.json" ;;
    *) side="$A/posterB.png.shapes.json" ;;
  esac
  case "$name" in
    harshFB-glare) photo="$A/harshFB.png" ;;
    harshFA-rot) photo="$A/harshFA.png" ;;
    rot38-hull) photo="$A/rot38.png" ;;
    rot215-hull) photo="$A/rot215.png" ;;
    skew) photo="$A/skew.png" ;;
  esac
  [ -f "$photo" ] || return 0
  out=$("$BIN" rectify "$photo" /tmp/suite_rect.png "$side" 2>&1)
  got=$(printf '%s' "$out" | grep 'finders TL' | sed 's/.*finders //')
  ok=$(PYTHONPATH=/opt/data/shitpost-box/pylibs python3 -c "
import sys, re, json
name, got, tol = sys.argv[1], sys.argv[2], int(sys.argv[3])
exp = json.load(open(sys.argv[4]))[name]
pts = [p.strip('()') for p in re.findall(r'\(\d+,\d+\)', got)]
if len(pts) != 4: sys.exit(1)
for g, e in zip(pts, exp):
    gx, gy = map(int, g.split(','))
    if abs(gx - e[0]) > tol or abs(gy - e[1]) > tol: sys.exit(1)
print('ok')
" "$name" "$got" "$tol" "$A/coords.json" 2>/dev/null)
  checks=$((checks+1))
  if [ "$ok" = ok ]; then echo "PASS $name"; else echo "FAIL $name: got [$got] (tol $tol)"; fails=$((fails+1)); fi
}
check_xfail() { # name tol -- known-limit tracker: XPASS counts as FAIL (promote it)
  name=$1; tol=$2
  photo="$A/$name.png"
  case "$name" in
    sim1|hardsim|rot38-hull|rot215-hull|scen_gradient|scen_motion|scen_motion9|scen_motion13|scen_motion21|scen_motion25|scen_occlude|scen_curve|scen_lowlight|scen_glare) side="$A/posterA.png.shapes.json" ;;
    *) side="$A/posterB.png.shapes.json" ;;
  esac
  [ -f "$photo" ] || return 0
  out=$("$BIN" rectify "$photo" /tmp/suite_rect.png "$side" 2>&1)
  got=$(printf '%s' "$out" | grep 'finders TL' | sed 's/.*finders //')
  ok=$(PYTHONPATH=/opt/data/shitpost-box/pylibs python3 -c "
import sys, re, json
name, got, tol = sys.argv[1], sys.argv[2], int(sys.argv[3])
exp = json.load(open(sys.argv[4]))[name]
pts = [p.strip('()') for p in re.findall(r'\(\d+,\d+\)', got)]
if len(pts) != 4: sys.exit(1)
for g, e in zip(pts, exp):
    gx, gy = map(int, g.split(','))
    if abs(gx - e[0]) > tol or abs(gy - e[1]) > tol: sys.exit(1)
print('ok')
" "$name" "$got" "$tol" "$A/coords.json" 2>/dev/null)
  checks=$((checks+1))
  if [ "$ok" = ok ]; then echo "XPASS $name (known limit fixed -- promote to check)"; fails=$((fails+1)); else echo "XFAIL $name (known limit, tracked)"; fi
}
check sim1 8
check harshFB-glare 10
check harshFA-rot 10
check twofinder 12
check rot38-hull 12
check rot215-hull 12
check skew 12
check hardsim 30
check scen_occlude 10
check scen_curve 12
check scen_lowlight 10
check scen_glare 12
check scen_gradient 10
check scen_motion 16
check scen_motion9 16
check scen_motion13 16
check scen_motion21 16
check scen_motion25 16
echo "SUITE checks=$checks fails=$fails"
if [ "$checks" -eq 0 ]; then echo "SUITE ERROR: no sims found (false-green guard)"; exit 2; fi
exit $fails
