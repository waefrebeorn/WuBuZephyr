#!/bin/sh
# Rectify regression suite (self-improvement #19): every rectify change must
# pass ALL sims before it is kept. Born from the Otsu regression (bin49),
# which passed sim1-eyeball but broke harshFB.
# Usage: rectify_suite.sh [path-to-zephyr-binary]
set -u
BIN="${1:-/tmp/zephyr_cur}"
P=/opt/data/cache/scratch/wubu/posters
fails=0
checks=0
check() { # name photo sidecar expect_TL expect_TR expect_BL expect_BR tol
  name=$1; photo=$2; side=$3; etl=$4; etr=$5; ebl=$6; ebr=$7; tol=$8
  out=$("$BIN" rectify "$photo" /tmp/suite_rect.png "$side" 2>&1)
  got=$(printf '%s' "$out" | grep 'finders TL' | sed 's/.*finders //')
  ok=$(PYTHONPATH=/opt/data/shitpost-box/pylibs python3 -c "
import sys, re
got = sys.argv[1]; exp = sys.argv[2:6]; tol = int(sys.argv[6])
pts = [p.strip('()') for p in re.findall(r'\(\d+,\d+\)', got)]
if len(pts) != 4: sys.exit(1)
for g, e in zip(pts, exp):
    gx, gy = map(int, g.split(',')); ex, ey = map(int, e.strip('()').split(','))
    if abs(gx - ex) > tol or abs(gy - ey) > tol: sys.exit(1)
print('ok')
" "$got" "$etl" "$etr" "$ebl" "$ebr" "$tol" 2>/dev/null)
  checks=$((checks+1))
  if [ "$ok" = ok ]; then echo "PASS $name"; else echo "FAIL $name: got [$got] want TL$etl TR$etr BL$ebl BR$ebr (tol $tol)"; fails=$((fails+1)); fi
}
if [ -f /tmp/photo_sim.png ]; then
  check sim1 /tmp/photo_sim.png /tmp/print_poster.png.shapes.json '(479,362)' '(2220,250)' '(378,1672)' '(2304,1544)' 6
fi
if [ -f /tmp/harshFB.png ]; then
  check harshFB-glare /tmp/harshFB.png "$P/song_print384_flagship.png.shapes.json" '(708,1084)' '(3342,939)' '(512,2198)' '(3475,2009)' 8
fi
if [ -f /tmp/harshFA.png ]; then
  check harshFA-rot /tmp/harshFA.png "$P/song_print384_flagship.png.shapes.json" '(1053,1307)' '(3438,420)' '(581,2813)' '(3644,2040)' 8
fi
if [ -f /tmp/twofinder.png ]; then
  check twofinder /tmp/twofinder.png /tmp/print384b.png.shapes.json '(734,928)' '(2286,324)' '(430,1960)' '(2397,1438)' 10
fi
if [ -f /tmp/photo_rot38.png ]; then
  check rot38-hull /tmp/photo_rot38.png /tmp/mid_poster.png.shapes.json '(602,1592)' '(1905,432)' '(1329,2686)' '(2767,1400)' 10
fi
if [ -f /tmp/photo_rot215.png ]; then
  check rot215-hull /tmp/photo_rot215.png /tmp/mid_poster.png.shapes.json '(506,1695)' '(2008,484)' '(1315,2706)' '(2678,1616)' 10
fi
echo "SUITE checks=$checks fails=$fails"
if [ "$checks" -eq 0 ]; then echo "SUITE ERROR: no sims found (false-green guard)"; exit 2; fi
exit $fails
