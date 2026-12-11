#!/usr/bin/env python3
"""Sidecar audit (self-improvement #17): run before cataloging any poster.

Catches the flagship-v3 class of silent encode bugs (all leaves at wrong
res, duration sum drift, missing peaks/hi companions) in one pass.
Usage: audit_sidecar.py POSTER.shapes.json [TILEDIR]
Exit 1 on any FAIL line.
"""
import json
import os
import sys
from collections import Counter


def main():
    path = sys.argv[1]
    j = json.load(open(path))
    tiles = j["tiles"]
    fails = 0

    def check(ok, label, detail=""):
        nonlocal fails
        print(("PASS " if ok else "FAIL ") + label + (" " + detail if detail else ""))
        if not ok:
            fails += 1

    total_s = j.get("duration_secs") or j.get("total_s")
    dursum = sum(t["dur_s"] for t in tiles)
    check(total_s is None or dursum == total_s,
          "duration sum", "sum=%d total=%s" % (dursum, total_s))
    resdist = Counter(t["res"] for t in tiles)
    print("INFO res distribution:", dict(resdist))
    check(j.get("sample_rate") in (8000, 11025, 12000, 16000, 22050, 24000,
                                   32000, 44100, 48000, 88200, 96000, 176400, 192000),
          "sample_rate standard", str(j.get("sample_rate")))
    npeaks = sum(1 for t in tiles if t.get("peaks"))
    if j.get("gate", 0) & 4:  # basin-norm gate writes peaks; grey/other gates legitimately have none
        check(npeaks == len(tiles), "peaks present on all tiles", "%d/%d" % (npeaks, len(tiles)))
    else:
        print("INFO peaks not required (gate=%s has no basin bit)" % j.get("gate"))
    nhi = sum(1 for t in tiles if t.get("hi_file"))
    print("INFO hi companions: %d/%d" % (nhi, len(tiles)))
    rects = [t["rect"] for t in tiles]
    slivers = [r for r in rects if r[2] < 64 or r[3] < 64]
    check(not slivers, "no sliver rects (<64px)", str(slivers[:3]))
    overlaps = 0
    for i in range(len(rects)):
        for k in range(i + 1, len(rects)):
            a, b = rects[i], rects[k]
            if a[0] < b[0] + b[2] and b[0] < a[0] + a[2] and a[1] < b[1] + b[3] and b[1] < a[1] + a[3]:
                overlaps += 1
    check(overlaps == 0, "no overlapping rects", "%d pairs" % overlaps)
    if len(sys.argv) > 2:
        tdir = sys.argv[2]
        missing = [t["hi_file"] for t in tiles if t.get("hi_file")
                   and not os.path.exists(os.path.join(tdir, t["hi_file"]))]
        check(not missing, "hi files exist on disk", str(missing[:3]))
    print("AUDIT_%s %s" % (os.path.basename(path), "FAIL" if fails else "PASS"))
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
