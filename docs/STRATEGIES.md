# Zephyr strategies: maximum duration × quality per resolution

Measured with the C11 codec (`c11/`) and `bench.py` (EBU SQAM reference
recordings + synthetic stress suite + real music). All SNRs are
waveform-domain round-trip SNRs unless noted.

## The four levers

1. **Tile resolution** (pixels per segment) — the fidelity dial.
   Bigger tile = more STFT bins/frames survive the bin↔row resize.
2. **Segment duration per tile** — the capacity dial. Longer segment
   in the same tile = coarser time grid (hop grows). Hard ceiling:
   hop ≲ n_fft/2 or overlap-add coverage breaks. At n_fft 2048,
   res 1024: ceiling ≈ 992 cols × 1024 samples / 48000 ≈ **21 s/tile**.
   Practical sweet spot stays 4 s; buy duration with *more tiles*.
3. **Panel configuration** — how tiles pack into the poster canvas.
   Square grids waste nothing; GAAD golden order defines reading
   flow (big boxes first) at 100% capacity. Non-square canvases
   (golden-ratio posters, e.g. 3168×1960) suit wide listening.
4. **Resampling of the representation** — mel-warped band rows.
   Low basins are information-dense perceptually and for models;
   mel allocation spends pixels there. Complex-domain resize keeps
   peaks intact at any allocation.

## Measured fidelity (built-in test: harmonic stack + burst + noise)

| mode | res | SNR | notes |
|---|---|---|---|
| legacy (2025 algorithm) | 512 | 5.7 dB | faithful replica; Python self-decode 12.1 dB (different resize) |
| legacy | 640+ | −2.8 dB | original integer-hop warp flaw (by design, compat only) |
| v2 | 256 | _bench_ | |
| v2 | 512 | **22.7 dB** | |
| v2 | 1024 | **21.6 dB** | corr 0.998+ on stable material |
| v2 + GL×8 | 1024 | **23.1 dB** | Griffin-Lim polish, stored-phase init |
| v2 poster (real music, stereo) | 512 tiles, 2048² poster | L 9.3 / R 10.8 dB over 24 s | transients cost SNR; see bench per-basin |

Cross-compat (legacy layout, pixel-exact): C decodes Python posters
12.9 dB; Python decodes C posters 5.1 dB (test signal).

## Duration capacity (stereo, 4 s segments, 512² tiles)

| poster canvas | tiles | duration |
|---|---|---|
| 2048×2048 | 16 | 32 s |
| 4096×4096 | 64 | 2 m 08 s |
| 5120×5120 | 100 | 3 m 20 s |
| 8192×8192 | 256 | 8 m 32 s |

At 1024² tiles divide capacities by 4 and buy fidelity instead.
Mixed panels (adaptive res per segment: quiet = 256², loud = 1024²)
are the next step — v2 tiles are self-describing, so mixed posters
already decode tile-by-tile; only the packer policy remains.

## SQAM bench (full run, 16 signals x 4 configs)

EBU SQAM references (castanets, glockenspiel, harpsichord, quartet,
violoncello, trumpet, female speech), synthetic stress suite
(chirp, impulses, pink, −40 dB floor, 18 kHz tone, harmonic stack),
and real music at 3 offsets. 4 s excerpts, 48 kHz mono.

| config | mean SNR | worst SNR | mean spec_conv |
|---|---|---|---|
| legacy512 (2025 algorithm) | 0.26 dB | −3.61 dB | 0.478 |
| v2@512 | 10.30 dB | −1.53 dB | 0.374 |
| v2@1024 | 15.01 dB | −1.97 dB | 0.213 |
| v2+GL8@1024 | 14.98 dB | −0.90 dB | **0.124** |

Per-basin SNR (v2@1024, real music): low/mid basins 16–28 dB;
PRESENCE ~17 dB; BRILLIANCE (5–8 kHz) ~6–7 dB; AIR/AIRLO ~1–3 dB;
HARMONICS (16–24 kHz) ~0–1 dB with HF energy −19 dB (GL8: −5 dB).
The top basin is the fidelity frontier — most SQAM/music energy
below 8 kHz is already strong; 16-bit depth and GL are the current
levers there (see RESEARCH.md §2/§4).

## Pack modes (gen codec, `--depth16 --rgba --alpha-resid --gate`)

| mode | flags | effect | SNR delta (test) |
|---|---|---|---|
| direct phasor | (default) | G/B = sin/cos φ full contrast | baseline 22.66 dB |
| depth16 | `--depth16` | 16-bit samples (64 bpp RGBA) | +0.07 dB stable; more on quiet/HF |
| alpha-resid | `--alpha-resid` | alpha = mag quantization residual | ≈16-bit mag in RGBA8 |
| gated | `--gate 2` | phasor × dB-gate, black floor | **neutral** (22.66), readable |
| gamma+gated | `--gate 3` | sqrt-γ R + gated phasor | readability-first config |
| predictive | `--pred` | residual phasor ρ | **dominated (−1 dB)** — resize mixes bin-relative residuals; kept for ~1:1-res research |

Config-matrix numbers (bench_matrix.py: pack modes × SQAM/mp3):

| signal | base512 | depth16 | gate3 | base1024 | pred+d16@1024 |
|---|---|---|---|---|---|
| mp3 (user test) @30s | 12.60 dB / 0.202 | 12.59 / 0.203 | 12.53 / 0.205 | **15.96 / 0.140** | −1.59 / 0.449 |
| SQAM trumpet | 10.05 / 0.277 | 10.17 / 0.272 | 10.06 / 0.275 | **19.67 / 0.083** | −1.15 / 0.370 |
| SQAM glockenspiel | −0.12 / 1.011 | −0.10 / 1.009 | −0.30 / 1.032 | **11.05 / 0.276** | −5.16 / 0.757 |
| SQAM cello | 19.22 / 0.090 | 19.23 / 0.090 | 19.14 / 0.091 | **22.00 / 0.064** | −2.40 / 0.351 |

SNR dB / spec_conv. rgba-resid and gate2 within ±0.06 dB of base
everywhere; gate3+GL8@512 spec unchanged (GL earns at 1024, see
SQAM table above). Verdicts: resolution is the fidelity lever
(+3…+11 dB); every pack mode is fidelity-neutral except pred
(dominated, −1…−5 dB); 8 s tiles @1024 work after the header-sized
decode fix (bench_matrix v2 glockenspiel 8 s: 9.53 dB @1024, corr 0.985; earlier manual segment read 5.71).

### Bitrate-compression survival (JPEG q95→q50, song excerpt)

| pack | PNG SNR/spec | JPEG any-q SNR/spec |
|---|---|---|
| base phasor | 12.2 dB / 0.208 | 0.5 dB / 0.79 (destroyed) |
| gate14 (basin+gated) | 12.1 dB | −5.3 dB (ungate amplifies smear) |
| jpeg-safe `--gate 16` + GL64 | −3.6 dB / 0.749 | −4.0…−4.5 dB / 0.80–0.82 (**flat: survives**) |

Block-averaged magnitude rides JPEG's 8×8 DCT grid; waveform SNR
is meaningless for magnitude-only+GL (corr≈0 by design, phase is
rebuilt) — spec_conv is the metric. See `docs/CATALOG.md`.

## Rules of thumb

- **AI training corpus**: 512²–1024² tiles, 4 s, v2. Consistent
  layout + self-describing headers = learnable structure.
- **Archive poster**: 1024² tiles, GAAD-ordered 4096²+ canvas,
  sidecar JSON kept with the PNG.
- **Atmos**: one tile per channel at ≥512²; objects are just more
  tiles. 7.1 bed + 32 objects @512² = 40 tiles ≈ 2048×3072 poster.
- **Never** stretch segment duration past the hop ceiling to save
  tiles — add tiles. Time resolution is phase's lifeline.

## Poster tiers measured (2026-12-10)

| poster config | tiles | tile0 | mid tile | readable? |
|---|---|---|---|---|
| cascade 3168x1960 res512 gate14 (the_gaad poster v2) | 11x dur17 | 3.17 dB | - | glitch-art read |
| cascade 3168x1960 res512 gate1068 (readable) | 11x dur17 | 3.12 dB | - | spectrogram tiles, cram tier |
| hilbert 3168x1960 res1024 gate1068 | 64, golden head dur16 | 12.26 dB @dur16 | 17.66 @dur1, 21.20 @dur1 | spectrogram heatmaps, locality drift, no voids |

Recommendation: hilbert+1024 for quality posters (per-tile exact files are the
data; the composite is the map). Cascade for the fractal-cascade art read.


## Resolution / transport scale matrix (measured, catalog rows 39-67)

Composite-tier logspec (lower = closer; waveform corr is dead in all
composite tiers by design — spectral envelope is the payload):

| poster | scale | transport | logspec |
|---|---|---|---|
| grey flagship 3168x1960 | 1.0 | PNG | 0.207 |
| grey flagship | 1.0 | JPEG q82 4:2:0 (1.21MB) | 0.213 |
| grey flagship | 0.5 (1584x980) | JPEG q82 4:2:0 (362KB) | 0.260 |
| grey flagship | 0.25 (792x490) | JPEG q82 4:2:0 (106KB) | 0.258 |
| print flagship res384 | 1.0 photo | simulated phone photo rectified | 0.371 |
| print res384 harsh | 1.0 photo | rotation/gamma/noise/squash sims | 0.62-0.65 |
| grey cascade 3168x1960 | 1.0 | PNG / JPEG420 | 0.434 / 0.430 |
| cascade sliver-fixed | 1.0 | PNG | 0.498 |
| cascade sliver-fixed | 0.25 (792x490) | JPEG q82 4:2:0 | 0.419 (full coverage) |
| thermal flagship | 1.0 | PNG / JPEG420 | 0.787 / 0.822 |

Print/photo tier (simulated phone photo: perspective + blur + JPEG,
rectified with QR finders): res256 0.784, res384 0.510, res512 0.965
vs ORIG 0.781 / 0.518 / 0.370. Rule: print posters encode res384
(cells outlast camera blur at parity cost), screen posters res512.

Scale rules learned:
- gaad-decode rect scaling: platform-resized posters decode at any
  scale (sidecar canvas vs actual dims); degenerate rects silence-fill
  (timeline-aligned) or fall back to exact hi companions.
- Downscale smoothing is nearly free for grey composites (0.5x costs
  0.05); thumbnail 0.25x still recovers the envelope.
- JPEG q82 4:2:0 costs ~0.006 on grey (achromatic by construction);
  thermal pays 0.03-0.16; phasor waveform dies at 4:2:0 always.

## ECC tiers (QR-code analog: redundancy bought with payload)

- L (~7%): exact thermal tiles, PNG/WebP-lossless only.
- M (~15%): + hi1024 octave companions + PNG composite.
- Q (~25%): grey-mag poster, JPEG 4:2:0 composite survives platform
  recompression; GL phase rebuild.
- H (~30%): + platform downscale (rect scaling) and print/photo
  res384 (finder rectification). Each tier trades fidelity for
  survival width, like QR L/M/Q/H damage tolerance.


## Update (rows94-104): erasure ladder + finder ladder

Exact-tile erasure recovery (poster-level, `--parity K`):
- P0 = XOR parity (RAID-5 +1 tile); P_j = GF(256) Vandermonde (poly
  0x11d, generator 2) — any m<=K lost tiles recover byte-identical from
  any m surviving parity files; missing parity files degrade gracefully;
  legacy K=1 posters repair through the GF reader.
- gaad-decode auto-repairs before decoding; rc1 refusal (never partial
  garbage) when bad tiles exceed usable parities.

Finder recovery ladder (rectify, print tier):
- 4 corners -> 3 (parallelogram + re-detection snap) -> 2 adjacent or
  2 DIAGONAL (label-free hypotheses scored by snaps) -> pair cascade
  (choose survivor pair by template-predicted mid agreement when
  quadrant picks are impostors) -> hull-quad rescue (strong rotations).
- Mid-edge finders + LSQ homography refit whenever present; impostor
  guard: tightened opp/asp validation + mid-agreement eviction.
- Orientation: warmth-strip greenness cue post-warp (inverted photos
  auto-flip); aspect-axis rotation norm (dy criterion fails landscape
  posters past atan(H/W) rotation).
- Threshold retry (Otsu, then p5/p90) only on isolation failure.

Transport frontier (flagship v4, GL32 composite logspec):
- JPEG q82 full 1.24MB 0.227 | JXL d2.5 662KB 0.228 | AVIF q50 369KB
  0.228 | half-res JPEG 368KB 0.251 | Telegram 1280px q55 135KB 0.266 |
  3-gen JPEG chain 0.253 (generation loss saturates after gen1).

Update (rows106-114): self-contained generated rectify suite (deterministic
assets + DLT truths, false-green guard); snap-verify all corners vs glare
impostors; mid-agreement audit substitutes impostor corners by LSQ score;
aspect-axis rotation norm (dy-only fails landscape posters past atan(H/W));
orientation cue verified on legacy phasor; ASan/UBSan sweeps clean; GF
parity stressed at K=32 (any-subset recovery + clean rc1 refusal);
write-path fclose hardening after disk-full incident; QR timing tracks
measured NEGATIVE (detection pollution) and removed; template-correlation
refine recovers parallelogram-completed corners (warp 42.2->17.0 on the
TL+all-mids-destroyed hard sim, locked in suite as `hardsim`).
