#!/usr/bin/env python3
"""Generate rectify-suite assets deterministically (rows106).

Usage: suite_assets.py <zephyr-bin> <assets-dir>

Builds: synth audio -> two print-margin posters (small 1856x1256,
flagship-scale 3488x2280) -> warped photo sims (sim1, harshFB glare,
harshFA rotation, twofinder adjacent-glare, rot38, rot215) with
projective-DLT ground-truth finder coordinates in coords.json.
Deterministic (fixed seeds); suite reuses assets if present.
"""
import sys, os, json, math, subprocess
sys.path.insert(0, '/opt/data/shitpost-box/pylibs')
import numpy as np
from PIL import Image, ImageFilter
import io

BIN = sys.argv[1]
A = sys.argv[2]
os.makedirs(A, exist_ok=True)
print('suite assets ->', A)

# --- synth audio: 60 s harmonic sweep + clicks -------------------------------
sr = 48000
t = np.arange(sr * 60) / sr
sig = np.zeros_like(t)
for f0, amp in [(110, 0.25), (220, 0.18), (331, 0.12), (440, 0.08)]:
    sig += amp * np.sin(2 * np.pi * f0 * t + 0.3 * np.sin(2 * np.pi * 0.5 * t))
sig += 0.06 * np.sin(2 * np.pi * (200 + 3000 * (t / 60.0)) * t)
for tc in range(5, 60, 5):
    i = int(tc * sr)
    sig[i:i + 2000] += 0.4 * np.exp(-np.arange(2000) / 300.0) * np.sin(2 * np.pi * 1000 * np.arange(2000) / sr)
sig = np.clip(sig, -0.9, 0.9)
try:
    import soundfile as sf
    sf.write(os.path.join(A, 'synth.wav'), sig.astype('float32'), sr)
except ImportError:
    from scipy.io import wavfile
    wavfile.write(os.path.join(A, 'synth.wav'), sr, (sig * 32767).astype(np.int16))
WAV = os.path.join(A, 'synth.wav')


def encode(poster_wh, margin, out):
    cmd = [BIN, 'gaad-shapes', WAV, out, '--poster', poster_wh,
           '--res', '384', '--gate', '64', '--golden-time',
           '--print-margin', str(margin)]
    print('encode:', ' '.join(cmd))
    r = subprocess.run(cmd, capture_output=True, text=True, timeout=1200)
    if r.returncode != 0:
        print(r.stderr[-2000:]); sys.exit('encode failed: ' + out)
    return out


POST_A = encode('1600x1000', 128, os.path.join(A, 'posterA.png'))   # 1856x1256
POST_B = encode('3168x1960', 160, os.path.join(A, 'posterB.png'))   # 3488x2280


def pc_points(CW, CH, M):
    u = M / 10.0
    q = (M - 7 * u) / 2
    c = q + 3.5 * u
    return [(c, c), (CW - q - 3.5 * u, c), (c, CH - q - 3.5 * u), (CW - q - 3.5 * u, CH - q - 3.5 * u)]


def dlt(src, dst):
    """Homography src->dst from 4 corner pairs (8x8 solve)."""
    rows = []
    for (x, y), (X, Y) in zip(src, dst):
        rows.append([x, y, 1, 0, 0, 0, -X * x, -X * y, X])
        rows.append([0, 0, 0, x, y, 1, -Y * x, -Y * y, Y])
    Mx = np.array(rows, dtype=float)
    h = np.linalg.solve(Mx[:, :8], Mx[:, 8].copy())
    return h


def apply_h(h, x, y):
    d = h[6] * x + h[7] * y + 1.0
    return ((h[0] * x + h[1] * y + h[2]) / d, (h[3] * x + h[4] * y + h[5]) / d)


def warp_photo(poster_path, dst_quad, canvas_wh, seed, blur, jpeg_q):
    im = Image.open(poster_path).convert('RGB')
    W, H = im.size
    src = [(0, 0), (W, 0), (W, H), (0, H)]
    # PIL perspective coeffs: output->input mapping (mid_sim pattern)
    matrix = []
    for (x, y), (X, Y) in zip(dst_quad, src):
        matrix.append([x, y, 1, 0, 0, 0, -X * x, -X * y, X])
        matrix.append([0, 0, 0, x, y, 1, -Y * x, -Y * y, Y])
    Mx = np.array(matrix, dtype=float)
    res = np.linalg.solve(Mx[:, :8], Mx[:, 8].copy())
    coeffs = tuple(res) + (1.0,)
    cw, ch = canvas_wh
    warped = im.transform((cw, ch), Image.PERSPECTIVE, coeffs, Image.BICUBIC)
    rng = np.random.default_rng(seed)
    bg = np.clip(rng.normal(150, 18, (ch, cw, 3)), 0, 255).astype('uint8')
    bgim = Image.fromarray(bg)
    white_warped = Image.new('RGB', (W, H), (255, 255, 255)).transform((cw, ch), Image.PERSPECTIVE, coeffs)
    bgim.paste(warped, (0, 0), white_warped.convert('L').point(lambda v: 255 if v > 10 else 0))
    photo = bgim.filter(ImageFilter.GaussianBlur(blur))
    buf = io.BytesIO()
    photo.save(buf, format='JPEG', quality=jpeg_q)
    buf.seek(0)
    return Image.open(buf).convert('RGB').copy(), dlt(src, dst_quad)


def truths(h, CW, CH, M):
    return [[round(x), round(y)] for x, y in (apply_h(h, px, py) for px, py in pc_points(CW, CH, M))]


coords = {}

# sim1: poster A mild warp
photo, h = warp_photo(POST_A, [(420, 300), (2280, 180), (2380, 1620), (300, 1760)], (2600, 2000), 7, 1.2, 80)
photo.save(os.path.join(A, 'sim1.png'))
coords['sim1'] = truths(h, 1856, 1256, 128)

# hardsim (row115): sim1 warp + TL corner and ALL FOUR mid finders glare-
# destroyed (blend 0.85 white, r170 TL / r120 mids) -- the row113/114 case:
# completion + template refine must recover TL (tol 30 in the suite).
arr = np.array(photo).astype(float)
yy, xx = np.mgrid[0:2000, 0:2600]
u_h, q_h = 12, 22
c_h = q_h + 3.5 * u_h
for (px_, py_), rad in [((c_h, c_h), 170), ((1856 / 2, c_h), 120), ((1856 / 2, 1256 - c_h), 120),
                        ((c_h, 1256 / 2), 120), ((1856 - c_h, 1256 / 2), 120)]:
    fx_, fy_ = apply_h(h, px_, py_)
    msk = ((xx - fx_) ** 2 + (yy - fy_) ** 2) < rad * rad
    arr[msk] = arr[msk] * 0.15 + 255 * 0.85
Image.fromarray(arr.astype('uint8')).save(os.path.join(A, 'hardsim.png'))
coords['hardsim'] = coords['sim1']

# harshFB: poster B + glare over TR finder
QUAD_B = [(500, 420), (3900, 300), (4050, 2500), (380, 2660)]
photoB, hB = warp_photo(POST_B, QUAD_B, (4400, 3100), 11, 1.4, 78)
trB = truths(hB, 3488, 2280, 160)
arr = np.array(photoB).astype(float)
yy, xx = np.mgrid[0:3100, 0:4400]
mm = ((xx - trB[1][0]) ** 2 + (yy - trB[1][1]) ** 2) < 300 ** 2
arr[mm] = arr[mm] * 0.25 + 255 * 0.75
Image.fromarray(arr.astype('uint8')).save(os.path.join(A, 'harshFB.png'))
coords['harshFB-glare'] = trB

# harshFA: poster B rotated photo 24deg
rot = photoB.rotate(24, expand=True, fillcolor=(150, 150, 150))
rot.save(os.path.join(A, 'harshFA.png'))


def rot_point(pt, ang, old_wh, new_wh):
    th = math.radians(ang); c, s = math.cos(th), math.sin(th)
    dx, dy = pt[0] - old_wh[0] / 2, pt[1] - old_wh[1] / 2
    return [round(new_wh[0] / 2 + dx * c + dy * s), round(new_wh[1] / 2 - dx * s + dy * c)]


coords['harshFA-rot'] = [rot_point(p, 24, (4400, 3100), rot.size) for p in trB]

# twofinder: poster B fresh warp + wash TL+TR
photoB2, hB2 = warp_photo(POST_B, QUAD_B, (4400, 3100), 3, 1.2, 80)
trB2 = truths(hB2, 3488, 2280, 160)
arr = np.array(photoB2).astype(float)
for cx, cy in [trB2[0], trB2[1]]:
    mm = ((xx - cx) ** 2 + (yy - cy) ** 2) < 220 ** 2
    arr[mm] = arr[mm] * 0.25 + 255 * 0.75
Image.fromarray(arr.astype('uint8')).save(os.path.join(A, 'twofinder.png'))
coords['twofinder'] = trB2

# rot38 / rot215 from sim1 photo
sim1 = Image.open(os.path.join(A, 'sim1.png'))
r38 = sim1.rotate(38, expand=True, fillcolor=(150, 150, 150))
r38.save(os.path.join(A, 'rot38.png'))
coords['rot38-hull'] = [rot_point(p, 38, sim1.size, r38.size) for p in coords['sim1']]
r35 = sim1.rotate(35, expand=True, fillcolor=(150, 150, 150))
r215 = r35.rotate(180)
r215.save(os.path.join(A, 'rot215.png'))
pts215 = [rot_point(p, 35, sim1.size, r35.size) for p in coords['sim1']]
coords['rot215-hull'] = [[r35.size[0] - x, r35.size[1] - y] for x, y in pts215]


def apply_dy_rule(pts):
    """rectify labels by aspect axis + poster-down dy: if identity labelling
    has dy<0 (photo upside-down-ish), labels swap 180 (TL<->BR, TR<->BL)."""
    dy = (pts[2][1] + pts[3][1]) * 0.5 - (pts[0][1] + pts[1][1]) * 0.5
    if dy < 0:
        return [pts[3], pts[2], pts[1], pts[0]]
    return pts


coords['rot38-hull'] = apply_dy_rule(coords['rot38-hull'])
coords['rot215-hull'] = apply_dy_rule(coords['rot215-hull'])

# skew: extreme foreshortening (quadrant mid-finder impostor case, row107)
photoS, hS = warp_photo(POST_B, [(300, 200), (2600, 900), (2700, 2100), (250, 2900)], (4400, 3100), 5, 1.4, 78)
photoS.save(os.path.join(A, 'skew.png'))
coords['skew'] = truths(hS, 3488, 2280, 160)

with open(os.path.join(A, 'coords.json'), 'w') as f:
    json.dump(coords, f, indent=1)
print('assets done:', sorted(coords.keys()))
