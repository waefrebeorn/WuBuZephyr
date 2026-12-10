"""
bench.py -- Zephyr fidelity bench against known reference material.

Sources:
  * EBU SQAM broadcast reference recordings (Tech 3253): castanets (27),
    glockenspiel (35), harpsichord (40), quartet (48), violoncello (10),
    trumpet (21), female speech (49). The standard codec-evaluation corpus.
  * Synthetic stress suite: chirp, castanet-like impulses, pink noise,
    -40 dB quiet passage, 18 kHz HF tone, harmonic stack.
  * A real music file (your MP3) at several offsets.

Modes (C11 binary): legacy@512, v2@512, v2@1024, v2+GL8@1024.
Metrics per run: SNR, correlation, worst-1s segmental SNR, spectral
convergence (STFT magnitude distance), per-basin SNR (9 mel basins),
RMS level error, transient lag (xcorr), HF (>16 kHz) energy preservation.

Usage:
    python bench.py --sqam /path/to/sqam_dir --mp3 song.mp3 [--bin /path/zephyr]
    python bench.py --quick            # synth suite only
"""

import argparse
import subprocess
import sys
import tempfile
from pathlib import Path

import numpy as np
import soundfile as sf

SR = 48000
SEG = 4.0
BASINS = [0, 100, 300, 1000, 2500, 5000, 8000, 12000, 16000, 24000]


def band_snr(ref, est):
    """Per-basin SNR via rFFT of the whole segment (error energy in-band)."""
    n = len(ref)
    R = np.fft.rfft(ref * np.hanning(n))
    E = np.fft.rfft((ref - est) * np.hanning(n))
    freqs = np.fft.rfftfreq(n, 1 / SR)
    out = []
    for lo, hi in zip(BASINS[:-1], BASINS[1:]):
        m = (freqs >= lo) & (freqs < hi)
        sig = np.sum(np.abs(R[m]) ** 2)
        err = np.sum(np.abs(E[m]) ** 2)
        out.append(10 * np.log10(sig / max(err, 1e-30)) if sig > 0 else float("nan"))
    return out


def metrics(ref, est):
    n = min(len(ref), len(est))
    ref, est = ref[:n].astype(np.float64), est[:n].astype(np.float64)
    err = ref - est
    snr = 10 * np.log10(np.sum(ref ** 2) / max(np.sum(err ** 2), 1e-30))
    corr = float(np.corrcoef(ref, est)[0, 1]) if np.std(est) > 0 else 0.0
    # worst 1 s segment SNR
    w = SR
    segsnr = []
    for s in range(0, n - w + 1, w):
        r, e = ref[s:s + w], err[s:s + w]
        if np.sum(r ** 2) > 1e-12:
            segsnr.append(10 * np.log10(np.sum(r ** 2) / max(np.sum(e ** 2), 1e-30)))
    # spectral convergence on STFT magnitudes
    import librosa
    M = np.abs(librosa.stft(ref.astype(np.float32), n_fft=2048, hop_length=512))
    Mh = np.abs(librosa.stft(est.astype(np.float32), n_fft=2048, hop_length=512))
    m = min(M.shape[1], Mh.shape[1])
    spec_conv = float(np.linalg.norm(M[:, :m] - Mh[:, :m]) / max(np.linalg.norm(M[:, :m]), 1e-30))
    # transient lag via FFT xcorr on an 8192-sample window around the peak
    lag = 0
    pk = int(np.argmax(np.abs(ref)))
    a, b = max(0, pk - 4096), min(n, pk + 4096)
    if b - a > 1024:
        x0, x1 = ref[a:b], est[a:b]
        L = 1 << int(np.ceil(np.log2(len(x0) + len(x1))))
        X = np.fft.rfft(x0, L) * np.conj(np.fft.rfft(x1, L))
        xc = np.fft.irfft(X, L)
        maxlag = 2048
        seg = np.concatenate([xc[:maxlag + 1], xc[-maxlag:]])
        lag = int(np.argmax(seg)) - maxlag if np.argmax(seg) > maxlag else int(np.argmax(seg))
    rms_err_db = 20 * np.log10(max(np.sqrt(np.mean(est ** 2)), 1e-12) /
                               max(np.sqrt(np.mean(ref ** 2)), 1e-12))
    # HF energy ratio (>16 kHz), dB(est/ref)
    R = np.abs(np.fft.rfft(ref * np.hanning(n))) ** 2
    E = np.abs(np.fft.rfft(est * np.hanning(n))) ** 2
    fr = np.fft.rfftfreq(n, 1 / SR)
    hf = fr > 16000
    hf_db = 10 * np.log10(max(np.sum(E[hf]), 1e-30) / max(np.sum(R[hf]), 1e-30)) \
        if np.sum(R[hf]) > 0 else float("nan")
    return {
        "snr": snr, "corr": corr,
        "segmin": min(segsnr) if segsnr else float("nan"),
        "spec_conv": spec_conv, "lag": lag,
        "rms_db": rms_err_db, "hf_db": hf_db,
        "bands": band_snr(ref, est),
    }


def synth_suite():
    n = int(SR * SEG)
    t = np.arange(n) / SR
    out = {}
    out["chirp"] = 0.5 * np.sin(2 * np.pi * (60 * t + (8000 - 60) * t ** 2 / (2 * SEG)))
    imp = np.zeros(n)
    for k in range(8):
        at = int((0.3 + 0.45 * k) * SR)
        imp[at:at + 200] += np.exp(-np.arange(200) / 40.0) * np.sin(2 * np.pi * 2500 * np.arange(200) / SR)
    out["impulses"] = imp.astype(np.float32)
    rng = np.random.default_rng(3)
    pink = np.cumsum(rng.standard_normal(n + 16))[16:]
    pink = pink - np.convolve(pink, np.ones(1024) / 1024, mode="same")
    out["pinkish"] = (0.3 * pink / np.max(np.abs(pink))).astype(np.float32)
    out["quiet-40dB"] = (0.005 * np.sin(2 * np.pi * 440 * t) +
                         0.004 * np.sin(2 * np.pi * 880 * t)).astype(np.float32)
    out["hf18k"] = (0.4 * np.sin(2 * np.pi * 18000 * t) +
                    0.2 * np.sin(2 * np.pi * 440 * t)).astype(np.float32)
    v = sum((0.22 / (k + 1)) * np.sin(2 * np.pi * 110 * (k + 1) * t) for k in range(8))
    out["harmonics"] = (0.75 * v).astype(np.float32)
    return out


def run_codec(binpath, wav_in, params, tmp):
    png = Path(tmp) / "b.png"
    wav_out = Path(tmp) / "b_dec.wav"
    args_enc = [binpath, "encode", str(wav_in), str(png), "--res", str(params["res"])]
    if params.get("legacy"):
        args_enc.append("--legacy")
    if params.get("gl"):
        args_enc += ["--gl", str(params["gl"])]
    subprocess.run(args_enc, check=True, capture_output=True, timeout=300)
    args_dec = [binpath, "decode", str(png), str(wav_out)]
    if params.get("legacy"):
        args_dec.append("--legacy")
    subprocess.run(args_dec, check=True, capture_output=True, timeout=300)
    y, _ = sf.read(str(wav_out), dtype="float64")
    return y[:, 0] if y.ndim > 1 else y


CONFIGS = [
    ("legacy512", {"res": 512, "legacy": 1}),
    ("v2@512", {"res": 512}),
    ("v2@1024", {"res": 1024}),
    ("v2GL8@1024", {"res": 1024, "gl": 8}),
]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bin", default=None)
    ap.add_argument("--sqam", default="/opt/data/cache/scratch/wubu/tests/sqam")
    ap.add_argument("--mp3", default=None)
    ap.add_argument("--quick", action="store_true")
    args = ap.parse_args()

    binpath = args.bin
    if not binpath:
        for cand in ("./c11/zephyr", "/tmp/zephyr_bin"):
            if Path(cand).exists():
                binpath = cand
                break
    if not binpath:
        src = Path(__file__).parent / "c11"
        subprocess.run(["gcc", "-O2", "-std=c11", "-o", "/tmp/zephyr_bin",
                        str(src / "zephyr.c"), str(src / "zephyr_png.c"),
                        str(src / "zephyr_main.c"), "-lm"], check=True)
        binpath = "/tmp/zephyr_bin"
    print(f"binary: {binpath}", flush=True)

    signals = {}
    for name, y in synth_suite().items():
        signals[f"synth:{name}"] = (y.astype(np.float32), SR)
    if not args.quick:
        import librosa
        sq = Path(args.sqam)
        labels = {"27": "castanets", "35": "glockenspiel", "40": "harpsichord",
                  "48": "quartet", "10": "violoncello", "21": "trumpet", "49": "fspeech"}
        for num, lab in labels.items():
            p = sq / f"{num}.flac"
            if not p.exists():
                continue
            info = sf.info(str(p))
            # slice BEFORE resampling: only the 4 s excerpt is ever coded
            off = int(info.frames * 0.3)
            y, sr = sf.read(str(p), start=off, frames=int(info.samplerate * SEG * 1.1),
                            always_2d=True, dtype="float32")
            y = y[:, 0]
            if sr != SR:
                y = librosa.resample(y, orig_sr=sr, target_sr=SR)
            signals[f"sqam:{lab}"] = (y[:int(SR * SEG)], SR)
        if args.mp3:
            y, sr = sf.read(args.mp3, always_2d=True, dtype="float32")
            if sr != SR:
                y = np.stack([librosa.resample(c, orig_sr=sr, target_sr=SR) for c in y.T], axis=1)
            for off_s in (0, 90, 170):
                o = int(off_s * SR)
                signals[f"mp3@{off_s}s"] = (y[o:o + int(SR * SEG), 0], SR)

    tmp = tempfile.mkdtemp(prefix="zephyr_bench_")
    results = {}
    for sname, (y, sr) in signals.items():
        wav_in = Path(tmp) / "in.wav"
        sf.write(str(wav_in), y, SR, subtype="FLOAT")
        for cname, params in CONFIGS:
            if args.quick and cname in ("legacy512",):
                continue
            try:
                est = run_codec(binpath, wav_in, params, tmp)
                m = metrics(y, est)
            except Exception as e:
                print(f"{sname:24s} {cname:12s} FAILED {e}", flush=True)
                continue
            results.setdefault(cname, []).append((sname, m))
            bands = " ".join(f"{b:5.1f}" for b in m["bands"])
            print(f"{sname:24s} {cname:12s} SNR {m['snr']:6.2f} corr {m['corr']:.4f} "
                  f"segmin {m['segmin']:6.2f} spec {m['spec_conv']:.3f} lag {m['lag']:+d} "
                  f"rms {m['rms_db']:+.2f}dB hf {m['hf_db']:+.1f}dB | bands {bands}", flush=True)

    print("\n== config summary (mean SNR / worst SNR / mean spec_conv) ==")
    for cname, rows in results.items():
        snrs = [m["snr"] for _, m in rows]
        scs = [m["spec_conv"] for _, m in rows]
        print(f"{cname:12s} mean {np.mean(snrs):6.2f} dB  worst {min(snrs):6.2f} dB  "
              f"spec_conv {np.mean(scs):.3f}  (n={len(rows)})")


if __name__ == "__main__":
    main()
