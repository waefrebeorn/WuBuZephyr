# WuBuZephyr CATALOG — storage varieties on one compressible canvas

The modality in one page: **audio → image as overlapping, redundant
storage types on a single canvas.** Many different kinds of audio
storage, many different ways, overlapping and recovering each other
through the image space. Designed to be visible to humans, visible
to AI/vision models, robust to image bitrate compression, and cool
to look at. Different designs + recovery methods per resolution,
duration, and fidelity tier. This catalog is the teachable form:
pick a row, know what survives and how it recovers.

## Storage varieties (all live in one tile unless noted)

| # | variety | where | carries | survives | recovery |
|---|---|---|---|---|---|
| 1 | log-magnitude R (140 dB) | feature R | spectral energy | resize, mild JPEG | direct |
| 2 | gamma-balanced R (`--gate 1`) | feature R | quiet-bin detail lifted | resize | square inverse |
| 3 | basin-normalized R (`--gate 4`) | feature R + header peaks | per-basin full-range structure (DADASPEC-style) | downscale, vision models | stored basin peaks invert |
| 4 | direct phasor G/B | feature G,B | sin/cos phase per bin | lossless PNG only | atan2 |
| 5 | magnitude-gated phasor (`--gate 2`) | feature G,B scaled | phase where energy is; black floor elsewhere | vision readability | divide by gate (SNR-neutral measured) |
| 6 | predictive residual phasor (`--pred`) | feature G,B | phase deviation ρ | — | **dominated (−1…−5 dB): freq-resize mixes bin-relative residuals. Kept for ~1:1-res research** |
| 7 | alpha-residual magnitude (`--alpha-resid`) | alpha ch | magnitude quantization residual | RGBA8 loaders | ≈16-bit mag in 8-bit file |
| 8 | 16-bit samples (`--depth16`) | RGBA16 | 64 bit/px precision | PNG16 viewers | direct |
| 9 | block-averaged magnitude (`--gate 16`) | feature, 8×8 constant | coarse magnitude | **JPEG/bitrate compression** | magnitude + GL phase rebuild |
| 10 | chroma bar | bottom strip, 12 pitch classes × time | harmony/pitch redundancy | heavy downscale | decorative cross-check |
| 11 | spectrum profile sidebar | left 16 px | mean spectrum shape | any crop of left edge | display + gain sanity |
| 12 | peak sidebar | right 16 px | global peak gain | crops | absolute level restore |
| 13 | header strip | top 16 px blocks | params, basin peaks, flags | — | self-describing decode |
| 14 | time-sync ticks | chroma strip overlay | 16 ticks, height = index | resize/crop/JPEG | position + crop recovery |
| 15 | freq-flip orientation (`--gate 8`) | whole feature area | bass at bottom (standard spectrogram) | vision-model priors | pure permutation, SNR-identical |
| 16 | GL polish (decode `--gl N`) | decoder | phase consistency | stored-phase damage | Griffin-Lim iterations |

## Quaternion family (designed, WuBuMath lineage)

`wubu_quat_codec.h` / `wubu_quaternion_ops.h` lineage. B-format
ambisonics WXYZ is literally a quaternion (W scalar, XYZ vector):
per TF bin the bed's directional content is one quaternion.

- **Q1 — quaternion bed tile (Atmos):** one RGBA16 tile carries the
  WXYZ quaternion field per bin (components = channel values;
  direction visible as RGB hue, W as alpha). Replaces 4 mono tiles
  with 1 tile; objects stay scalar tiles. Recovery: components are
  the channels; quaternion norm = bin energy (redundancy check).
- **Q2 — stereo quaternion phasor:** interchannel phase Δφ encoded
  as quaternion rotation q = cos(Δφ/2) + sin(Δφ/2)·n̂ with n̂ from
  magnitude-weighted axis; visual hue = rotation axis. Common phase
  stays in G/B. Recovery: un-rotate.
- **Q3 — quaternion color games:** hue/saturation/value assigned by
  quaternion vector direction on the S² color sphere — contrasting
  colors per direction, differing contrast per basin. Human-visible
  structure + machine-parseable geometry.
- Rule: quaternion modes are storage *varieties*, not replacements —
  they overlap rows 1–16 and recover each other (norm checks,
  per-channel tiles as fallback).

## Resolution tiers × recovery

| tier | size | design | primary recovery |
|---|---|---|---|
| thumbnail | 300×60 strip (DADASPEC-style) | whole-song overview, mirrored stereo | structure reading only |
| tile | 512² / 4 s | full pack (rows 1–16) | phasor + magnitude |
| fidelity tile | 1024² / 4 s | + GL8 | spec_conv ≈0.12 |
| poster wall | 2048–5120² GAAD golden order | many tiles, sync ticks | per-tile decode, crop-resilient |
| wide strip | 1 tile-row × N wide | whole song on time axis | dadaspec-like reading at scale |
| Atmos atlas | 3-col grid + header + JSON | bed tiles + object tiles | per-channel stack (+Q1 roadmap) |

## Situational picks

- **Archival fidelity:** `--res 1024 --depth16 --gl 8` decode.
- **AI/vision feed:** `--gate 14` (flip + basin-norm + gated phasor)
  at 512/1024 — readable bands, black floor, standard orientation.
- **Social/JPEG transport:** `--gate 16` (+flip = 24) — block-averaged
  magnitude survives JPEG flat; GL rebuilds phase (spec ≈0.8).
- **Lecture/poster:** GAAD poster + sync ticks, chroma strip visible.
- **Atmos 7.1:** atlas now; quaternion bed tile (Q1) next.
- **Maximum duration:** 8 s tiles @1024 (header-sized decode),
  poster chains for arbitrary length.

## Measured anchors

- Pack modes (gate/rgba/depth16/basin/flip): SNR-neutral vs base
  (±0.1 dB matrix; flip exactly neutral — pure permutation).
- Predictive phasor: dominated everywhere (−1.2…−5.2 dB).
- Resolution is the fidelity lever: 512→1024 = +3…+11 dB by signal.
- JPEG: direct phasor dies at any quality (base spec 0.21→0.79);
  gated phasor worse (ungate amplifies smear); block-averaged
  magnitude + GL survives flat (spec 0.73@q90 → 0.82@q50) at coarse
  absolute fidelity — transport tier, not archival.
- Vision check: DADASPEC render of the test song reads as clear
  sections; flipped Zephyr tile reads conventionally (dark treble
  top, hot bass bottom); unflipped/gamma tiles wash pink.

| 17 | **Quaternion stereo (Q2)** `--cmd quat-encode` | Exact | per-bin Q=X_L+jX_R, components RGBA16; C11 measured 27.3 dB L/R corr 0.999 (4 s song) — quantization-limited, both channels recover together | vision: raw components average grey; direction-hue needs magnitude-weighted smoothing (coherent regions verified) |
| 18 | **GAAD shapes poster** `--cmd gaad-shapes` | Exact tiles + identity composite | spiral golden macros (terminating cuts) subdivided to local cells; per-tile PNG files + `.shapes.json` sidecar carry exact decode; composite is the visual-identity poster | vision: macro spiral + SE refinement read; big-macro cell grids stay local-grid — few-tile variant trades duration for stronger spiral read |

| 19 | **Thermal magnitude** `--gate 32` (forces RGBA) | PNG-exact, JPEG-fragile | RGB = plasma(dbn), A = phase angle (16-bit); measured 12.23 dB @512 song4 (= base parity); magnitude identity heat-readable by design, vision-check pending cleaner render | pairs with phasor tiles: thermal for eyes, phasor for ears |
| 20 | **Quaternion-vision render** `--cmd quat-vision` | Display tier | C11 magnitude-weighted smoothed direction hue from quat tile; vision: hue washes grey on broadband music, cutoff line + temporal bands read; IPD-wound v2 queued (RESEARCH_100 #63) | identity render of row 17 data |

| 21 | **Grey-magnitude luma** `--gate 64` (+GL decode) | Transport T3 | R=G=B=magnitude (flat chroma) survives 4:2:0 by construction; measured JPEG q75-q90 4:2:0 logspec 0.164-0.170 FLAT, GL64 PNG logspec 0.162; waveform SNR ~0 by design (phase rebuilt) | spectral-identity tier for photo paths that force subsampling |
| 22 | **JPEG 4:4:4 photo transport** (encode-side preset) | Transport T2 | phasor/thermal survive q95 4:4:4 (11.8 dB vs PNG 12.24); subsampling is the killer not DCT (q95 4:2:0 = 0.54 dB); same-QF double compression idempotent (10.98 vs 10.89) | pre-encode tiles 4:4:4 q95 <=2560px for photo semantics; see docs/IMAGE_COMPRESSION.md |

| 23 | **Block-chroma** `--gate 128` | FAILED/dominated | mag in G + 2x2-constant phasor R/B; measured PNG 3.77 dB, JPEG420 -1.86 dB — Cb/Cr coupling through G + phasor averaging mush; kept documented, grey (row 21) is the real T3 | do not use; YCbCr-native variant queued [W] (IMAGE_COMPRESSION S7) |
| 24 | **GAAD golden canvas+time** `--poster WxH --golden-time` | C11 built | non-square golden canvas (3168x1960 measured), phi-decay durations along spiral (cram-capped 8s@512), fractal mini whole-in-smallest-leaf (vision: Droste recursion reads); phi-cascade guillotine interior, self-similar motif every scale (vision-locked) | poster identity tier; docs/IMAGE_COMPRESSION.md S9 |
| 23 | YCbCr-native 2x2 chroma `--gate 256`: Y=guard-banded mag [0.19,0.81], Cb/Cr=phasor x50/255, inverse-JFIF RGB, post-pass 2x2 Cb/Cr average | JPEG 4:2:0 theory (flat chroma subsamples lossless) | FAILED as transport: PNG 3.52dB corr0.804 -> JPEG420 q82 -2.59 corr0.209 (fancy downsample leaks 2x2 borders + chroma DCT AC quantization). Isolation: q95sub2 -2.92 vs q95sub0 +2.97 vs q82sub0 +2.13 = subsampling guilty, quantization minor. Kept documented |
| 24 | Block8 chroma `--gate 512`: chroma constant per 8x8 (DC-only DCT), AMP70, Y guard [0.24,0.76], vector renorm x3 | DCT-block-aligned survival | FAILED: PNG -2.15 corr-0.06 (8x8 phasor mush), JPEG420 -0.81 corr0.354 (better than own PNG, still dead), GL64 diverges. Law: phase info < transport loss except 444; grey+GL (phase discarded) is the survival tier |
| 25 | Vision furniture v2 (all non-legacy encodes): QR-style finders in free top header strip (x>=336, after basin blocks) + BR corner over right-sidebar bottom rows (peak reads first rows only); per-second black ticks in bottom strip over chroma bar (viz-only) | QR finder orientation + VLM tick localization research | DONE zero-damage: test SNRs byte-identical values to pre-furniture (22.66/23.14 GL8), song4 gate14 12.06 exact. v1 (feat-corner finders) FAILED: corners carry low-bin signal, GL8 collapsed 23.1->2.7; decode-repair also failed (row replication destroys harmonic bins). Vision: finders sharp/clear, ticks visible |
| 26 | Thermal alpha bug FIX: trailing alpha-residual block overwrote thermal phase alpha with constant maxv (phase pi everywhere, corr 0 on all fresh thermal tiles; old ch3 tile masked it). Guard `!(gate&32)` + regression test case (thermal+16 = 22.66 = base parity) | ASAN-era cross-build isolation (old tile fine, fresh broken in every binary) | FIXED: song g32+d16 12.24 = base parity |
| 27 | Readability pack `--gate 1024` (basin50+guard, implies basin bit4): 50 dB basin window (header block30 low nibble code5) + global guard (bands peaking <-60 dB rel gmax stay dark). With thermal+flip = gate1068 | DADASPEC per-band norm + classic spectrogram recipe (log-mag, top-60dB clip, plasma) | DONE fidelity-neutral (song 12.23, harm 20.23 corr0.9984); VISION: harmonic bands + dark valleys + silence column + transient rain readable on music; treble wash remains in noisy bands (documented) |
| 28 | Full-song readable cascade poster: gaad-shapes 3168x1960 gate1068 depth16 (188 s, 11 tiles, cram bend dur17) | rows 25-27 combined | DONE: tile0 SNR 3.12 corr0.7609 (dur17 cram tier, same as phasor poster); VISION poster-scale: every tile reads as spectrogram (harmonic bands/valleys/transient columns/silence cap), finders+ticks visible, cascade composition coherent. Artifact: posters/song_cascade_readable.png (local) |
| 29 | Hilbert-ordered grid poster `--hilbert` (gaad-shapes layout): pow2 grid cells, segments in Hilbert d2xy order, golden-time durations by index | SFC locality research (Hilbert clustering 2 vs Morton 4; dilation bounds) + MEASURED on song segments: corr(audioDist,spaceDist) hilbert 0.304 > morton 0.246 > row-major 0.066; temporal-neighbor maxJump 1.0 vs 7.07 | DONE: 64/64 tiles written, consecutive-adjacent 63/63 (sidecar-verified), tile0 dur8 10.05dB. Vision: no visual pattern continuation claimed (segments genuinely differ); win = traversal continuity + statistical locality for agents/readers |
| 30 | quat-vision v2 (Marshall stereo sonogram): V=|LR| 80dB-clip, hue=IID smoothed (0.58-0.33*IID), S=IPD coherence (smoothed L*conj(R)/|L||R|) | Marshall IID/IPD visualization paper (brightness=mag, hue=IID, saturation=IPD; sources separable by color) | DONE: vision confirms distinct pan-hue regions per passage (purple-blue / magenta opposite-pan transient lines / teal / cyan-green), high saturation (coherent), black HF silence with transient spikes. Caveat: linear freq axis leaves top ~35% empty on 48k music |
| 31 | Atmos readable pack: atmos-encode/decode with --gate 1068 --depth16 (per-channel thermal tiles in atlas + header blocks + JSON sidecar) | row27 pack applied to 7.1 bed + objects | MEASURED (synth 10ch): FL23.81 FR19.77 C22.02 LFE20.62 SL24.57 SR24.63 SBL24.83 SBR23.09 Obj1 21.19 Obj2 16.50 dB, corr>=0.9964 all; vision: 8 bed tiles read as spectrograms (fundamental/partial/harmonic stack), object tiles show true gated-pulse vertical transients |
| 32 | Atmos atlas fractal fill: empty grid slots get nearest-scaled whole-atlas copy (no black voids) | GAAD fractal-mini doctrine (row18) | DONE (same build); decode unaffected (empty slots never read) |
| 33 | Full-song Hilbert poster @1024 gate1068 (3168x1960, 64 tiles, golden-time maxdur16 head) | rows27+29 combined; cram sweep sec8 (res1024 dur16=12.39 tier) | MEASURED: tile0 dur16 12.26 corr0.9770, tile30 dur1 17.66/0.9915, tile63 dur1 21.20/0.9965 (vs res512 dur17 cascade 3.12dB); vision: no voids, gradual locality drift, tiles read as spectrogram heatmaps (harmonic detail lives in per-tile exact files, poster is the map) |
| 34 | Warmth strip (vision furniture, viz-only): per-second spectral-centroid -> color temperature blocks in chroma strip above tick rows; value=relative energy | centroid->temperature mapping (EssentiaTD, Sonicolour): low centroid=orange/warm, high=blue/bright | DONE zero-damage (test PASS identical SNRs, legacy byte-identical); MEASURED strip RGB: harm stack (255,194,38) warm orange, 6kHz bright (38,255,248) cyan-blue, song greens graded by level; vision: distinct blocks + boundary ticks confirmed |
| 35 | Calibration ramp (vision furniture, viz-only): plasma gradient + 4 gray patches in free top strip x>=400 | fiducial/VLM exposure calibration practice | DONE (same build as row34 verification cycle) |
| 36 | Furniture transport survival (JPEG q75 4:2:0 vision check on gate1068 tile): finders/gray swatches/plasma ramp/warmth blocks+ticks all readable after subsampling | IMAGE_COMPRESSION tiers: vision layer is luma/low-freq-chroma by construction | VERIFIED by vision: achromatic luma targets intact, smooth ramp intact, warmth blocks distinct (dark/med/lime/med preserved) -- vision tier survives the transport that kills waveform phasor |
| 37 | Onset spikes (vision furniture, viz-only): per-frame spectral flux as white bars over warmth strip; local-adaptive threshold (1.8x local median +-16f, 18% interior peak, local max +-2f) | ISMIR spectral-flux ODF; MEASURED iterations: v1 15% global = comb noise on steady pad; v2 global median x4 = rejects true bursts (burst/leakage ratio only ~2.1 in 1025-bin log flux); FINAL masked log-flux (bins within 50dB of frame peak only) + local threshold | DONE: clicks detected at 0.125/0.373/0.623/0.873 (true 0.125/0.375/0.625/0.875), steady harm/bright6k clean, song4 ~21 spike groups sparse; zero-damage (test PASS, SNRs unchanged). ZY_DEBUG_FLUX=1 prints C-side flux stats |
| 38 | Mixed-resolution poster tiles `--mixed-res`: per-leaf res by leaf size (min>=512px -> 1024 else 512, capped by --res), sidecar records per-tile res | multi-res STFT fusion literature (different resolutions per region; cram sweep sec8: res buys quality at long durations) | DONE: cascade song100 -> 3x1024 + 8x512 tiles; tile0 (1024,dur16) 12.26dB, tile10 (512,dur4) 10.89dB. LIMIT: res<512 broken by ZH header layout (basin blocks overflow x256; measured res256 corr 0.0084) -- floor 512 documented |
| 39 | Transport tiers re-verified on current build (song4): phasor gate14 PNG 12.06 / JPEG444 q95 11.92 (parity) / JPEG420 q82 -5.33 (dead, subsampling law); thermal gate1068 depth8 PNG 12.29 / WebP-lossless 12.29 (parity, alpha survives). CONSTRUCTION LIMIT: thermal pack needs alpha channel -- JPEG (no alpha) can never carry it; WebP/PNG only | gauntlet sec7 laws + alpha-channel analysis | VERIFIED measured this build |
| 40 | Octave redundancy `--octave`: per-tile hi-res 1024 companion exact files beside leaf tiles (ch0; composite unchanged, sidecar hi_file) | multi-res fusion literature + cram sweep (resolution buys quality at fixed duration) | MEASURED: tile0 dur10 lo512 8.64 -> hi1024 16.11 dB (+7.5); tile3 dur10 8.24 -> 13.96 (+5.7); 11/11 hi files written, JSON valid. Recovery: hi file = quality tier, leaf tile = fallback |
| 41 | quat-vision v3 log warp: render-only log-frequency row remap (25Hz..24kHz) after IID/IPD features; bass expanded, HF compressed | CQT pitch-invariant harmonic spacing literature; v2 linear axis wasted top ~35% | DONE: vision confirms top filled (thin black cap only), pan hues intact, broadband events hue-consistent bottom-to-top; costs: bass stair-stepping (nearest row), HF compression moire |
| 42 | FLAGSHIP poster (current stack, full song 187s): hilbert grid 3168x1960, gate1068 depth16, golden-time, --octave companions, furniture v2 (finders/calibration/warmth/onsets/ticks) | rows 25-41 combined | MEASURED: 64 tiles + 64 hi files; tile0 lo512 10.05dB -> hi1024 16.73dB; tile40 lo 13.52dB; VISION: no voids, structured green warmth strips on every tile, fractal mini top-right; tile0 strip reads as 8 graded warmth blocks + ~40 onset spikes (strong: 0.6/2.1/3.3/4.4/6.1/7.9s) + aligned ticks. Artifact: posters/song_hilbert_octave.png (local) |
| 43 | Gauntlet v2 (144 runs, current build): thermal PNG -4.73 -> 9.41 (alpha fix at matrix scale); readable1068 PNG 9.37/0.418, WebP-lossless parity 9.35; base/grey/jsafe/base1024 rows unchanged vs v1 (furniture zero-damage at scale); alpha modes dead under JPEG by construction, thermal logspec survives 444 (0.306) | IMAGE_COMPRESSION.md sec7 v2 | DONE: docs/IMAGE_COMPRESSION.md sec7 replaced with v2 table |
| 44 | gaad-decode composite tier: poster+sidecar -> WAV without per-tile files. Encode: area-average blit (block-constant header survives) + sidecar stores gate/depth/basin peaks per tile. Decode: bilinear leaf extraction + full ZH header repair from sidecar (flags/peaks/misc recomputed). Bugs found+fixed en route: nearest extraction corrupted header res (OOB crash in decode_core), list-end overrun | self-describing archive / region-decode literature | MEASURED (song100 cascade): 11/11 tiles, RMS restored every segment (was collapsed), logspec 0.53-1.09 plain / 0.82 overall with --gl 32, waveform corr 0.19. VERDICT: spectral last-resort tier (poster alone recovers envelope+level); exact tiles/octave hi files remain the fidelity tiers. Pre-peaks sidecars fall back to lite repair |
| 45 | Cividis thermal tier `--gate 2048` (implies thermal 32; misc-block bit4): CVD-safe blue->yellow magnitude ramp (17 anchors from published 256-entry table, LUT invert) | Nunez et al. 2018 cividis; RESEARCH_100 B8 | MEASURED parity: song 12.23dB and harm 20.23dB identical to plasma equivalents (gate3116 readable+cividis). Vision: monotonic blue(quiet)->yellow(loud), harmonic striations in lower half; tier value = colorblind-safe + grayscale/print legibility at zero fidelity cost |
| 46 | Few-shot reference strip B7: `refstrip` command + gaad-shapes `--ref-margin` companion file. Six known tokens (silence/sine110/sine440/harmonic220/noise/clicks) through the identical gate/depth pipeline at res512, area-blitted into cells + JSON legend | few-shot VLM spectrogram literature (2 examples/class optimal; GPT-4o 35%->70% 10-shot) | DONE: vision identifies all 6 tokens correctly with correct reasoning (line heights, harmonic spacing, click verticals). Display/teaching tier, zero payload interference |
| 47 | FLAGSHIP v2 (bin19 stack): Hilbert 3168x1960 gate1068 depth16 golden-time octave, area-average blit, sidecar gate/peaks, + refstrip companion (bin21). v1 purged (superseded, regenerable) | rows 42-46 combined | MEASURED: 64 tiles + 64 hi + 64 peaks entries; composite gaad-decode --gl32: 64/64, vs R-channel corr 0.414 logspec 0.816 RMS restored (composite carries last-blitted channel); vision: clean 8x8, green strips all tiles, fractal mini top-right. Artifact: posters/song_hilbert_octave_v2.png + _refstrip.png (local) |
| 48 | Atmos fractal-fill VERIFIED (closes open item): empty atlas grid slots filled with nearest-scaled whole-atlas copies | row31-32 patch, previously unverified | MEASURED: fresh decode of fill atlas = pre-fill SNRs to +-0.01dB all 10 channels (FL23.81 FR19.77 C22.02 LFE20.62 SL24.58 SR24.64 SBL24.83 SBR23.09 Obj1 21.19 Obj2 16.51); vision: bottom-right slots show recursive Droste atlas copies, no black voids |
| 49 | In-tile Hilbert fold `--gate 4096` (misc bit1; basin50 moved to nibble bit2, backward-compatible): per-band feature-plane cells reordered by Hilbert curve rank (exact sort bijection), decode inverts | SFC audio representation literature (arXiv:2201.02805); RESEARCH_100 B4 | MEASURED exact parity: song 12.23dB and harm 20.41dB = unfurled equivalents (permutation lossless); 83% of zone pixels differ from plain thermal tile. Vision: curve-sweep dash texture within bands (bands persist by construction); tier = JPEG/DCT locality + art variant. Transport measured: half-resize logspec 0.550 vs plain 0.584 (small spectral gain, waveform dead both) |
| 50 | Oklab-plasma thermal tier `--gate 8192` (implies thermal; misc bit3): same plasma anchors interpolated in Oklab (perceptually uniform, Ottosson 2020) with LUT invert | RESEARCH_100 B8 (Oklab half) | MEASURED parity: song 12.23dB, harm 20.22dB vs plasma 12.23/20.23 (LUT quantization only). Vision: same harmonic/transient structure, perceptually even ramp steps |
| 51 | Bench matrix v2 rerun (current build, /tmp/zephyr_cur=bin22): all phasor-tier numbers identical to STRATEGIES table (mp3 15.96@1024, trumpet 19.67, glock 11.05, cello 22.00; pred still dominated -1.15..-5.16); glock8s dur8@1024 9.53dB corr0.985 (supersedes 5.71 manual segment) | bench_matrix.py | DONE: STRATEGIES updated; furniture+thermal-fix era = zero fidelity drift on phasor tiers |
| 52 | Compact ZH header for res<512 (8px blocks, misc block20, basin peaks fit x<160; 16px legacy layout byte-identical at res>=512) + mixed-res floor lowered to 256 | row38 LIMIT (res256 corr0.0084) | MEASURED: res256 gate1068 song4 5.51dB corr0.8511 (was -5.50/0.0084), harm 9.71/0.9596, song2 2.66/0.8216; LEGACY_IDENTICAL cmp at 512; test PASS. Vision: readable bands + header at thumbnail size |
| 53 | Flagship poster platform-JPEG survival: v2 poster (49.7MB PNG) -> JPEG q82 4:2:0 (2.04MB) -> gaad-decode composite vs song R channel. Platform research 2026: Discord free cap 20MB/file (Aug 2026), X free 5MB + ~q85 JPEG re-encode (Premium 4K uncompressed) -- flagship PNG exceeds both, JPEG tier is the distribution form | rows 44/47, IMAGE_COMPRESSION | MEASURED: JPEG composite logspec 0.822 vs PNG composite 0.816 (spectral envelope survives platform JPEG at poster scale, RMS 0.095 restored); waveform corr -0.0075 vs 0.414 (phase tier dead, per subsampling law). Verdict: poster-alone spectral recovery works from a 2MB JPEG; exact tiles/high companions remain the fidelity path |
| 45 | Cividis thermal tier VERIFIED (closes verification gap; wired earlier via 17-anchor Nuñez et al. 2018 table, misc bit4): `--gate 2048` implies thermal, cividis_rgb/cividis_invert LUT pair | Nuñez/Anderton/Renslow PLoS ONE 13(7):e0199239 | MEASURED exact plasma parity: song 12.23dB corr0.9701, harm 20.23/0.9984 (gate3116 = cividis+read+thermal+flip); vision: dark-blue->yellow ramp correct, harmonic bands sharp and countable on steady harmonics |
| 56 | Cividis Atmos atlas variant (gate3116 depth16): 10ch synthetic atlas in CVD-safe ramp | row45 + atmos | MEASURED: per-channel SNR min 16.57 mean 22.11 (plasma atmos min 16.50 -- parity); vision: 8 bed tiles horizontal bands, 2 object tiles vertical pulse combs, fractal mini-grid fill bottom-right, one packer-remainder black mini-slot (deepest recursion level). Artifact /tmp/atmos_civ.png |
| 57 | res128 compact header extension (bw4, misc block20@4px): encodes/decodes without crash, fidelity ~0dB -- REJECTED as audio tier | row52 extension | MEASURED: song128 g1068 -0.04dB corr0.065, harm 0.06/0.133, g0 -0.02/0.069 (feat zone 96px wide squeezes 1025 bins; furniture dominates). Kept code (legacy byte-identical, test PASS) as thumbnail limit; mixed-res floor stays 256 |
| 54 | Gauntlet v3 (258 runs: 3 signals x 14 modes x 7 transports): cividis/oklab/hilbert-fold at readable parity (9.37dB/0.418), webplossless parity for new d8 thermals, res256read weak-but-resize-robust (half logspec 0.521 best), hilbert-fold JPEG444 logspec 0.401 vs 0.486 plain (locality pays); v2 rows zero-drift | gauntlet.py v3 | DONE: IMAGE_COMPRESSION sec7 addendum; results /tmp/gauntlet/results.tsv |
| 58 | Mixed-res tier selection FIX: min-dim thresholds degenerated on wide Hilbert leaves (396x245 -> all res256, tile0 dur16 lo SNR -0.00 cram collapse); replaced with leaf-area tiers (>=512^2 ->1024, >=256^2 ->512, else 256) | row38/52 | MEASURED cascade song100: 3x1024 + 2x512 + 6x256 tiles; Hilbert leaves (97020px^2) -> 512 tier as intended. Bad v3 encode purged, re-encoded |
| 59 | Flagship v3 (bin27): Hilbert 3168x1960 --res 1024 --gate 1068 --depth16 --golden-time --mixed-res(area tiers) --octave --ref-margin; v2 purged | rows 47/58 | MEASURED: 64 tiles all res512 tier (uniform Hilbert leaves 97020px^2), tile0 dur16 lo 4.32dB (duration allocation follows --res 1024 capacity while leaves encode 512 -- cram tension, hi1024 companion 12.26 rescues), tile40 lo 14.58/hi 18.00; composite gaad-decode --gl32 vs R corr 0.4025 logspec 0.787 (v2: 0.414/0.816); refstrip companion written during encode; vision clean 8x8 + fractal mini. Artifact posters/song_hilbert_mixed_v3.png |
| 60 | JPEG-versatility poster tiers (song100 cascade posters -> JPEG q82 420 -> gaad-decode composite): grey-mag gate64+GL64 logspec 0.430-0.435 (PNG control 0.434 -- JPEG costs nothing, achromatic by construction), jsafe gate16+GL64 0.467, thermal gate1068+GL32 0.675 (PNG control 0.820). Grey poster JPEG is also smallest (0.94MB vs thermal 1.64MB) | rows 39/44/53; user steer: JPEG versatility over lossless | MEASURED: grey = best poster-level JPEG-survival tier (spectral envelope); waveform corr dead in all composite tiers (expected). Grey hilbert flagship poster encoding as the distribution artifact |
| 61 | Grey flagship poster (Hilbert 3168x1960 gate64, 64 tiles + octave companions + refstrip): JPEG q82 420 composite logspec 0.213 vs PNG composite 0.207 (JPEG cost 0.006); thermal flagship composite was 0.787/0.822. Poster PNG 18.6MB (under Discord 20MB free cap), JPEG 1.21MB. Tile0 GL64 waveform -3.56dB by design (spectral tier) | rows 47/59/60 | MEASURED: grey composite vs R logspec 0.207 PNG / 0.213 JPEG420, RMS restored both; vision: greyscale bands/transients readable, green strips + fractal mini, no voids. Artifact posters/song_grey_flagship.png = distribution flagship |
| 62 | gaad-decode rect scaling (sidecar canvas vs actual poster dims: rects scaled/clamped, platform-resized posters decode) + grey-fold verdict | rows 60-61 | MEASURED: grey flagship resized 1584x980 (0.5x) + JPEG q82 420 (362KB) -> composite logspec 0.260 vs R (full-size JPEG 0.213, PNG 0.207): platform downscale costs little. Anti-result: hilbert-fold GREY tile JPEG420 logspec 0.425 vs plain grey 0.167 (fold scrambles luma into DCT-hostile texture; fold helps only thermal/JPEG444) |
| 63 | Print/photo tier: gaad-shapes --print-margin (white quiet zone, 4 QR-style 1:1:3:1:1 finders, alignment ticks, step bars; sidecar print_margin) + C11 rectify (percentile threshold, profile row-scan, grid clustering median centers, 8x8 homography solve, bilinear warp) | rows 44/60 | MEASURED (simulated phone photo: perspective quad + blur1.2 + JPEG80): C rectify finds all 4 centers (x exact, y ~15px tilt bias); rectified poster vision = flat axis-aligned, finders square. gaad-decode composite logspec: ORIG print poster 0.370 -> PHOTO rectified 0.965 (blur is the loss, not geometry) -> rect+unsharp 1.316 (sharpening HURTS). Photo tier = last-resort spectral envelope; res256 print-robust variant testing |
| 64 | Print-robust res256 tiles (gate64 + print-margin): photo tier parity | row 63 | MEASURED (same simulated photo): res256 ORIG composite logspec 0.781, PHOTO rectified 0.784 (photo blur/warp cost ~0 at 2x cell size) vs res512 ORIG 0.370 / PHOTO 0.965. Print/photo posters should encode res256 (or 384): coarse cells outlast camera blur; res512 reserved for screen/JPEG tiers |
