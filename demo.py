"""
demo.py -- synthesize a 7.1 + 2-object Atmos test signal, encode it to a
Zephyr poster, decode it back, and report per-channel fidelity honestly.

    python demo.py                # res 512 tiles, fast
    python demo.py --res 1024     # full Zephyr-HD tiles (poster-grade)
"""

import argparse
from pathlib import Path

import numpy as np
import soundfile as sf

from zephyr_atmos import encode_atmos, decode_atmos, BED_71

SR = 48000
DUR = 4.0


def synth_test_signal():
    """10 channels: 7.1 bed (distinct chirps/bursts) + 2 moving objects (panned sweeps)."""
    n = int(SR * DUR)
    t = np.arange(n) / SR
    chans = []
    rng = np.random.default_rng(7)
    # Bed: each channel a different chirp band + a timed noise burst, so a
    # channel swap or dead channel is obvious in the report/poster.
    for i, name in enumerate(BED_71):
        f0 = 80 * (1.6 ** i)
        f1 = f0 * 3.0
        phase = 2 * np.pi * (f0 * t + (f1 - f0) * t * t / (2 * DUR))
        sig = 0.3 * np.sin(phase)
        burst_at = int((0.5 + 0.35 * i) * SR)
        sig[burst_at:burst_at + SR // 8] += 0.4 * rng.standard_normal(SR // 8) * np.hanning(SR // 8)
        chans.append(sig.astype(np.float32))
    # Objects: sweeping tones panned in time (metadata would carry az/el in ADM;
    # here they are plain object channels, which is what the poster encodes).
    for k, (fa, fb) in enumerate([(400, 2400), (3000, 700)]):
        f = fa + (fb - fa) * (t / DUR)
        phase = 2 * np.pi * np.cumsum(f) / SR
        amp = 0.25 + 0.2 * np.sin(2 * np.pi * (0.25 + 0.25 * k) * t)
        chans.append((amp * np.sin(phase)).astype(np.float32))
    return np.stack(chans, axis=1)  # samples x channels


def snr_db(ref, est):
    ref = ref[:len(est)].astype(np.float64)
    err = ref - est.astype(np.float64)
    if np.all(err == 0):
        return float("inf")
    return 10 * np.log10(np.sum(ref ** 2) / np.sum(err ** 2))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--res", type=int, default=512)
    ap.add_argument("--out", default="demo_out")
    args = ap.parse_args()
    out = Path(args.out)
    out.mkdir(exist_ok=True)

    y = synth_test_signal()
    src = out / "test_71_objects.wav"
    sf.write(str(src), y, SR, subtype="FLOAT")
    print(f"Synthesized {y.shape[1]} channels @ {SR} Hz, {DUR}s -> {src}")

    png, _ = encode_atmos(src, out, res=args.res, duration_secs=DUR, sr=SR)
    wav = decode_atmos(png, out, sr=SR)

    est, _ = sf.read(str(wav), always_2d=True)
    names = BED_71 + ["Obj1", "Obj2"]
    print(f"\n{'ch':<5} {'SNR dB':>8}  {'corr':>7}")
    worst = 1e9
    for i, name in enumerate(names):
        s = snr_db(y[:, i], est[:, i])
        c = float(np.corrcoef(y[:, i], est[:len(y), i])[0, 1])
        worst = min(worst, s)
        print(f"{name:<5} {s:8.2f}  {c:7.4f}")
    print(f"\nWorst-channel SNR: {worst:.2f} dB  (rises with --res; see README)")
    print(f"Poster: {png}")


if __name__ == "__main__":
    main()
