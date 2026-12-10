#!/usr/bin/env python3
"""Config-matrix bench: pack variants x signals -> Pareto data for STRATEGIES.md.
Uses the C11 binary (gen codec: depth/channels/pred/gate) + bench.py metrics."""
import subprocess, sys, os, tempfile
import numpy as np
import soundfile as sf

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from bench import metrics, SR, SEG

BIN = sys.argv[1] if len(sys.argv) > 1 else "/tmp/zephyr_bin3"
SQAM = "/opt/data/cache/scratch/wubu/tests/sqam"
MP3 = "/opt/data/cache/documents/native-inputs/490c52fa8a3bfe31ea323f7ac260315b5390fe6caefcf989a6864e72b1aedd1c/audio_e4968ddacea3.mp3"

def excerpt(path, frac=0.3, secs=SEG, chan=0):
    info = sf.info(path)
    off = int(info.frames * frac)
    y, sr = sf.read(path, start=off, frames=int(info.samplerate * secs * 1.1),
                    always_2d=True, dtype="float32")
    y = y[:, min(chan, y.shape[1] - 1)]
    if sr != SR:
        import librosa
        y = librosa.resample(y, orig_sr=sr, target_sr=SR)
    return y[:int(SR * secs)]

def run1(y, sr, flags, dec_flags=()):
    with tempfile.TemporaryDirectory() as d:
        w = os.path.join(d, "in.wav"); p = os.path.join(d, "t.png"); o = os.path.join(d, "out.wav")
        sf.write(w, y, sr, subtype="FLOAT")
        r = subprocess.run([BIN, "encode", w, p] + list(flags),
                           capture_output=True, timeout=300)
        if r.returncode: return None, f"enc rc={r.returncode} {r.stderr.decode()[:120]}"
        r = subprocess.run([BIN, "decode", p, o] + list(dec_flags),
                           capture_output=True, timeout=300)
        if r.returncode: return None, f"dec rc={r.returncode} {r.stderr.decode()[:120]}"
        est, _ = sf.read(o, dtype="float32")
        return est, ""

CONFIGS = [
    ("base512",        ["--res", "512"], []),
    ("depth16",        ["--res", "512", "--depth16"], []),
    ("rgba-resid",     ["--res", "512", "--alpha-resid"], []),
    ("gate2",          ["--res", "512", "--gate", "2"], []),
    ("gate3",          ["--res", "512", "--gate", "3"], []),
    ("gate3+d16",      ["--res", "512", "--gate", "3", "--depth16"], []),
    ("gate3+GL8",      ["--res", "512", "--gate", "3"], ["--gl", "8"]),
    ("base1024",       ["--res", "1024"], []),
    ("gate3@1024",     ["--res", "1024", "--gate", "3"], []),
    ("pred+d16@1024",  ["--res", "1024", "--pred", "--depth16"], []),
]

def main():
    signals = {
        "mp3L@30s": excerpt(MP3, frac=0.0, secs=SEG, chan=0) if False else None,
        "sqam:trumpet": excerpt(os.path.join(SQAM, "21.flac")),
        "sqam:glock": excerpt(os.path.join(SQAM, "35.flac")),
        "sqam:cello": excerpt(os.path.join(SQAM, "10.flac")),
    }
    # mp3 excerpt at a fixed 30 s offset (user-supplied test audio)
    y, sr = sf.read(MP3, start=30 * 48000, frames=int(SEG * 48000), always_2d=True, dtype="float32")
    signals["mp3L@30s"] = y[:, 0]
    print(f"binary: {BIN}  sr={SR} seg={SEG}s", flush=True)
    for name, y in signals.items():
        if y is None: continue
        for cname, flags, dec in CONFIGS:
            est, err = run1(y, SR, flags, dec)
            if est is None:
                print(f"{name:14s} {cname:14s} FAIL {err}", flush=True); continue
            m = metrics(y, est)
            print(f"{name:14s} {cname:14s} SNR {m['snr']:7.2f} corr {m['corr']:.4f} "
                  f"spec {m['spec_conv']:.3f} segmin {m['segmin']:7.2f}", flush=True)
    # duration scaling on glockenspiel (8 s tile @1024 vs 4 s)
    y8 = excerpt(os.path.join(SQAM, "35.flac"), secs=8)
    for cname, flags in [("dur8@1024", ["--res", "1024", "--dur", "8"]),
                         ("dur8@1024 gate3", ["--res", "1024", "--dur", "8", "--gate", "3"])]:
        est, err = run1(y8, SR, flags)
        if est is None:
            print(f"glock8s        {cname:14s} FAIL {err}", flush=True); continue
        m = metrics(y8, est)
        print(f"glock8s        {cname:14s} SNR {m['snr']:7.2f} corr {m['corr']:.4f} "
              f"spec {m['spec_conv']:.3f} segmin {m['segmin']:7.2f}", flush=True)

if __name__ == "__main__":
    main()
