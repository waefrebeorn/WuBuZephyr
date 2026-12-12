# WuBuZephyr

**High-fidelity audio ⇄ image codec.** Music in, poster out — and the poster
decodes back to audio. Built on the Zephyr-HD codec (James Taylor /
WaefreBeorn, `wubuwizard` commit `c186d22`, 2 Oct 2025), slermed to pure
C11, and improved at every layer: better fidelity per pixel, longer
duration per poster, multichannel Dolby Atmos packing, and GAAD
(golden-subdivision) poster layouts.

> Train your audio AI on superior audio images. The PNG is the file.

## Why images?

An 8-bit RGB image is a dense, universal, human- *and* machine-readable
container: 3 channels × arbitrary pixels, lossless in PNG, viewable
anywhere, and shaped exactly like the tensors image models train on.
Zephyr packs a spectrogram's **magnitude and phase** into the three
channels so the round trip is waveform-shaped reconstruction, not
Griffin-Lim guesswork:

- **R** — log magnitude, 140 dB span mapped to [0, 255]
- **G** — sin(phase) mapped [-1, 1] → [0, 255]
- **B** — cos(phase) mapped [-1, 1] → [0, 255]

Plus, per tile: a left side-bar with the mean spectrum profile, a right
side-bar carrying the exact peak amplitude (decoder restores absolute
level from it), and a chroma bar along the bottom. v2 tiles add a
self-describing header strip (magic, version, resolution, sample rate,
FFT size, duration, band count, flags) so a poster decodes itself
without a sidecar.

## Layout of a tile

```
┌──────────────────────────────────────────────┐
│ ZS│ header strip (v2 only, 16 px)            │← self-describing params
├─┬──────────────────────────────────────────┬─┤
│ │ SUB      (0–100 Hz)                      │p│
│ │ BASS     (100–300 Hz)                    │e│
│p│ LOWMID   (300–1k)      R=mag G=sin B=cos │a│
│r│ MID      (1k–2.5k)     9 mel-warped      │k│
│o│ PRESENCE (2.5k–5k)     basins,           │ │
│f│ BRILLIANCE (5k–8k)     complex-domain    │ │
│i│ AIRLO    (8k–12k)      resize            │ │
│l│ AIR      (12k–16k)                      │ │
│e│ HARMONICS (16k–24k)                      │ │
├─┼──────────────────────────────────────────┼─┤
│ │ chroma field (HSV)                       │ │
└─┴──────────────────────────────────────────┴─┘
  left bar = mean spectrum profile (band-tinted in v2)
```

## v2 fidelity improvements over the 2025 original

Measured on the built-in test (harmonic stack + burst, 4 s):

| mode | @512 | @1024 |
|---|---|---|
| legacy (original algorithm) | 5.7 dB SNR | warp-flawed* |
| **v2** | **22.7 dB** | **21.6 dB** |
| v2 + Griffin-Lim ×8 | — | **23.1 dB** |

\* The original design ties STFT hop to image width with integer
truncation; at some resolutions the frame count ≠ column count and the
time axis warps, decorrelating phase. v2 fixes this structurally.

What changed:

1. **Exact time mapping** — frames are placed at exact fractional sample
   positions (`round(f·(N−1)/(frames−1))`), one STFT frame per image
   column. No time-axis resize (phase can't survive being interpolated
   in time), no warp. This alone took the codec from ~5 dB to ~22 dB.
2. **Complex-domain resize** — magnitude, `mag·sin`, `mag·cos` are
   resized as three linear planes (peaks survive averaging, phase is
   magnitude-weighted), dB conversion happens *after* resize.
   (dB-domain averaging crushes spectral peaks — measured −2 dB.)
3. **Mel-warped band rows** — 9 frequency basins get rows by mel
   proportion: bass basins get *more* rows than STFT bins (peak-safe
   upscale), highs fewer. The original's fixed bar heights upscaled
   bass bins ~15× from nothing and downscaled harmonics ~3× into mush.
4. **Full 140 dB range** — the original clamped magnitude at −80 dB
   into a 140 dB span, wasting half the R channel. v2 uses it all.
5. **Self-describing header** — v2 tiles carry their parameters in the
   top strip; `decode` needs no sidecar and no flags.
6. **Griffin-Lim polish (optional)** — `--gl N` projects the decoded
   spectrogram back to STFT-consistency using stored phase as init.

Legacy mode (`--legacy`) reproduces the original layout exactly
(pixel-compatible both directions with the Python codec — verified:
C decodes Python posters at 12.9 dB SNR on the test signal, Python
decodes C posters at 5.1 dB, matching each side's self-decode).

## Duration & resolution strategies

A tile is one segment (default 4 s). Posters pack many tiles;
see [`docs/STRATEGIES.md`](docs/STRATEGIES.md) for the full matrix.
Headline rules:

- **More pixels per second = more fidelity.** A 1024² tile per 4 s is
  the proven sweet spot; 512² still yields ~20 dB on stable material.
- **Longer segments per tile trade time resolution for capacity.**
  Hop must stay ≤ FFT/2 for overlap-add coverage: at 1024², ~20 s/tile
  is the practical ceiling at n_fft 2048. Prefer more tiles over
  longer tiles.
- **Panel configs**: segment-per-tile posters scale any canvas —
  2048² @512 = 8 s stereo… 5120² @512 = 94 tiles = 47 segments ≈ 3 min
  stereo in one image. GAAD ordering (below) makes the layout
  navigable at any size.
- **Atmos**: one tile per channel (7.1 bed + objects), atlas grid +
  machine-readable header strip + JSON sidecar. See
  [`zephyr_atmos.py`](zephyr_atmos.py) and the C `atmos-encode`.

## GAAD poster packing

Posters use **GAAD** (Golden Aspect Adaptive Decomposition, see
`wubuwizard/THEORY/papers/GAAD-WuBu-ST1.md`): recursive golden
subdivision of the canvas into nested square boxes with φ proportions,
spiral reading flow. In Zephyr posters the full tile grid keeps 100%
capacity while the golden subdivision defines the reading order —
biggest boxes first, time flowing along the φ descent — so a poster is
navigable by eye and by model at thumbnail scale and full resolution
alike. Adaptive per-box resolution (loud/complex segments get larger
tiles) is the documented next step; v2 tiles are self-describing, so
mixed-resolution posters already decode correctly tile-by-tile.

## Quick start

C11 (no dependencies beyond libm):

```sh
cd c11 && make          # builds ./zephyr
./zephyr test           # fidelity self-test (legacy vs v2, PNG round-trip)
./zephyr encode in.wav tile.png --res 1024            # v2 tile
./zephyr decode tile.png out.wav                      # self-describing
./zephyr encode in.wav tile.png --res 512 --legacy    # 2025-compatible
./zephyr atmos-encode song71.wav poster.png --res 512 # 7.1 + objects
./zephyr atmos-decode poster.png back.wav
./zephyr poster-encode song.mp3 poster.png --poster 5120 --res 512
./zephyr poster-decode poster.png back.wav
```

Python (original codec + Atmos extension + bench):

```sh
pip install librosa soundfile scikit-image pillow numpy
python3 demo.py                       # synthetic 7.1+objects round-trip report
python3 encode_song.py song.mp3 out/ --res 512   # whole-song legacy poster
python3 bench.py --mp3 song.mp3       # EBU SQAM + synth fidelity bench
```

## Fidelity bench

`bench.py` measures SNR, correlation, worst-second segmental SNR,
spectral convergence, per-basin SNR, RMS error, transient lag and HF
energy preservation against EBU SQAM reference recordings (castanets,
glockenspiel, harpsichord, quartet, violoncello, trumpet, speech), a
synthetic stress suite, and real music. Latest numbers land in
[`docs/STRATEGIES.md`](docs/STRATEGIES.md).

## Provenance

- 2 Oct 2025 — Zephyr-HD encoder/decoder committed in
  `waefrebeorn/wubuwizard` (`wubumind_codec.py`, commit `c186d22`):
  five harmonic bands, 140 dB / 48 kHz design, chroma + side profile
  bars, full encoder+decoder in one file.
- Mar 2026 — VHF canvas work (`vhf_audio.py`) integrates the
  spectrographic representation into video canvases; later SLERMed to
  pure C11 in `waefrebeorn/WuBuMath`.
- This repo — the C11 slerm of Zephyr-HD (`c11/`), v2 fidelity rebuild,
  Atmos multichannel packing, GAAD posters, and the SQAM bench.

Honest limits: PNG storage is lossless; the lossy step is the
bin↔row resize inside each band (that's where resolution buys
fidelity). This is an archival / AI-training / poster codec, not a
replacement for ADM/BWF delivery masters.

## License

MIT — see [LICENSE](LICENSE).

## Resolution ladder (`--res N`, row126)

Every tile edge from 256 to 8192 is a named rung; `--res` alone selects the
measured-matched FFT (explicit `--fft N` always overrides; FFT must be a
power of two >= 256, enforced loud). Header stores both `res/16` and
`n_fft/256`, so res must be a multiple of 16. Poster sidecars record
per-tile `n_fft` for the composite tier.

| rung (tile edge) | matched FFT | notes (4 s measured, suite synth) |
|---|---|---|
| 256 | 1024 | logspec 0.209 (vs 0.455 @fft2048); waveform SNR 6.4 vs 9.5 trade |
| 320–512 | 1024 | 512: 0.216 / 20.8 dB (was 0.317 / 20.2 @2048) |
| 640–1024 | 1024 | 1024: 0.140 / 25.2 dB (was 0.223 / 21.6) |
| 1536–8192 | 1024 | 2048: 0.062 / 26.2 dB (was 0.130 / 24.3); gains flatten past 4096 |

Print/photo tier still follows rows 63–65: res384 print-margin posters for
camera capture, res512+ for screen/JPEG tiers. Mixed-res posters pick the
rung by leaf area (existing tiers 1024/512/256, each ladder-matched).

## Pack modes (`--gate N` bitfield, all optional, SNR-neutral unless noted)

| bit | value | name | effect |
|---|---|---|---|
| 1 | `--gate 1` | gamma | sqrt-balanced R (quiet-bin lift) |
| 2 | `--gate 2` | gated phasor | black floor where quiet; divide-inverts |
| 4 | `--gate 4` | basin-norm | per-basin normalization (DADASPEC-style), peaks in header |
| 8 | `--gate 8` | freq-flip | bass at bottom (standard spectrogram) |
| 16 | `--gate 16` | jpeg-safe | 8×8 block-averaged magnitude + GL phase rebuild |
| 32 | `--gate 32` | thermal | plasma-RGB magnitude + alpha=phase (RGBA; needs alpha-capable transport: PNG/WebP) |
| 64 | `--gate 64` | grey-mag | R=G=B=magnitude; survives JPEG 4:2:0 spectrally (+ `--gl 64` decode) |
| 1024 | `--gate 1024` | readability | 50 dB basin window + noise-floor guard (implies basin bit; with 32+8 = 1068) |
| 2048 | `--gate 2048` | cividis | CVD-safe blue->yellow thermal ramp (implies thermal bit; +1024+32+8+4 = 3116) |
| 4096 | `--gate 4096` | hilbert-fold | in-tile Hilbert-curve feature permutation, exact inverse decode (lossless; +1068 = 5164) |
| 8192 | `--gate 8192` | oklab-plasma | plasma anchors interpolated in Oklab perceptual space (implies thermal bit) |

Recommended readable config: `--gate 1068 --depth16` (thermal spectrogram
tiles humans/VLMs can read; fidelity-neutral). Fidelity config:
`--gate 14 --res 1024`. Transport: `--gate 64 --gl 64` (4:2:0 spectral
tier). Also: `--depth16` (16-bit PNG), `--alpha-resid`
(alpha = magnitude residual), `--pred` (predictive phasor —
measured dominated, research only), `--gl N` (Griffin-Lim decode
iterations), `--dur 8` (8 s tiles). Full variety catalog:
`docs/CATALOG.md`. Research: `docs/RESEARCH.md`, `docs/RESEARCH_100.md`,
transport/cram laws: `docs/IMAGE_COMPRESSION.md`.

Env knobs (decode): `ZY_GL_TOL` (early-stop tolerance, default 0.01),
`ZY_GL_EARLYSTOP=0` (disable), `ZY_GL_DEBUG=1` (print stop iterations),
`ZY_GL_FAST=1`/`ZY_GL_BETA` (FGLA momentum — measured negative, off),
`ZY_DEBUG_FLUX=1` (onset diagnostics; output-neutral since the audit),
`ZY_RECTIFY_BLUR=1` (halftone descreen pre-blur for rectify).

## Current state (measured, catalog rows 25-187)

Every v2 tile now carries **vision furniture** in decoder-free zones
(zero measured damage: test SNRs and legacy bytes identical):
QR-style finder targets, a plasma calibration ramp + gray patches,
per-second **warmth blocks** (spectral centroid → color temperature),
**onset spikes** (masked spectral flux), and second ticks. The whole
vision layer stays readable after JPEG q75 4:2:0.

Poster layouts in `gaad-shapes` (per-tile exact PNGs + JSON sidecar;
composite is the map, tiles are the data):

- **golden cascade** (default): φ-guillotine subdivision, golden-*time*
  durations. (Fractal-mini whole-canvas embedding exists but is OPT-IN:
  measured harmful to composite decode, row178.)
- **`--hilbert`**: pow2 grid in Hilbert-curve order — measured best
  locality on real music (corr 0.304 vs row-major 0.066), path-continuous.
  `--hilbert N`: arbitrary cell count (aspect-fit grid in downmapped
  curve order; clamped to leaf cap and audio duration).
- **`--mixed-res`**: per-leaf tile res matched to leaf display size over
  the full 256..8192 ladder (row126-127); halves golden composite loss
  (row172). Resolutions and FFT sizes self-describe in tile headers.
- **`--octave`**: next-rung companion file per tile; rescues occluded
  leaves in gaad-decode fallback (verified row175).
- **`--print-margin N`**: quiet zone + QR-style corner/mid-edge finders,
  edge ticks, step bars — for phone-photo recovery (`rectify`).
- **`--parity K`**: GF(256) Vandermonde parity files (K≤32); `gaad-repair`
  reconstructs any m≤K lost/corrupt exact tiles byte-identical
  (P₀ = XOR, backward compatible with row94 posters).

Flagship artifact (full 187 s song): v4 — Hilbert 3168×1960 `--gate 64
--depth16`, print margin 160, 64 tiles + 64 octave companions + 2 GF
parity files; photo/inverted/diagonal-destroyed phone sims all decode
full-length (logspec 0.228/0.228/0.255).

Transport laws (honest, no cheating): phasor packs survive JPEG
4:4:4 at PNG parity and die at 4:2:0 (subsampling, not DCT, is the
killer); thermal packs need alpha (PNG/WebP-lossless parity); grey-mag
+ GL is the 4:2:0 spectral-survival tier. Failed experiments
(block-chroma, YCbCr-native, block-8) are documented in the catalog.

Stereo spatial pack: `quat-encode`/`quat-decode` (Q = L + jR, RGBA16,
27.3 dB round-trip) and `quat-vision` (Marshall mapping: brightness =
magnitude, hue = IID pan, saturation = IPD coherence, log-freq warp).

Recovery tiers, best to last resort: exact per-tile files (GF-parity
repaired byte-identical by `gaad-repair`; `gaad-decode` auto-repairs) >
octave hi-res companions (score-triggered fallback) >
composite-only `gaad-decode poster.png out.wav` (sidecar gate/peaks
repair the ZH header; spectral envelope + level recover, waveform
phase does not survive composite downsampling) > alignment +
silence-fill degenerate tiles (timeline preserved).

Print/photo tier (`rectify photo.png out.png sidecar.json`): QR-finder
detection + homography (sub-pixel audited), mid-edge LSQ anchors,
finder recovery ladder (3-corner completion + re-detection → 2-corner
adjacent/diagonal hypotheses → pair cascade → hull rescue), impostor
guards (quad validation, snap-verify, mid-agreement audit), aspect-
axis label normalization, warmth-cue auto-flip for inverted photos,
threshold retries on isolation failure. Regression suite:
`tools/rectify_suite.sh` (7 generated sims, deterministic assets).
Teaching aid: `refstrip` / `--ref-margin` renders six known tokens
(silence/tones/harmonics/noise/clicks) through the identical pipeline
as a few-shot reference strip beside any poster.

