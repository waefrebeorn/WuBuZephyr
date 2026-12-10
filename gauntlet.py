#!/usr/bin/env python3
"""Transport gauntlet: resolutions x pack modes x compressions x signals,
driven through the C11 binary. Metrics: SNR / corr / logspec.
Grey/jsafe tiers decode with --gl 64 (phase rebuild is part of the tier)."""
import os, subprocess, sys
import numpy as np
import soundfile as sf
from PIL import Image

BIN = "/tmp/zephyr_cur"
SR = 48000
OUT = "/tmp/gauntlet"
os.makedirs(OUT, exist_ok=True)

def make_signals():
    sigs = {}
    y, sr = sf.read('/tmp/song4.wav', dtype='float32')
    if y.ndim > 1: y = y[:, 0]
    sigs['song'] = y[:4 * sr]
    for name, path in [('glock', '/opt/data/cache/scratch/wubu/tests/sqam/35.flac'),
                       ('trumpet', '/opt/data/cache/scratch/wubu/tests/sqam/21.flac')]:
        info = sf.info(path)
        start = int(info.frames * 0.3)
        d, _ = sf.read(path, start=start, frames=4 * sr, dtype='float32')
        if d.ndim > 1: d = d[:, 0]
        sigs[name] = d[:4 * sr]
    for k, v in sigs.items():
        sf.write(f"{OUT}/{k}.wav", v, sr, subtype='FLOAT')
    return sigs

def logspec(ref, est):
    def spec(x):
        w = np.hanning(2048)
        fr = [np.abs(np.fft.rfft(x[i:i+2048] * w)) for i in range(0, max(len(x) - 2048, 1), 1024)]
        return np.array(fr) if fr else np.zeros((1, 1025))
    a, e = spec(ref), spec(est)
    n = min(len(a), len(e)); a, e = a[:n], e[:n]
    la = np.log10(a + 1e-9)
    return float(np.linalg.norm(la - np.log10(e + 1e-9)) / max(np.linalg.norm(la), 1e-9))

def run(cmd, timeout=240):
    r = subprocess.run(cmd, capture_output=True, timeout=timeout)
    return r.returncode == 0

def decode_metrics(png, ref, gl=0):
    args = [BIN, 'decode', png, f"{OUT}/dec.wav"]
    if gl: args += ['--gl', str(gl)]
    if not run(args):
        return None
    est, _ = sf.read(f"{OUT}/dec.wav", dtype='float64')
    if est.ndim > 1: est = est[:, 0]
    n = min(len(ref), len(est)); a, e = ref[:n].astype(np.float64), est[:n]
    snr = 10 * np.log10(np.sum(a**2) / max(np.sum((a - e)**2), 1e-30))
    return snr, float(np.corrcoef(a, e)[0, 1]), logspec(a, e)

def transport(png, kind):
    """returns (path_to_png_for_decode, label)"""
    if kind == 'png':
        return png, kind
    if kind == 'webplossless':
        im0 = Image.open(png).convert('RGBA')
        im0.save(f"{OUT}/t.webp", lossless=True, method=6)
        Image.open(f"{OUT}/t.webp").convert('RGBA').save(f"{OUT}/t.png")
        return f"{OUT}/t.png", kind
    im = Image.open(png).convert('RGB')
    p = f"{OUT}/t.jpg"
    if kind == 'jpg444q95':
        im.save(p, quality=95, subsampling=0)
    elif kind == 'jpg420q82':
        im.save(p, quality=82, subsampling=2)
    elif kind == 'jpg420q75':
        im.save(p, quality=75, subsampling=2)
    elif kind == 'jpg420q82_half':
        im.resize((im.width // 2, im.height // 2), Image.LANCZOS).save(p, quality=82, subsampling=2)
        Image.open(p).convert('RGB').resize((im.width, im.height), Image.LANCZOS).save(f"{OUT}/t.png")
        return f"{OUT}/t.png", kind
    elif kind == 'jpg420q82_quarter':
        im.resize((im.width // 4, im.height // 4), Image.LANCZOS).save(p, quality=82, subsampling=2)
        Image.open(p).convert('RGB').resize((im.width, im.height), Image.LANCZOS).save(f"{OUT}/t.png")
        return f"{OUT}/t.png", kind
    elif kind == 'jpg420q60':
        im.save(p, quality=60, subsampling=2)
    elif kind == 'png_half':
        im.resize((im.width // 2, im.height // 2), Image.LANCZOS).save(f"{OUT}/t.png")
        Image.open(f"{OUT}/t.png").resize((im.width, im.height), Image.LANCZOS).save(f"{OUT}/t.png")
        return f"{OUT}/t.png", kind
    elif kind == 'png_quarter':
        im.resize((im.width // 4, im.height // 4), Image.LANCZOS).save(f"{OUT}/t.png")
        Image.open(f"{OUT}/t.png").resize((im.width, im.height), Image.LANCZOS).save(f"{OUT}/t.png")
        return f"{OUT}/t.png", kind
    elif kind == 'webp85':
        im.save(f"{OUT}/t.webp", quality=85, method=6)
        Image.open(f"{OUT}/t.webp").convert('RGB').save(f"{OUT}/t.png")
        return f"{OUT}/t.png", kind
    Image.open(p).convert('RGB').save(f"{OUT}/t.png")
    return f"{OUT}/t.png", kind

MODES = [
    ("base512",    ['--res', '512'], 0),
    ("gate14_512", ['--res', '512', '--gate', '14'], 0),
    ("thermal512", ['--res', '512', '--gate', '32', '--depth16'], 0),
    ("grey512",    ['--res', '512', '--gate', '64'], 64),
    ("jsafe512",   ['--res', '512', '--gate', '16'], 64),
    ("base1024",   ['--res', '1024'], 0),
    ("readable1068", ['--res', '512', '--gate', '1068', '--depth16'], 0),
    ("readable1068d8", ['--res', '512', '--gate', '1068'], 0),
    ("cividis3116", ['--res', '512', '--gate', '3116', '--depth16'], 0),
    ("oklab9260", ['--res', '512', '--gate', '9260', '--depth16'], 0),
    ("hilbert5164", ['--res', '512', '--gate', '5164', '--depth16'], 0),
    ("res256read", ['--res', '256', '--gate', '1068', '--depth16'], 0),
    ("cividis3116d8", ['--res', '512', '--gate', '3116'], 0),
    ("oklab9260d8", ['--res', '512', '--gate', '9260'], 0),
    ("grey384",    ['--res', '384', '--gate', '64'], 64),
    ("grey256",    ['--res', '256', '--gate', '64'], 64),
]
TRANSPORTS = ['png', 'jpg444q95', 'jpg420q82', 'jpg420q75', 'jpg420q82_half', 'webp85', 'webplossless']
SCALE_TRANSPORTS = ['jpg420q82_quarter', 'jpg420q60', 'png_half', 'png_quarter']
SCALE_MODES = ('grey512', 'base512', 'jsafe512', 'grey384', 'grey256')

def main():
    sigs = make_signals()
    rows = []
    for sname, sig in sigs.items():
        for mname, margs, gl in MODES:
            tile = f"{OUT}/tile.png"
            if not run([BIN, 'encode', f"{OUT}/{sname}.wav", tile] + margs):
                rows.append((sname, mname, 'ENCODE_FAIL', 0, 0, 0)); continue
            for tr in TRANSPORTS + (SCALE_TRANSPORTS if mname in SCALE_MODES else []):
                if mname == 'base1024' and tr == 'webp85':
                    continue  # runtime bound
                if tr == 'webplossless' and mname not in ('readable1068d8', 'cividis3116d8', 'oklab9260d8'):
                    continue  # alpha tier only (depth8 so PIL round-trip is depth-consistent)
                png2, _ = transport(tile, tr)
                m = decode_metrics(png2, sig, gl)
                if m is None:
                    rows.append((sname, mname, tr, float('nan'), 0, 0)); continue
                rows.append((sname, mname, tr, *m))
            print(f"done {sname} {mname}", flush=True)
    with open(f"{OUT}/results.tsv", "w") as f:
        f.write("signal\tmode\ttransport\tSNR\tcorr\tlogspec\n")
        for r in rows:
            f.write("%s\t%s\t%s\t%.2f\t%.4f\t%.3f\n" % r)
    # summary: mean logspec per mode x transport
    print("\n== mean logspec (lower better) ==")
    modes = [m[0] for m in MODES]
    ALLTR = TRANSPORTS + SCALE_TRANSPORTS
    print("mode\\transport " + " ".join(f"{t:>16}" for t in ALLTR))
    for mn in modes:
        cells = []
        for tr in ALLTR:
            v = [r[5] for r in rows if r[1] == mn and r[2] == tr and r[3] == r[3]]
            cells.append(f"{np.mean(v):16.3f}" if v else "               -")
        print(f"{mn:16s}" + " ".join(cells))
    print("\n== mean SNR ==")
    print("mode\\transport " + " ".join(f"{t:>16}" for t in ALLTR))
    for mn in modes:
        cells = []
        for tr in ALLTR:
            v = [r[3] for r in rows if r[1] == mn and r[2] == tr and r[3] == r[3]]
            cells.append(f"{np.mean(v):16.2f}" if v else "               -")
        print(f"{mn:16s}" + " ".join(cells))
    print("GAUNTLET_DONE rows:", len(rows))

if __name__ == '__main__':
    main()
