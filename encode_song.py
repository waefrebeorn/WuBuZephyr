"""
encode_song.py -- whole-song Zephyr poster: every 4 s segment of a stereo
file becomes an L/R pair of Zephyr-HD tiles in one atlas poster.

    python encode_song.py input.mp3 outdir --res 512
    python encode_song.py input.mp3 outdir --res 1024 --cols 2

Layout: tiles in decode order L0 R0 L1 R1 ... left-to-right, top-to-bottom.
A JSON manifest records segment times so any frame of the song can be
located and decoded on its own.
"""

import argparse
import json
from pathlib import Path

import numpy as np
import soundfile as sf
from PIL import Image

from wubumind_codec import WubumindCodecZephyrEncoder, WubumindCodecZephyrDecoder

SR = 48000
SEG = 4.0


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("input_path")
    ap.add_argument("output_dir")
    ap.add_argument("--res", type=int, default=512)
    ap.add_argument("--cols", type=int, default=4, help="tiles per poster row (even: L/R pairs)")
    args = ap.parse_args()
    out = Path(args.output_dir)
    out.mkdir(parents=True, exist_ok=True)

    y, sr = sf.read(args.input_path, always_2d=True, dtype="float32")
    if sr != SR:
        import librosa
        y = np.stack([librosa.resample(c, orig_sr=sr, target_sr=SR) for c in y.T], axis=1)
    nseg = int(np.ceil(len(y) / (SR * SEG)))
    enc = WubumindCodecZephyrEncoder(sample_rate=SR, duration_secs=SEG,
                                     image_width=args.res, image_height=args.res, debug=False)
    tiles = []
    for s in range(nseg):
        seg = y[s * int(SR * SEG):(s + 1) * int(SR * SEG)]
        for ch in range(2):
            tiles.append(enc.generate_from_audio_data(seg[:, ch].copy()))
        print(f"segment {s+1}/{nseg}")
    cols = args.cols
    rows = int(np.ceil(len(tiles) / cols))
    atlas = np.zeros((rows * args.res, cols * args.res, 3), dtype=np.uint8)
    for i, t in enumerate(tiles):
        r, c = divmod(i, cols)
        atlas[r * args.res:(r + 1) * args.res, c * args.res:(c + 1) * args.res] = t
    stem = Path(args.input_path).stem
    png = out / f"{stem}_zephyr_poster_{args.res}.png"
    Image.fromarray(atlas).save(png)
    manifest = {"source": str(args.input_path), "sr": SR, "seg_secs": SEG,
                "res": args.res, "cols": cols, "segments": nseg,
                "layout": "tiles L0 R0 L1 R1 ... row-major",
                "duration_secs": len(y) / SR}
    (out / f"{stem}_zephyr_poster_{args.res}.json").write_text(json.dumps(manifest, indent=2))
    print(f"Poster {png} ({atlas.shape[1]}x{atlas.shape[0]}), {len(tiles)} tiles")

    # Round-trip check on segment 0 and a mid segment.
    dec = WubumindCodecZephyrDecoder(sample_rate=SR, duration_secs=SEG,
                                     image_width=args.res, image_height=args.res, debug=False)
    for s in (0, nseg // 2):
        seg = y[s * int(SR * SEG):(s + 1) * int(SR * SEG)]
        for ch, nm in ((0, "L"), (1, "R")):
            tile = tiles[2 * s + ch].astype(np.float32) / 255.0
            est = dec.decode_from_image_data(tile)
            ref = seg[:, ch].astype(np.float64)[:len(est)]
            err = ref - est
            snr = 10 * np.log10(np.sum(ref ** 2) / max(np.sum(err ** 2), 1e-30))
            corr = float(np.corrcoef(ref, est)[0, 1])
            print(f"seg {s} {nm}: SNR {snr:.2f} dB corr {corr:.4f}")


if __name__ == "__main__":
    main()
