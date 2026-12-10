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

## SQAM bench

`bench.py` results (EBU SQAM: castanets, glockenspiel, harpsichord,
quartet, violoncello, trumpet, female speech; synth stress suite;
real music at 3 offsets) — appended after each full run:

<!-- BENCH_RESULTS -->

## Rules of thumb

- **AI training corpus**: 512²–1024² tiles, 4 s, v2. Consistent
  layout + self-describing headers = learnable structure.
- **Archive poster**: 1024² tiles, GAAD-ordered 4096²+ canvas,
  sidecar JSON kept with the PNG.
- **Atmos**: one tile per channel at ≥512²; objects are just more
  tiles. 7.1 bed + 32 objects @512² = 40 tiles ≈ 2048×3072 poster.
- **Never** stretch segment duration past the hop ceiling to save
  tiles — add tiles. Time resolution is phase's lifeline.
