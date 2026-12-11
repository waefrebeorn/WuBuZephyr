#!/usr/bin/env python3
"""Real-world scenario generator for the rectify suite (row116).

Builds harsher, physically-motivated phone-photo scenarios from suite
posterA (1856x1256, print margin 128) using the same sim1 projective quad
as the base suite, then applies: lighting gradient, directional motion
blur, thumb occlusion of the BR finder, cylindrical paper curve,
low-light noise/gamma, and a diagonal glare stripe. Writes PNGs plus
DLT/formula ground-truth finder coords merged into coords.json.

Usage: scenarios.py [assets_dir]     (default: persistent suite cache)
Regenerates only its own files; deterministic seeds.
"""
import io
import json
import os
import sys

sys.path.insert(0, os.environ.get("PYLIBS", "/opt/data/shitpost-box/pylibs"))
import numpy as np
from PIL import Image, ImageFilter

A = sys.argv[1] if len(sys.argv) > 1 else "/opt/data/cache/scratch/wubu/suite"
POST_A = os.path.join(A, "posterA.png")
CW, CH, M = 1856, 1256, 128
QUAD = [(420, 300), (2280, 180), (2380, 1620), (300, 1760)]
CANVAS = (2600, 2000)


def homography(p_from, p_to):
    """h such that apply_h(h, x, y) maps p_from points to p_to points."""
    matrix = []
    for (x, y), (X, Y) in zip(p_from, p_to):
        matrix.append([x, y, 1, 0, 0, 0, -X * x, -X * y, X])
        matrix.append([0, 0, 0, x, y, 1, -Y * x, -Y * y, Y])
    Mx = np.array(matrix, dtype=float)
    return np.linalg.solve(Mx[:, :8], Mx[:, 8].copy())


def apply_h(h, x, y):
    d = h[6] * x + h[7] * y + 1.0
    return ((h[0] * x + h[1] * y + h[2]) / d, (h[3] * x + h[4] * y + h[5]) / d)


def pc_points(cw, ch, m):
    u = max(2, m // 10)
    q = (m - 7 * u) // 2
    c = q + 3.5 * u
    return [(c, c), (cw - c, c), (c, ch - c), (cw - c, ch - c)]


def warp_photo(poster_path, seed=7, blur=1.2, jpeg_q=80):
    im = Image.open(poster_path).convert("RGB")
    W, H = im.size
    src = [(0, 0), (W, 0), (W, H), (0, H)]
    h = homography(src, QUAD)  # poster -> photo (truths)
    hinv = homography(QUAD, src)  # photo -> poster (PIL coeffs direction)
    coeffs = tuple(hinv) + (1.0,)
    cw, ch = CANVAS
    warped = im.transform((cw, ch), Image.PERSPECTIVE, coeffs, Image.BICUBIC)
    rng = np.random.default_rng(seed)
    bg = np.clip(rng.normal(150, 18, (ch, cw, 3)), 0, 255).astype("uint8")
    bgim = Image.fromarray(bg)
    white = Image.new("RGB", (W, H), (255, 255, 255)).transform(
        (cw, ch), Image.PERSPECTIVE, coeffs)
    bgim.paste(warped, (0, 0), white.convert("L").point(lambda v: 255 if v > 10 else 0))
    photo = bgim.filter(ImageFilter.GaussianBlur(blur))
    buf = io.BytesIO()
    photo.save(buf, format="JPEG", quality=jpeg_q)
    buf.seek(0)
    return Image.open(buf).convert("RGB").copy(), h


def save_jpg(im, name, q=85):
    p = os.path.join(A, name + ".png")
    im.save(p, format="JPEG", quality=q)  # rectify reads PNG-store/JPEG-content? no:
    im.save(p)  # PNG container (rectify PNG reader requires real PNG)
    return p


def main():
    if not os.path.exists(POST_A):
        sys.exit("posterA.png missing in %s -- run rectify_suite.sh once first" % A)
    base, h = warp_photo(POST_A)
    arr0 = np.array(base).astype(float)
    Hh, Ww = arr0.shape[:2]
    yy, xx = np.mgrid[0:Hh, 0:Ww]
    truths_sim1 = [[round(x), round(y)] for x, y in
                   (apply_h(h, px, py) for px, py in pc_points(CW, CH, M))]
    coords = {}
    cpath = os.path.join(A, "coords.json")
    if os.path.exists(cpath):
        coords = json.load(open(cpath))

    # 1. lighting gradient: 0.45 left -> 1.15 right
    ramp = 0.45 + 0.70 * (xx / Ww)
    im = Image.fromarray(np.clip(arr0 * ramp[..., None], 0, 255).astype("uint8"))
    save_jpg(im, "scen_gradient")
    coords["scen_gradient"] = truths_sim1

    # 2. directional motion blur: line kernel len 17 at 20 degrees (FFT conv)
    ang = np.radians(20)
    ksize = 17
    t = np.linspace(-(ksize // 2), ksize // 2, ksize)
    kx = np.round(t * np.cos(ang)).astype(int)
    ky = np.round(t * np.sin(ang)).astype(int)
    kern = np.zeros((ksize, ksize))
    for dx, dy in zip(kx, ky):
        kern[dy + ksize // 2, dx + ksize // 2] += 1.0
    kern /= kern.sum()
    # ROW118 BUG FIX: the old FFT convolution (rfft2 of ifftshift-padded kernel
    # times rfft2 of the unpadded image) does NOT implement the blur -- it
    # destroys content (measured: TL finder row flat ~45, poster gone; the
    # scen_motion XFAIL was partly this bug, not pure blur). Shift-average
    # along the kernel taps is the true motion blur (verified row profile).
    def motion_blur(img, taps):
        acc = np.zeros_like(img)
        for dx_, dy_ in taps:
            acc += np.roll(np.roll(img, dy_, axis=0), dx_, axis=1)
        return acc / len(taps)
    taps17 = list(zip(kx.tolist(), ky.tolist()))
    blurred = motion_blur(arr0, taps17)
    im = Image.fromarray(np.clip(blurred, 0, 255).astype("uint8"))
    save_jpg(im, "scen_motion")
    coords["scen_motion"] = truths_sim1

    # 2b. milder motion blur len 9 (row118, handoff queue #3): pass-level
    # candidate. Blur thresholds are module-relative (EndureQR controlled
    # test: Gaussian cliff 0.5->0.6 module); len9 at um~13px photo = 0.69
    # module along motion. Kernel built exactly as len17 above.
    for nm_, ks_ in [("scen_motion9", 9), ("scen_motion13", 13), ("scen_motion21", 21), ("scen_motion25", 25)]:
        t2 = np.linspace(-(ks_ // 2), ks_ // 2, ks_)
        kx2 = np.round(t2 * np.cos(ang)).astype(int)
        ky2 = np.round(t2 * np.sin(ang)).astype(int)
        kern2 = np.zeros((ks_, ks_))
        for dx2, dy2 in zip(kx2, ky2):
            kern2[dy2 + ks_ // 2, dx2 + ks_ // 2] += 1.0
        kern2 /= kern2.sum()
        blurred2 = motion_blur(arr0, list(zip(kx2.tolist(), ky2.tolist())))
        im2 = Image.fromarray(np.clip(blurred2, 0, 255).astype("uint8"))
        save_jpg(im2, nm_)
        coords[nm_] = truths_sim1

    # 3. thumb occlusion: dark ellipse over BR finder (photo coords)
    brx, bry = truths_sim1[3]
    arr = arr0.copy()
    msk = ((xx - brx) / 300.0) ** 2 + ((yy - bry) / 210.0) ** 2 < 1.0
    arr[msk] = arr[msk] * 0.25 + np.array([58.0, 46.0, 40.0]) * 0.75
    im = Image.fromarray(np.clip(arr, 0, 255).astype("uint8")).filter(ImageFilter.GaussianBlur(2.0))
    save_jpg(im, "scen_occlude")
    coords["scen_occlude"] = truths_sim1

    # 4. cylindrical curve: frontal poster bent around vertical axis.
    # Forward point map (for truths): poster -> flat rect (photo canvas
    # scaled) -> cylinder. Render by inverse mapping per output pixel.
    poster = np.array(Image.open(POST_A).convert("RGB")).astype(float)
    PH, PW = poster.shape[:2]
    cx = Ww / 2.0
    R = 2600.0  # cylinder radius px (gentle curl)
    # output pixel (X,Y) -> angle theta=(X-cx)/R -> flat x = cx + R*sin(theta)... 
    # we define forward: flat point xf -> X = cx + R*sin((xf-cx)/R); inverse:
    # xf = cx + R*asin(clamp((X-cx)/R))
    ratio = np.clip((xx - cx) / R, -0.98, 0.98)
    xf = cx + R * np.arcsin(ratio)
    # flat canvas is the poster scaled to fill width with the sim1 quad's
    # average perspective replaced by straight rect [300..2380]x[180..1620]:
    # map flat (xf,yy) -> poster via bilinear rect [300,2380]x[180,1620] -> poster
    px = (xf - 300) / (2380 - 300) * (PW - 1)
    py = (yy - 180) / (1620 - 180) * (PH - 1)
    x0 = np.clip(np.floor(px).astype(int), 0, PW - 2)
    y0 = np.clip(np.floor(py).astype(int), 0, PH - 2)
    fx = np.clip(px - x0, 0, 1)[..., None]
    fy = np.clip(py - y0, 0, 1)[..., None]
    inside = (px >= 0) & (px <= PW - 1) & (py >= 0) & (py <= PH - 1)
    rng = np.random.default_rng(3)
    out = np.clip(rng.normal(150, 18, (Hh, Ww, 3)), 0, 255)
    sample = (poster[y0, x0] * (1 - fx) * (1 - fy) + poster[y0, x0 + 1] * fx * (1 - fy)
              + poster[y0 + 1, x0] * (1 - fx) * fy + poster[y0 + 1, x0 + 1] * fx * fy)
    out[inside] = sample[inside]
    # shading: darker at curl edges
    shade = 0.75 + 0.25 * np.abs(ratio)
    out *= shade[..., None]
    im = Image.fromarray(np.clip(out, 0, 255).astype("uint8")).filter(ImageFilter.GaussianBlur(1.0))
    save_jpg(im, "scen_curve")
    # truths: poster pc -> flat rect point -> cylinder forward
    ctr = []
    for (ppx, ppy) in pc_points(CW, CH, M):
        fxr = 300 + (ppx / (PW - 1)) * (2380 - 300)
        fyr = 180 + (ppy / (PH - 1)) * (1620 - 180)
        X = cx + R * np.sin((fxr - cx) / R)
        ctr.append([round(X), round(fyr)])
    coords["scen_curve"] = ctr

    # 5. low light: x0.35, gamma 1.25, sigma 10 noise
    rng = np.random.default_rng(5)
    arr = np.clip(((arr0 / 255.0) ** 1.25) * 0.35 * 255 + rng.normal(0, 10, arr0.shape), 0, 255)
    im = Image.fromarray(arr.astype("uint8"))
    save_jpg(im, "scen_lowlight")
    coords["scen_lowlight"] = truths_sim1

    # 6. diagonal glare stripe across the middle (alpha 0.65 white band)
    tanc = np.radians(-24)
    dist = np.abs((xx - Ww / 2) * np.sin(tanc) - (yy - Hh / 2) * np.cos(tanc))
    arr = arr0.copy()
    band = dist < 150
    arr[band] = arr[band] * 0.35 + 255 * 0.65
    im = Image.fromarray(np.clip(arr, 0, 255).astype("uint8")).filter(ImageFilter.GaussianBlur(3.0))
    save_jpg(im, "scen_glare")
    coords["scen_glare"] = truths_sim1

    json.dump(coords, open(cpath, "w"), indent=1)
    print("scenarios written:", sorted(k for k in coords if k.startswith("scen_")))


if __name__ == "__main__":
    main()
