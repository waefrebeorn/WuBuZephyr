#!/usr/bin/env python3
"""Canonical measurement for WuBuZephyr decodes (self-improvement #2).

Replaces the ad-hoc inline `python3 -c` snippets that kept crashing AFTER
expensive background decodes finished (mono ref[:,0] IndexError x3,
format-string TypeError, SameFileError). One script, ndim-safe, tested.

Usage:
  measure.py REF.wav EST.wav [EST.wav ...]   # logspec per estimate vs REF ch0
  measure.py --span REF.wav EST.wav LO HI    # logspec over [LO,HI] seconds only
"""
import os, sys
sys.path.insert(0, "/opt/data/shitpost-box/pylibs")  # self-contained: no hand-typed PYTHONPATH (SI #2)
import numpy as np
import soundfile as sf


def to_mono(x):
    return x[:, 0] if x.ndim > 1 else x


def logspec(a, e):
    def spec(x):
        w = np.hanning(2048)
        return np.array([np.abs(np.fft.rfft(x[i:i + 2048] * w))
                         for i in range(0, max(len(x) - 2048, 1), 1024)])
    A, E = spec(a), spec(e)
    n = min(len(A), len(E))
    A, E = A[:n], E[:n]
    la = np.log10(A + 1e-9)
    return float(np.linalg.norm(la - np.log10(E + 1e-9)) / max(np.linalg.norm(la), 1e-9))


def main():
    args = sys.argv[1:]
    span = None
    if args and args[0] == "--span":
        span = (float(args[1]), float(args[2]))
        args = args[3:]
    if len(args) < 2:
        print(__doc__)
        return 2
    ref_path, est_paths = args[0], args[1:]
    ref, sr = sf.read(ref_path, dtype="float64")
    ref = to_mono(ref)
    for ep in est_paths:
        est, esr = sf.read(ep, dtype="float64")
        est = to_mono(est)
        a, e = ref, est
        if span is not None:
            lo, hi = int(span[0] * sr), int(span[1] * sr)
            a, e = ref[lo:hi], est[lo:hi]
        n = min(len(a), len(e))
        a, e = a[:n], e[:n]
        flag = "" if esr == sr else "  SR MISMATCH ref=%d est=%d" % (sr, esr)
        err = a - e
        snr = 20 * np.log10(max(a.std(), 1e-12) / max(err.std(), 1e-12))
        print("%s logspec %.3f rms %.3f len %d SNR %.2fdB%s" % (ep, logspec(a, e), e.std(), n, snr, flag))
    return 0


if __name__ == "__main__":
    sys.exit(main())
