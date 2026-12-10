# All Image Compression — reference + Zephyr transport design

Researched 2026-12-10. Every family below is mapped to what it does to
Zephyr payloads (phasor G/B channels, magnitude R, thermal RGB-as-magnitude,
grey magnitude, quat components, sync ticks, header blocks). Measured Zephyr
numbers are marked **[Z]**; the rest are sourced reference values.

## 0. The shared anatomy

Every codec is some subset of: **predict → transform → quantize → entropy-code**.

- *Prediction* decorrelates (neighbors copy/estimate; store residual).
- *Transform* concentrates energy (DCT 8×8, wavelets, lapped, squeeze).
- *Quantization* is the ONLY lossy step in most designs (deadzone → zeros).
- *Entropy coding* is always lossless (Huffman / arithmetic / ANS / LZ+Huff).

Design law for Zephyr: **quantization is tolerable, subsampling is death,
statistical regeneration is total death** — measured below.

## 1. Lossless families

### PNG (DEFLATE + per-row filters)
Filters: None/Sub/Up/Average/Paeth (Paeth = nearest of left/above/upper-left
predictor). Wrong filter choice inflates size 10–30%. zlib level 9 + adaptive
filtering is the default best; Zopfli re-encode −3–8% more, much slower
(zopflipng); optipng/oxipng −5–15%. Adam7 interlace exists (platforms ignore).
**Zephyr**: archival tier. Our C11 writer uses stored DEFLATE (correct,
not optimal) — a zopfli/libdeflate pass is a pure size win, zero risk.
[Z] our PNG sizes are the *uncompressed-ish* upper bound.

### JPEG-LS (LOCO-I, MED predictor + Golomb)
Beats PNG by 5–11% on natural images (Waterloo set). Context-adaptive
median-edge prediction. No mainstream platform support. [C] reference only.

### WebP Lossless (VP8L)
Reversible transforms (14 spatial predictors chosen by green channel per
block, color transform, palette, pixel packing) → LZ77 (2D distances) +
canonical Huffman. ~15–25% smaller than PNG typically.
**Zephyr**: good archival alternative where PNG size matters; exact.

### JPEG XL Modular (lossless mode)
Self-correcting weighted predictor + MA-tree contexts, RCT (reversible
color transform), palette/delta-palette, **Squeeze** (reversible Haar-like
wavelet), entropy = {plain, prefix-Huffman, ANS/rANS} × {no-LZ, LZ77},
smallest wins per image. Slowest setting beats PNG by ~18% on photo sets.
**Zephyr**: best lossless still-image codec available; archival T0 alt.

### FLIF (MANIAC) — superseded by JPEG XL
Meta-adaptive near-zero integer arithmetic coding; claimed PNG/WebP/JPEG2000
lossless wins in its era. Historical. [C]

### QOI (Quite OK Image)
Byte-tag stream (index/diff/luma/run ops), 162 MP/s encode vs libpng 5.5 MP/s;
size between libpng and stb_image_write. Terrible ratio, glorious speed.
**Zephyr idea**: a QOI-*style* streaming tile dump for live/joiner joins. [C]

### Context-mixing frontier (Komla, FMT)
Komla: 6.4% smaller than JPEG XL −e10, 15.7% < WebP-lossless, 34.8% < PNG;
JPEG recompression 24.7% (Lepton 21–23%, Brunsli 20.3%, packJPG 20.9%).
FMT: fixed-parallel-step GPU codec, Pareto-beats all on size+speed on-GPU. [W]

### JPEG recompression (Lepton / Brunsli / packJPG)
Losslessly transcode *JPEG DCT coefficients* with learned/structured entropy
models: −17–23% size, byte-exact coefficients. **Zephyr lesson**: DCT-domain
entropy modeling is where the remaining 20% lives; a Zephyr-native
"DCT-coefficient poster" could ride this directly. [C]

### EXR lossless (ZIP16 / PIZ / PXR24-exact)
ZIP: horizontal-difference + zlib on 16-scanline blocks (photos → 45–55%).
PIZ: wavelet + Huffman (grainy images). PXR24: exact for HALF/UINT, ~3e-5
rel err for FLOAT. **Zephyr**: EXR-ZIP half = archival poster format with
float headroom (values >1.0 legal — phasor planes unclamped!). [B]

## 2. Lossy families

### JPEG (baseline + progressive)
8×8 DCT → scalar quantization (quality-scaled tables stored in file) →
zigzag RLE + Huffman. Independent controls: **quality (tables) ≠ sampling
(factors)** — q100 with 4:2:0 still loses chroma (Pillow defaults subsample!).
- 4:4:4 / 4:2:2 / 4:2:0 / 4:1:1 = chroma planes at (1,1)/(2,1)/(2,2)/(4,1).
- Measured (product photos, same tables): 4:2:0 costs **+21% edge error for
  −15.6% bytes**; at equal bytes 4:4:4 wins at EVERY quality; greyscale image
  → chroma error exactly 0.000 (flat planes, nothing to average).
- Restart markers + progressive spectral selection exist (error resilience /
  progressive render). Arithmetic coding rare.
**[Z] measured on Zephyr tiles (song 4 s, 512):**
| transport | base phasor SNR | thermal SNR |
|---|---|---|
| PNG | 12.24 | 12.23 |
| JPEG q98 4:4:4 | 12.19 | 12.14 |
| JPEG q95 4:4:4 | 11.82 | 11.79 |
| JPEG q90 4:4:4 | 10.89 | 10.15 |
| JPEG q95 4:2:0 | 0.54 | 0.52 |
| JPEG q82 4:2:0 | 0.51 | 0.52 |
| q90 4:4:4 ×2 (double) | 10.98 | — |
| q82 4:2:0 ×2 | −0.14 | — |
**Law: subsampling destroys phasor at ANY quality (−11.7 dB); 4:4:4 keeps
full decode to q90. Same-QF double compression is idempotent (lattice).**

### JPEG 2000 (wavelet + EBCOT)
DWT (5/3 reversible lossless / 9/7 irreversible) → codeblocks (64×64) coded
bit-plane by bit-plane with context arithmetic coding → embedded quality
layers + resolution levels + precincts (spatial random access) + tiles.
Decode can stop at ANY truncation point (SNR/resolution scalable stream).
**Zephyr**: the *streaming poster* blueprint — one JP2 carries every
resolution tier; precinct = our tile. No platform support. [C]

### WebP lossy (VP8 intra)
16×16 macroblocks, directional intra-prediction from already-decoded
neighbors (V/H/DC/TrueMotion + 4×4 sub-modes), integer DCT/WHT residual,
probability-model entropy. ~25–35% smaller than JPEG at matched quality.
**[Z]** gauntlet includes webp85 (pending results). Prediction smoothing is
expected to hurt phasor less than subsampling but more than JPEG-444.

### AVIF (AV1 intra)
Directional prediction (many modes), chroma-from-luma, flexible partition
trees, DCT/ADST transforms, context arithmetic coding; 4:2:0 default,
4:4:4 possible; 8/10/12-bit; ~40–60% smaller than JPEG at matched SSIM.
**Film-grain synthesis: encoder strips grain, decoder REGENERATES different
grain — pixel tests fail by design.** For Zephyr tiles (noise-like phasor
planes = "grain"), AVIF-FGS is statistical data death. AVIF without FGS at
4:4:4 is a candidate T2. [C]

### JPEG XL VarDCT (lossy)
XYB perceptual color (LMS-based, γ=3), varblock DCT 32/16/8 chosen to
minimize coefficient entropy, adaptive quantization, chroma-from-luma (CfL),
Gaborish/edge filters, noise synthesis (again: regenerated, at high q only),
**NO chroma subsampling for fresh encodes** (ANS makes it redundant;
subsampling exists only for lossless JPEG transcode). rANS (+optional LZ77)
≈ arithmetic density at Huffman speed. ~48% < JPEG at SSIM 0.95 (2 MP photo).
**Zephyr**: the principled T2 transport — phasor planes are data, XYB+VarDCT
treats them as signal; verify with gauntlet-style test when libjxl present. [B]

### EXR lossy (B44 / DWAA)
B44: 4×4 half-blocks → 14 bytes (44%), or ~22% with luma/chroma split;
fixed ratio regardless of content (playback-friendly). DWAA: JPEG-like DCT
quantization over 32-scanline blocks. **Zephyr**: B44-on-phasor = bounded
error, content-independent size — predictable posters for video. [C]

### Palette quantization (PNG-8/pngquant)
≤256 colors + dithering: −60–80% size, catastrophic for continuous phasor/
thermal data (banding = invented contours). Never for payload planes. [C]

## 3. The destroyers, ranked (for audio payloads)

1. **Chroma subsampling 4:2:0** — averages 2×2 chroma; per-pixel phasor and
   per-pixel thermal color die at any QF. [Z] −11.7 dB, flat across q75–q95.
2. **Statistical regeneration** (AVIF film grain, JXL noise synthesis) —
   replaces data with look-alike noise by design. Never enable on payloads.
3. **Directional prediction smoothing** (VP8/AV1 intra) — copies neighbors;
   phasor planes are anti-correlated by nature → residual explodes or smears.
   [Z pending webp]
4. **Palette quantization** — invented bands.
5. **DCT quantization (4:4:4)** — *tolerable*: q95 costs 0.4 dB [Z].
6. **Platform resize** (>2560 px Telegram) — resampling is a low-pass; sync
   ticks + header survive, phasor partially survives if resize is ≥50%.
7. **Double compression at same QF** — idempotent [Z] (lattice property:
   requantizing multiples of Δ₁ with Δ₂=Δ₁ returns same coefficients).

## 4. Platform matrix (measured/published, 2025–26)

| platform | photo path | file path | notes |
|---|---|---|---|
| Telegram | ≤2560 px, QF≈80–87, 4:2:0, metadata stripped; may pass-through existing JPEG within limits (ACM ARES'22) | **byte-exact** (as file/document) | HD toggle keeps more pixels; Bot API sendPhoto ≤10 MB, w+h ≤10000 |
| Discord | QF80 libjpeg-turbo, CDN thumb recompressed | original preserved (upload as file) | free ≤25 MB (2026: 20 MB chat), Nitro 500 MB |
| WhatsApp | recompressed | byte-exact as Document | 2 GB doc limit |
| X/Twitter | ≤4096 px class caps, JPEG/WebP | — | pre-size to cap |
| Facebook | ≤2048 px recommended | — | aggressive |
| Signal | ≤100 MB all | byte-exact (no recompression) | safest common carrier |
| iMessage | 100 MB (carrier-dep), MMS fallback 1.5 MB | — | avoid MMS path |

**Universal rule: "send as file/document" = byte-exact on Telegram,
WhatsApp, Discord, Signal. Photo mode is a lossy transcode with unknown
tables. Design T1 (file) first; T2/T3 are for when the carrier insists on
photo semantics (feeds, previews, thumbnails).**

Metadata (EXIF etc.) is stripped everywhere → all Zephyr identity must be
in-band pixels/header (ours is: ZH header, basin peaks, sync ticks). ✓

## 5. Zephyr transport design (tiers)

- **T0 Archival** — PNG16 (ours) or EXR ZIP half. Byte-exact. Sizes upper-
  bounded by stored-DEFLATE; zopfli/libdeflate/JXL-modular pass = pure win.
- **T1 File-byte-exact** — same bytes, sent as document/file attachment.
  Works on Telegram/WhatsApp/Discord/Signal today. *Default recommendation.*
- **T2 Photo-444** — JPEG 4:4:4 q95 (or JXL VarDCT when available): full
  phasor/thermal decode survives (11.8 dB [Z]). Pre-size ≤2560 px for
  Telegram (pass-through hypothesis: ≤2560 + already-JPEG may skip
  recompression — verify live). Same-QF idempotence: re-uploads don't degrade.
- **T3 Luma-grey spectral** — `--gate 64` (+GL decode): magnitude in luma
  only (R=G=B), flat chroma → survives 4:2:0 by construction. [Z] JPEG
  q75–q90 4:2:0 logspec 0.164–0.170 flat (vs phasor 0.337); waveform SNR
  meaningless (phase rebuilt by GL), spectral identity intact.
- **T4 Block-magnitude** — `--gate 16` (jsafe): 8×8-block-averaged magnitude,
  the coarsest tier; survives any DCT-grid carrier incl. resize.
- **Poster rules**: canvas ≤2560 px for photo paths (≤4096 X); bigger posters
  split or go T1. Tiles carry sync ticks for crop/rescue. Header in-band.

## 6. Resolution & size doctrine

- Tile ladder (measured): 512 = summary speed, 1024 = +3…11 dB fidelity,
  2048 = archive (diminishing; bench3/matrix).
- Duration per tile is the real budget: res×frames ≤ ~2·10⁵ TF cells keeps
  decode fast; 8 s @1024 works after header-sized decode fix.
- Poster caps are platform facts (2560/4096), not codec limits: GAAD shapes
  canvases should be generated AT the target cap (2048 default).
- File-size ceilings: Telegram photo 10 MB (Bot), doc 2 GB; Discord 25/500 MB;
  Signal 100 MB. A 2048² PNG16 poster ≈ 12 MB stored-deflate → T1 or T2.

## Sources (selected)
JPEG XL spec/paper arxiv:1908.03565 + jpegxl.info glossary · Pillow
subsampling study (benhalpern) + jpain.io chroma measurements ·
developers.google.com webp compression + RFC 9649 · AVIF guides
(webiano/imageguide/compresto) · JPEG 2000 Taubman & Marcellin + EPFL ·
openexr.com Technical Introduction · qoibench (qoiformat.org) · PNG book
ch.9 (libpng.org) · Komla/Lepton/Brunsli numbers (github paatai/Compress) ·
double-JPEG lattice (MDPI 2025, arXiv:2211.04750) · platform matrix:
phasm.app 15-platform study, pixohub, changethisfile limits table.


## 7. Gauntlet results v2 (144 runs: 3 signals x 8 modes x 7 transports, current build)

Mean over song/glockenspiel/trumpet 4 s excerpts. SNR = waveform;
logspec = spectral-envelope distance (lower better; note smoothing can
game logspec — read both). v2 supersedes v1: thermal rows are now from
the FIXED build (alpha-residual guard, row 26) and include vision
furniture (base/grey/jsafe/base1024 rows unchanged vs v1 prove zero
damage at matrix scale).

| mode | PNG | JPG444 q95 | JPG420 q82 | JPG420 q75 | JPG420+half | WebP85 | WebP-lossless |
|---|---|---|---|---|---|---|---|
| base512 | 9.28 / 0.301 | 8.48 / 0.295 | 1.35 / 0.230 | 0.22 / 0.236 | -2.19 / 0.341 | 1.16 / 0.225 | - |
| gate14_512 | 9.11 / 0.664 | 8.84 / 0.651 | -2.56 / 0.475 | -2.44 / 0.478 | -1.36 / 0.476 | -2.64 / 0.471 | - |
| thermal512 | 9.41 / 0.301 | -3.96 / 0.306 | -3.97 / 0.286 | -4.30 / 0.284 | -4.23 / 0.268 | -3.87 / 0.285 | - |
| grey512+GL64 | -3.87 / 0.216 | -3.77 / 0.214 | -4.23 / 0.224 | -3.89 / 0.222 | -3.00 / 0.221 | -2.56 / 0.300 | - |
| jsafe512+GL64 | -2.59 / 0.299 | -2.24 / 0.295 | -2.82 / 0.298 | -2.62 / 0.296 | -3.07 / 0.312 | -2.82 / 0.305 | - |
| base1024 | 15.39 / 0.223 | 15.76 / 0.228 | 2.39 / 0.170 | 2.37 / 0.169 | -1.27 / 0.314 | (runtime) | - |
| readable1068 | 9.37 / 0.418 | -5.27 / 0.486 | -4.95 / 0.608 | -5.12 / 0.604 | -2.60 / 0.739 | -5.92 / 0.708 | - |
| readable1068d8 | 9.36 / 0.425 | -5.55 / 0.482 | -4.85 / 0.610 | -5.04 / 0.604 | -1.97 / 0.539 | -5.83 / 0.706 | 9.35 / 0.425 |

Notes: thermal/readable JPEG rows drop alpha (construction limit —
phase lives in alpha), so waveform SNR there is dead by design while
logspec (magnitude envelope) remains partially readable. WebP-lossless
(d8 alpha tier) = PNG parity 9.35 / 0.425. v1's WebP harness failures
are gone (reader widened + block-averaged header sizing); v1 grey
WebP85 logspec 0.831 is superseded by 0.300.

**Verdicts:** (1) JPG444 q95 = PNG within noise for phasor modes.
(2) 4:2:0 kills waveform everywhere (<=2.4 dB) but grey512 logspec
stays FLAT (0.214-0.300) across every transport incl. half-resize —
grey is the transport-proof spectral tier. (3) Half-resize kills
phasor (base1024 15.4 -> -1.3). (4) Resolution dominates mode.
(5) Readable1068 trades logspec (0.418 vs thermal 0.301) for vision
readability at equal waveform SNR; its alpha tier transports only via
PNG/WebP-lossless at parity.


### Block-chroma experiment (gate 128) — FAILED, kept as dominated variant
Design: magnitude in G (JFIF luma weight 0.587), phasor in R/B made
2x2-block-constant so 4:2:0 averaging is identity. Measured (song4):
PNG 3.77 dB (2x2 phasor averaging alone costs ~8.5 dB — phase wraps
pixel-to-pixel, averaging s/co over 2x2 is mush; corr 0.80 survives).
JPEG q82 4:2:0: -1.86 dB corr 0.158 — dead. Root cause beyond averaging:
JFIF Cb/Cr are linear combos involving G (Cb=-0.169R-0.331G+0.5B), so
per-pixel magnitude in G makes chroma vary per-pixel anyway; subsampling
averages that, leaking error into recovered R/B. A YCbCr-native encode
(Y=mag, Cb/Cr=phasor, RGB=inverse-transform) fixes the coupling but not
the averaging mush, and hits RGB gamut clipping. Grey+GL remains the
correct 4:2:0 answer. Also fixed en route: header misc flags moved
block31->block30 (block31 at res512 IS the right sidebar — phantom
blockchroma bit corrupted all decodes; caught by gate14 SNR collapse).

### Gauntlet v3 additions (258 runs: +cividis3116, oklab9260, hilbert5164, res256read, cividis/oklab d8; 2026-12-10, bin25)

New modes at exact PNG parity with readable1068 (mean SNR 9.37, logspec
0.418): cividis3116, oklab9260, hilbert5164. WebP-lossless parity holds
for the new d8 thermal variants (9.37/9.39). res256read is a weak tier
(mean SNR 0.87 PNG, logspec 0.419) but the most resize-robust spectrally
(half-resize logspec 0.521, best in column). Hilbert-fold locality pays
under JPEG 4:4:4: logspec 0.401 vs plain readable 0.486. All v2 mode
rows identical to v2 (zero drift). JPEG rows for all thermal variants
remain waveform-dead (alpha construction limit, row39).

## 8. Temporal resolution rules & cramming

Exact-map doctrine: image columns = STFT frames, frame f centered at
round(f*(len-1)/(frames-1)). Effective hop = samples/frames.

- **Overlap rule (lit):** hop <= N_F/2 (50%) standard; hop <= N_F/4 (75%)
  typical when reconstruction quality matters. Zephyr N_F=2048 @48k:
  quality hop <= 512 samples = 10.7 ms.
- **Cram factor:** CF = hop_eff / (N_F/4). CF<=1 quality tier;
  1<CF<=2 acceptable (~50-75% overlap); CF>2 under-overlapped — phase
  incoherence grows (chirp/fast-transient failures measured).
  Zephyr MEASURED sweep (song, gate0, nogl): res512 dur1 9.95 / dur2 11.32 /
  dur4 12.24 (peak, hop 400, CF 0.78) / dur8 10.02 / dur12 7.81 / dur16 4.42.
  res1024 dur1 13.86 / dur2 15.02 / dur4 16.74 / dur8 16.83 (peak, CF 0.76) /
  dur12 15.91 / dur16 12.39. Sweet hop 94-400 spc; res buys beyond CF
  (750spc: 1024=12.39 vs 512=10.02). Full-song cascade poster (188 s, 11
  leaves, cram bend maxd17): tile0 dur17 SNR 3.17 corr0.7724 -- golden decay
  needs slack: at capacity the allocator goes uniform (17x11).
- **Samples-per-column budget:** TF cells = frames x bins <= ~5e5 keeps
  encode/decode interactive on 1 effective core. Cramming beyond trades
  cells for seconds: duration = cells * hop / sr — you cannot beat
  hop >= N_F/4 without paying phase coherence. That is the cram law.
- **Window switching (lit):** long windows resolve harmonics, short
  windows localize transients; multi-resolution STFTs (DAFx'11) fuse
  both — Zephyr analogue: octave-group tiles with per-group durations
  (RESEARCH_100 #19/#32), durations halving per lower octave.
- **Edge rule:** first/last frames lack full overlap (padding variants);
  exact-map centers handle edges asymmetrically — put sync ticks at
  tile edges so decoders can trim edge frames (ticks exist).
- **Golden-time cram cap:** GAAD golden-time allocator caps tile dur at
  8 s (res512) / 16 s (res1024) = CF<=1.56/1.51 — decay of the timeline
  must respect the cram law or the spiral's long first tiles rot.

## 9. GAAD non-square + fractal redundancy (built)

- `--poster WxH` (e.g. 3168x1960, ratio 1.616 ~ phi) for gaad-shapes;
  canvas need not be square — golden rectangle self-similarity (cut a
  square, remainder is golden) is the subdivision invariant.
- `--golden-time`: segment durations decay phi^(-i/3) along spiral
  order (timeline IS the shape), tail-first reconciliation, cram-capped.
  Needs slack: leaves x 2 s minimum must leave room for decay
  (100 s / 45 leaves -> [8,6,2,2,...]; full songs decay fuller).
- Fractal mini: whole canvas downscaled into the deepest smallest leaf
  (Droste recursion) — vision-confirmed readable; per-tile files stay
  exact (composite is identity, tiles are storage).
- Layout generations measured by vision: (A) uniform <=420px cells in
  golden macros -> uniform grid read. (B) canvas-direct two-pass fractal
  spiral -> treemap read + unwritten-leaf voids (gt_k < nlv). (C) CURRENT:
  golden strip macros (shape_recurse) + Fibonacci corner-cut cells inside
  (min 170 px, emit-always remainders) + golden-time min 1 s over ALL
  leaves (no voids). Vision: recursive phi guillotine cascade -- sizes
  decrease phi-wise parent->child toward the bottom-right corner, every
  cell a scaled copy of the tile motif (maroon header/pink field/neon
  footer), smallest sliver still structured. It is a cascade/treemap in
  phi, not a perimeter-walk spiral chain; one earlier render read as
  spiral, later reads say cascade -- the cascade is the honest name.
- Capacity: Gen-C yields ~11-16 leaves/canvas; long songs use the
  documented cram bend (golden allocator raises maxd, CF>1.5 warning).
  Finer subdivision (min 96-120) reads as columns and breaks the cascade
  -- capacity vs identity is a real dial, default to identity.

### Decoder robustness fix (WebP-roundtripped PNG crash)
`zephyr_tile_samples` peeked single header pixels to size decode buffers;
after lossy transport those pixels are noise -> undersized buffer ->
heap-buffer-overflow in ISTFT (ASAN-caught, rc -6 free(): invalid pointer
in gauntlet WebP rows). Fixed: block-averaged sizing identical to
header_read. WebP85 base512 then measures SNR 0.29 dB -- VP8 intra
prediction + 4:2:0 kills phasor (and grey logspec 0.831 in gauntlet):
WebP lossy is a hostile transport tier for Zephyr; avoid.

### YCbCr-native experiments (measured FAILED, three generations)
Row23 `--gate 256` (2x2 chroma): isolation q95sub0 +2.97 / q95sub2 -2.92 /
q82sub0 +2.13 -> subsampling is the killer, quantization minor; libjpeg
fancy downsampling leaks across 2x2 borders and chroma DCT AC terms quantize
away. Row24 `--gate 512` (8x8 DC-only chroma): PNG -2.15 (phasor vector mush),
JPEG420 -0.81 corr0.354, GL diverges. Combined with RGB blockchroma (row16-ish
history): three geometries, same verdict. **Transport law v2: waveform phasor
survives only lossless or JPEG 4:4:4 q95; under any subsampling the honest
tier is grey-magnitude + GL spectral recovery (logspec flat ~0.165).**
