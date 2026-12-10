"""
zephyr_atmos.py -- Zephyr-HD multichannel / Dolby Atmos bed+objects extension.

The original Zephyr-HD codec (wubumind_codec.py, wubuwizard commit c186d22,
2 Oct 2025) encodes ONE mono channel into one square image:
    R = log-magnitude (140 dB scale), G = sin(phase), B = cos(phase)
with a mean-spectrum profile in the left side bar and the exact peak
amplitude stored uniformly in the right side bar.

This module scales that exact scheme to multichannel immersive audio:

  * Every channel (7.1 bed: L R C LFE Ls Rs Lrs Rrs, plus each Atmos object
    channel) gets its own Zephyr tile, encoded by the ORIGINAL encoder.
  * Tiles are assembled into one poster atlas (3-column grid). Any channel
    count works; objects simply add rows.
  * A machine-readable header strip runs across the top of the poster:
    one 16x16 block per channel holding (index, peak, kind) as pixel
    values -- kind 0 = bed, 1 = object. A JSON sidecar with the full
    channel map sits next to the PNG (the strip is the in-image backup).
  * Decoding splits the atlas back into tiles, runs the ORIGINAL decoder
    per channel, and stacks the results into a multichannel WAV.

Honest fidelity notes (measured by demo.py):
  * PNG storage is lossless; the lossy step is the STFT-bin <-> pixel-row
    resize inside each band. Round-trip SNR therefore rises with tile
    resolution (--res) and with n_fft matched to the band layout.
  * Phase survives as sin/cos pairs per resized bin, which is what makes
    the reconstruction waveform-shaped instead of noise-shaped.
  * This is an audio-to-image codec for archival / AI-training / poster
    purposes -- it is not a replacement for ADM/BWF delivery masters.

Usage:
    python zephyr_atmos.py encode poster.wav outdir --res 1024
    python zephyr_atmos.py decode outdir/poster_zephyr_atmos.png
"""

import argparse
import json
from pathlib import Path

import numpy as np
import soundfile as sf
import librosa
from PIL import Image

from wubumind_codec import WubumindCodecZephyrEncoder, WubumindCodecZephyrDecoder

# Standard 7.1 bed order (also the ADM bed speaker order).
BED_71 = ["L", "R", "C", "LFE", "Ls", "Rs", "Lrs", "Rrs"]
HEADER_H = 16          # header strip height in pixels
HEADER_BLOCK = 16      # pixels per channel block in the header strip
GRID_COLS = 3


def _channel_names(n):
    names = []
    for i in range(n):
        if i < len(BED_71):
            names.append(BED_71[i])
        else:
            names.append(f"Obj{i - len(BED_71) + 1}")
    return names


def _read_audio(path, target_sr):
    """Read any channel count, resample to target_sr if needed. Returns (ch x samples)."""
    y, sr = sf.read(str(path), always_2d=True, dtype="float32")
    y = y.T  # channels x samples
    if sr != target_sr:
        y = np.stack([librosa.resample(ch, orig_sr=sr, target_sr=target_sr) for ch in y])
    return y, target_sr


def encode_atmos(input_path, output_dir, res=1024, duration_secs=4.0, sr=48000):
    """Encode a multichannel WAV (7.1 bed + objects) into one Zephyr poster PNG + JSON sidecar."""
    output_dir = Path(output_dir)
    output_dir.mkdir(parents=True, exist_ok=True)
    y, sr_used = _read_audio(input_path, sr)
    nch = y.shape[0]
    names = _channel_names(nch)

    encoder = WubumindCodecZephyrEncoder(
        sample_rate=sr_used, duration_secs=duration_secs,
        image_width=res, image_height=res, debug=False)

    tiles = []
    peaks = []
    for ch in range(nch):
        peak = float(np.max(np.abs(y[ch]))) if y[ch].size else 0.0
        peaks.append(peak)
        tiles.append(encoder.generate_from_audio_data(y[ch]))

    rows = int(np.ceil(nch / GRID_COLS))
    atlas_w, atlas_h = GRID_COLS * res, rows * res + HEADER_H
    atlas = np.zeros((atlas_h, atlas_w, 3), dtype=np.uint8)
    for idx, tile in enumerate(tiles):
        r, c = divmod(idx, GRID_COLS)
        atlas[HEADER_H + r * res: HEADER_H + (r + 1) * res, c * res:(c + 1) * res] = tile

    # Header strip: per-channel 16x16 block = (index/255, peak, kind bed=0/object=1).
    for idx in range(nch):
        kind = 0.0 if idx < len(BED_71) else 1.0
        x0 = idx * HEADER_BLOCK
        if x0 + HEADER_BLOCK <= atlas_w:
            atlas[0:HEADER_H, x0:x0 + HEADER_BLOCK, 0] = int(round(idx / 255.0 * 255))
            atlas[0:HEADER_H, x0:x0 + HEADER_BLOCK, 1] = int(round(min(peaks[idx], 1.0) * 255))
            atlas[0:HEADER_H, x0:x0 + HEADER_BLOCK, 2] = int(round(kind * 255))

    stem = Path(input_path).stem
    png_path = output_dir / f"{stem}_zephyr_atmos_{res}.png"
    Image.fromarray(atlas).save(png_path)

    sidecar = {
        "codec": "Zephyr-HD Atmos extension (per-channel wubumind_codec tiles)",
        "source": str(input_path),
        "sample_rate": sr_used,
        "duration_secs_requested": duration_secs,
        "tile_res": res,
        "grid_cols": GRID_COLS,
        "header_height": HEADER_H,
        "channels": [
            {"index": i, "name": names[i],
             "kind": "bed" if i < len(BED_71) else "object",
             "peak": peaks[i]}
            for i in range(nch)
        ],
    }
    json_path = output_dir / f"{stem}_zephyr_atmos_{res}.json"
    json_path.write_text(json.dumps(sidecar, indent=2))
    print(f"Encoded {nch} channels ({len(BED_71) if nch>=8 else nch} bed + {max(0, nch-len(BED_71))} objects)")
    print(f"  poster : {png_path}  ({atlas_w}x{atlas_h})")
    print(f"  sidecar: {json_path}")
    return png_path, json_path


def decode_atmos(png_path, output_dir=None, sr=48000):
    """Decode a Zephyr Atmos poster back to a multichannel WAV (sidecar JSON required beside it)."""
    png_path = Path(png_path)
    sidecar_path = png_path.with_suffix(".json")
    if not sidecar_path.exists():
        raise FileNotFoundError(
            f"Sidecar {sidecar_path} missing -- the poster header strip alone does not "
            "carry duration/resolution; keep the JSON with the PNG.")
    meta = json.loads(sidecar_path.read_text())
    res = meta["tile_res"]
    nch = len(meta["channels"])
    duration = meta["duration_secs_requested"]

    with Image.open(png_path) as img:
        atlas = np.array(img.convert("RGB"))

    decoder = WubumindCodecZephyrDecoder(
        sample_rate=meta.get("sample_rate", sr), duration_secs=duration,
        image_width=res, image_height=res, debug=False)

    chans = []
    for idx in range(nch):
        r, c = divmod(idx, GRID_COLS)
        y0 = HEADER_H + r * res
        tile = atlas[y0:y0 + res, c * res:(c + 1) * res]
        chans.append(decoder.decode_from_image_data(tile.astype(np.float32) / 255.0))

    y = np.stack(chans).T  # samples x channels
    out_dir = Path(output_dir) if output_dir else png_path.parent
    out_dir.mkdir(parents=True, exist_ok=True)
    wav_path = out_dir / f"{png_path.stem}_decoded.wav"
    sf.write(str(wav_path), y, meta.get("sample_rate", sr), subtype="FLOAT")
    print(f"Decoded {nch} channels -> {wav_path} ({y.shape[1]}s x {y.shape[0]}ch)")
    return wav_path


def main_cli():
    parser = argparse.ArgumentParser(description="Zephyr-HD Atmos: multichannel audio <-> poster PNG")
    sub = parser.add_subparsers(dest="command", required=True)
    pe = sub.add_parser("encode")
    pe.add_argument("input_path")
    pe.add_argument("output_dir")
    pe.add_argument("--res", type=int, default=1024)
    pe.add_argument("--duration", type=float, default=4.0)
    pe.add_argument("--sr", type=int, default=48000)
    pd = sub.add_parser("decode")
    pd.add_argument("input_path")
    pd.add_argument("output_dir", nargs="?", default=None)
    pd.add_argument("--sr", type=int, default=48000)
    args = parser.parse_args()
    if args.command == "encode":
        encode_atmos(args.input_path, args.output_dir, res=args.res,
                     duration_secs=args.duration, sr=args.sr)
    elif args.command == "decode":
        decode_atmos(args.input_path, args.output_dir, sr=args.sr)


if __name__ == "__main__":
    main_cli()
