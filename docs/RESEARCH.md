# Research: every known way to store audio in an image — and Zephyr's config space

Deep-research sweep (2026-12-10) across prior art, then mapped onto
Zephyr's own math stack (WuBuMath: quaternion codecs, VHF canvas,
manifold/hyperbolic latents, GAAD golden subdivision). Each finding
ends in a Zephyr configuration that `bench_matrix.py` measures.
The Pareto frontier is `STRATEGIES.md`.

Framing (the codec's own doctrine): **the image is a visual balance —
artistic balance creates vision readability, and readability creates a
dynamic latent space for any AI model.** Fidelity and legibility are
both first-class; configurations trade them explicitly.

## 1. Learned latent-in-image codecs (WaLLoC, DCC 2025 best paper)

WaLLoC (Jacobellis et al.): invertible **wavelet-packet transform** →
tiny learned linear encoder (<100k params) → integer latent →
**off-the-shelf lossless WebP as the entropy coder**. Stereo coded
jointly; spatial quality measured by SSDR/SRDR (Watcharasupat & Lerch):
22.5 dB SSDR vs 15.7 dB for Stable Audio's VAE at >300× encode
throughput. Key transferable ideas for Zephyr (no training needed):

- **Wavelet-packet subbands = multi-resolution tile pyramid.** A
  poster need not be one grid of equal tiles: low-frequency content
  at high resolution, highs at low resolution (perceptual allocation
  in *space*, not just rows). Zephyr roadmap item (mixed-res posters
  already decode tile-by-tile via self-describing headers).
- **Image codec as entropy coder.** Zephyr's C writer emits stored
  DEFLATE (5120² poster = 79 MB). Recompressing the identical pixels
  with real DEFLATE/WebP-lossless shrinks posters several-fold —
  a packaging step, zero fidelity change. (Measured in docs.)
- **Joint spatial coding beats per-channel tiles** for Atmos: shared
  components coded once, spatial differences small. Zephyr analogue:
  quaternion/parametric bed packing (§3).

## 2. Phase representations (the fidelity frontier)

Zephyr stores sin/cos(φ) in G/B. Literature alternatives measured
in the matrix:

- **Phase gradient / instantaneous frequency** (∇φ = (φ′_i, φ′_m);
  Welker et al. phase-gradient vocoders; DAFx'16 real-time inversion):
  IF is shift-invariant and slowly varying — theoretically
  resize- and quantization-friendly. Zephyr's predictive-phase mode
  (`--pred`, residual phasor ρ = φ − φ_prev − Ω_k) is this idea.
  **Measured negative result:** −1 dB. Reason, verified numerically:
  freq-axis resize mixes bin-relative residuals across bins with
  different Ω_k; the mixture angle integrated per output bin drifts
  (up to Ω_{k+1}−Ω_k ≈ 70°/frame at low bins). Direct phasor is the
  resize-safe representation because φ is absolute. Pred remains
  implemented (correct at ~1:1 bin↔row resolutions) but dominated.
- **Non-iterative phase recovery** (QIFFT, SPSI, linear unwrapping):
  decoder-side alternatives to Griffin-Lim. Zephyr ships GL polish
  (`--gl N`, spec_conv halved in bench: 0.21 → 0.12). QIFFT init +
  few GL iterations is the obvious next decoder experiment.
- **GL consistency** is the cheapest fidelity multiplier measured:
  same pixels, +spectral accuracy, at decode-time cost only.

## 3. Spatial / Atmos: quaternion & parametric packing

- **B-format ambisonics WXYZ is literally a quaternion** (W real,
  XYZ imaginary); dual-quaternion ambisonics packs two FOA mics in
  one dual quaternion and exploits component correlations
  (arXiv:2204.01851). WuBuMath lineage: `wubu_quat_codec.h`,
  `wubu_quaternion_ops.h`, Hamilton-encoder latent program.
- **Interchannel-parametric coding** (MPEG spatial audio; IID/IPD/IC
  parameters): joint magnitude once + small per-channel level/phase
  differences. In image terms: shared tile + thin difference strips —
  the Atmos analogue of WaLLoC's joint stereo coding. Zephyr roadmap:
  quaternion bed tiles (4 bed channels per quaternion pixel:
  joint mag + unit quaternion direction), objects as scalar tiles.
- **Covariance preservation** predicts perceived spatial quality
  (RVQGAN-HOA): bench_coverage should add IID/IPD RMSE per TF bin
  for Atmos configs (in `bench_matrix.py` roadmap).
- Zephyr current Atmos: one tile per channel (7.1 bed + objects),
  3-col atlas + machine header + JSON sidecar. Simple, exact
  per-channel, no spatial smearing — the baseline parametric packing
  must beat.

## 4. Bit depth: the cheapest fidelity (16-bit PNG)

PNG samples go to 16 bits (spec); RGBA16 = 64 bits/px vs RGB8's 24.
8-bit mag quantization over 140 dB = 0.55 dB steps (audible in quiet
bins, and the HF basin measured ~0 dB SNR was partly this floor).
Zephyr now supports `--depth16` end-to-end (own writer/reader,
PIL-verified) and `--rgba --alpha-resid` (alpha carries the
magnitude quantization residual: 16-bit-effective magnitude in an
8-bit-compatible RGBA8 file — an image-model-friendly trick since
every standard loader reads RGBA8). EXR float was considered and
rejected: tooling weight, no absolute-gain at audio's 140 dB span.

## 5. Visual balance / readability packings (the codec doctrine)

The full-contrast phasor G/B makes quiet bins rainbow static —
measured by ear (SNR fine) and eye (illegible). Pack modes shipped:

- `--gate 2` magnitude-gated phasor: G/B scaled by a dB gate →
  quiet = black floor, loud = phasor color. **SNR-neutral**
  (22.66 = 22.66 dB on test; division restores phase where it
  matters) and the poster becomes a readable spectrogram.
- `--gate 1` gamma-balanced R: sqrt(dB-norm) lifts shadows
  (more codes for quiet bins, gamma-style) — visual balance +
  finer quiet-bin magnitude steps.
- `--gate 3` = both: the readability-first config; humans and
  vision models see the same structure decoders use. This is the
  "dynamic latent space" claim made concrete: consistent band
  rows + black floor + harmonic traces = learnable geometry.

Related prior art in-repo: WuBuMath `wubu_kodak.c` (GAP-E003,
float-plane STFT→image with sqrt-log R / exact-phase G) — a
sibling layout in the same lineage; Zephyr's gated phasor keeps
resize-safety the float version doesn't need (nearest-neighbour
sampling there, complex resize here).

## 6. Resolution-agnostic canvas & scan order (Kevin Bacon chains)

From WuBuMath `docs/research/2026-08-24-kevin-bacon-manifold-codec.md`:

- **INRs = infinite resolution** (continuous coordinate functions
  decode at any sampling depth): Zephyr analogue = tile-pyramid
  posters decoded per-tile at native res; mixed-res pack already
  supported by self-describing v3 headers.
- **Hilbert-curve locality** (Hilbert attention 2025 proves
  locality-preserving scan orders work in neural pipelines) +
  **golden-angle incremental coverage** (MRI production precedent):
  GAAD's φ-descent poster order is the same family — progressive,
  thumbnail-legible at every scale.
- **Hyperbolic latents** (HyCoCLIP ICLR'25; Lorentz > Poincaré
  numerically): hierarchies (poster → tiles → bands → bins) embed
  in hyperbolic space with low distortion. Zephyr implication:
  hyperbolic contrastive training of audio-image encoders on
  poster corpora — roadmap, needs trainer (WuBuMath `train_vhf.c`
  lineage), not this codec binary.
- **Riemannian flow matching / quaternion latents**: generative
  completion of damaged/occluded posters (super-resolution of
  256² tiles to 1024²) — roadmap item pairing with §1 pyramids.

## 7. Config space summary (what bench_matrix measures)

| axis | options | measured verdict |
|---|---|---|
| depth | 8 / 16 (`--depth16`) | +0.1 dB stable, more on quiet/HF material |
| channels | RGB / RGBA+resid (`--alpha-resid`) | mag ≈ 16-bit at 8-bit filesize |
| phase | direct phasor / predictive (`--pred`) | pred dominated (−1 dB) — resize mixing |
| gate | 0 / 2 gated / 1 gamma / 3 both | SNR-neutral, readability ↑↑ |
| res | 512 / 1024 / 2048 | fidelity ∝ pixels/sec |
| segment | 4 s / 8 s (`--dur`) | 8 s @1024 still clears hop ceiling |
| GL | 0 / 8 (`--gl 8`) | spec_conv ÷2, decode cost only |
| panel | grid / GAAD poster / Atmos atlas | §STRATEGIES capacity table |

Sources: WaLLoC (danjacobellis.net/compressors/WaLLoC_audio.html;
arXiv:2412.09405); phase-gradient (arXiv:1608.01953, 2208.12782;
DAFx'16); ambisonic quaternion (arXiv:2204.01851; HOA RVQGAN
arXiv:2411.12008; APSIPA immersive-audio review); PNG spec depth
(W3C PNG); OpenEXR tech intro; Kevin Bacon manifold-codec research
(WuBuMath `docs/research/2026-08-24-kevin-bacon-manifold-codec.md`);
GAAD (wubuwizard `THEORY/papers/GAAD-WuBu-ST1.md`); EBU SQAM
(Tech 3253) test corpus via `bench.py`.

## 8. DADASPEC (dadabots, Oct 2026) — the readability reference

`github.com/dada-bots/dadaspec` (MIT, extracted from their
`underfit` ML training dashboards; announced 2026-10-30):
"RGB perceptual spectrogram thumbnails… It makes music structure
rly obvious." Algorithm (read from source):

- 30 mel bins/channel (Slaney filterbank), FFT 2048 hop 2048,
  fmax 16 kHz; top half = L (bass bottom), bottom half = R
  mirrored — stereo symmetry readable at a glance.
- Brightness: per-bin dB clipped [−60,0], normalized, **gamma 0.6**.
- Hue: per-frame band energies (bass/mid/high) each normalized by
  that band's own track-wide max → bass red, mid green, high blue;
  per-channel RGB also max-normalized. Quiet passages keep colour
  instead of fading to black; uniform spectrum → white.
- Whole song at 300×60 default (1800×360 @ 90 mel used here).

Vision check on the user test song (188 s): sections, breaks,
rhythm striations and stereo symmetry all read immediately —
intro patchy/teal, middle dense grey, climax yellow-green.
This is the "visual balance → readability → latent space"
doctrine, independently arrived at. Zephyr adoptions (measured):

- **Per-basin self-normalization** (`--gate 4`): Zephyr's 9 basins
  each normalized to own peak (100 dB window, −100 dB guard),
  peaks stored in header strip → SNR-neutral (22.55–22.92 vs
  22.66 base on test signal, song excerpt 12.06 vs 12.24).
- **Freq-flip** (`--gate 8`): Zephyr v2 inherited bass-at-TOP;
  vision models read it as inverted. Flipped = conventional,
  SNR-identical (pure permutation, 22.66 = 22.66).
- **Gamma caution:** sqrt-gamma R washes tiles pink at poster
  scale (vision verdict); basin-norm replaces it as the
  readability mechanism. Gamma bit remains opt-in.
- **Time-sync ticks:** 16 height-coded ticks in the chroma strip
  for crop/scale recovery (dadaspec has none; Zephyr posters need it).
- **JPEG survival** (`--gate 16`): measured — direct/gated phasor
  collapse under JPEG at any quality; 8×8 block-averaged magnitude
  + GL rebuild survives flat (spec_conv 0.73→0.82 q90→q50).
  Dadaspec itself is display-only (mel, no phase); Zephyr keeps
  exact decode in lossless mode and offers block mode for transport.

Sources: dada-bots/dadaspec README + `dadaspec.py` (fetched
2026-12-10); X announcement dadabots status 2116002040002277672.

## 9. C11 gaad-shapes + quaternion (measured)

- `gaad-shapes` (C11 only; Python prototypes removed): recursive
  golden **spiral** subdivision — split off a φ strip as one macro
  shape, recurse into the remainder (cuts terminate; no global
  grid lines). Each macro subdivided into local cells (≤420 px),
  equal time quantum per cell (whole seconds ≥2, remainder +1 s to
  first leaves). Per-cell exact tile PNGs + `.shapes.json` sidecar
  (rect + start + dur) → data never sinks; composite canvas is the
  identity poster. Vision: 62% west macro, NE finer grid, SE corner
  progressive refinement with T-junctions all detected; big-macro
  interiors read as local grids (inherent: many cells per shape).
  Tile00 exact-decodes at 12.04 dB vs song head (gate14 @512).
- `quat-encode/decode` (C11): Q = X_L + j·X_R per bin, components in
  RGBA16 (480×1025 for res512/dur4), peak scale in pixel header.
  Roundtrip on user song 4 s: L 27.27 dB / R 27.32 dB, corr 0.999 —
  identical to the Python prototype (27.3/27.3). Vision: raw
  component previews average to grey (8-bit downscale artifact;
  16-bit data intact); direction-hue render is per-bin random
  until magnitude-weighted smoothing (box-blur of mag-weighted
  vector part) → coherent color regions by frequency/time.
  Honest status: quaternion is an exact stereo pack + a smoothed
  visual-identity render, not yet a vision-model-readable raw tile.
