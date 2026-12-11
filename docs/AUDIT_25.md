# AUDIT_25 — fine-tooth-comb review (2026-12-11)

Method: devil's-advocate negative controls on every load-bearing claim
(printer's-proof: try to break it, keep what survives), Lilypad chained
research (QR/ZXing → homography → RS/CIRC → halftone descreen → Otsu →
coarse-to-fine GL). Each item: evidence → fix → verification.
Items marked DONE were implemented and measured in this audit round (bin48+).

## Correctness bugs found & fixed

1. **DONE — sample-rate truncation + wrong WAV header.** v2/v3 header stored
   sr/1000 (44100→44000) AND mono decode wrote the CLI default 48000 while
   the tile said 44000: every non-48k decode played at the wrong speed
   (measured: 44.1k SQAM out at 48000). Fix: header v4 stores a standard-rate
   table index; `zephyr_tile_sr()` feeds WAV writers; gaad/atmos/poster
   already read sidecar sr (verified). Legacy v2/v3 tiles keep legacy
   semantics (documented). Verify: 44100 exact round-trip; test PASS.
2. **DONE — mono/quat encode time-compression.** Encode mapped ALL input
   samples onto the tile but wrote CLI `--dur` (default 4s) into the header;
   a 74s input decoded as 4s. Fix: duration from actual input (longer input
   wins, warning printed); >255s single-tile refused with gaad-shapes hint.
3. **DONE — quat tiles carried no metadata** (sr/dur CLI-only). Fix:
   `<png>.quat.json` sidecar written at encode, read at decode.
4. **DONE — `ZY_DEBUG_FLUX` mutated the flux array** (`flux[bi]=-1`), so the
   debug env permanently erased the top-12 onset spikes from rendered tiles.
   Fix: debug scan works on a copy.

## Robustness

5. **DONE — unchecked `xmalloc`** (53 sites): OOM → NULL deref mid-encode.
   Fix: fatal message + exit in `xmalloc` (single choke point).
6. **DONE — fixed 8-slot FFT table cache**: >8 distinct sizes silently fell
   back to per-butterfly cosf/sinf (correct but slow, and the drift the
   tables were added to remove returns). Fix: growable cache.
7. **DONE — `gaad_try_exact` trusted sidecar `hi_file` verbatim** in a path
   join (`../` escapes the poster dir). Fix: basename-only.
8. **DONE — sidecar `peaks` parse required exact `"peaks": [` spacing**:
   hand-edited/foreign JSON silently lost peaks → garbage header repair.
   Fix: locate `[` after the key, skip whitespace.
9. **Alignment guard**: shift search runs on any rect ≥8px; sub-header-sized
   rects (hbw blocks don't fit) can only spuriously "improve". Fix: skip
   alignment when rect < 4*hbw px. (Print_poster "regression" from row71
   root-caused in this audit: the testbed PNG had been overwritten by a
   sliver-era re-encode; bin36 and bin47 both measure 2.140 on the current
   artifact — alignment is innocent.)
    (Also fixed this audit: alignment/repair expected-blocks used sr/1000 —
    updated to the v4 index form so v4 tiles don't eat a constant score
    offset; and alignment now skips rects < 4*hbw px.)
10. **Cropped posters are undetectable**: rect-scaling assumes uniform
    resize; a platform crop shifts every rect. Mitigation exists (rectify
    via finders) but gaad-decode has no crop warning.queued: warn when
    poster aspect ≠ canvas aspect beyond 2%.

## Rectify / print

11. **Otsu threshold TRIED AND REVERTED** (devil's-advocate self-catch):
    Otsu on the photo histogram rides to ~p60 (trimodal: bg / poster-white /
    dark content), thr 0.600 → 759 candidates and wrong quadrants on sim1,
    13754 on harshFB. Reverted to the p5/p60 midpoint, which is exact on
    every sim (bin50 re-verified: sim1 TL(479,362) TR(2220,250) BL(378,1672)
    BR(2304,1544); harshFB TR re-detected (3342,939)). Lesson recorded in
    code. A retry-with-Otsu-only-on-failure variant remains possible. 
12. **DONE — halftone descreen option**: photographed halftone prints moiré
    (Purdue descreening research). `ZY_RECTIFY_BLUR=1` applies a 3×3 box
    low-pass to the scan luminance before thresholding.
13. **Two-corner completion missing**: only the 3-found case completes
    (parallelogram + local re-detection, row86). Two destroyed finders =
    hard fail. Queued: adjacent-pair completion from the known finder
    aspect (W:H from canvas), then local re-detection as in row86.
14. **Mid-edge redundant finders (encode side)** — the glare lesson (row86)
    argues for finders at edge midpoints too. Queued design: 2 extra smaller
    finders top/bottom-centre in the print margin; rectify votes among all
    candidates. Cost: margin pixels only.

## Transport / tiers

15. **Thermal composite JPEG gain unexplained but real**: PNG 0.780 vs
    JPEG420 0.587 / AVIF 0.586 (song100 cascade, this audit; row60 saw the
    same direction). JPEG smoothing denoises the area-averaged composite.
    Action: document thermal-poster → JPEG/AVIF as the *preferred* composite
    transport (not a fallback). DONE (row89).
16. **Thermal exact tiles through RGB pipelines lose alpha** (gauntlet v4
    anomaly, row75). Queued measurement: AVIF-with-alpha on a thermal tile
    (libaom via pillow-avif-plugin preserves alpha) vs WebP-lossless.
17. **Warmth strip is chroma**: 4:2:0 transport greys it out (vision q75
    checked the top strip only). Document as PNG/J444-only furniture.
18b. **DONE — proportional cram bend** (bin51): Hamilton largest-remainder
    scaling replaces the uniform cap raise; cascade tiers 23-24/12/6s
    (was flat 17s); non-mixed sidecar identical vs casc36. Catalog row90.
19b. DONE v1 (bin58-59, catalog row94) — XOR +1 parity over exact tile files, gaad-repair reconstructs one lost/corrupt tile byte-identical; GF(256) multi-parity queued as v2. Original item: **RS-style cross-tile erasure coding**: octave companions + exact
    fallback (rows 40/76) are 1+1 redundancy. True interleaved RS across
    tiles (CIRC, arXiv:2409.07429: tensor-product RS for burst loss in
    images) would recover *destroyed* tiles from survivors. Big feature;
    design sketched in STRATEGIES ECC doctrine. Queued as the next major
    build after this audit.

## Decode speed

19. **Coarse-to-fine GL**: FGLA momentum was negative (row83) because
    early-stop already takes the plateau. Literature (fast GL via
    multiresolution) suggests hop×2 warm-start; expected gain now small
    (GL tol0.01 ≈ 15 iters). Deprioritized with rationale; revisit only if
    profiling shows GL >90% again after items 5–6.
20. **DONE — env knob documentation**: ZY_GL_TOL/BETA/FAST/DEBUG/
    EARLYSTOP, ZY_DEBUG_FLUX (now output-neutral), ZY_RECTIFY_BLUR added to
    README env table. (Row82 partially documented; consolidated here.)

## Docs / hygiene

21. **DONE — README catalog range stale** (25-72 vs actual 25-89).
22. **DONE — Makefile test gate verified**: `make test` propagates the
    binary's exit code (do_test returns 1 on failure). No change needed;
    recorded so it isn't re-litigated.
23. **Poster segfault (row ~631, RC139, single occurrence)** never
    root-caused. ASan sweep this audit (test/encode/gaad-decode/rectify/
    atmos) clean; poster path added to the sweep. If it recurs, `catchsegv`
    recipe is in the plan notes.
24. **Hilbert layout for non-pow2 tile counts** untested (65 tiles would
    need a 128-cell curve with 63 invented empties?). Queued: encode a
    65s song with --hilbert and verify sidecar continuity; fractal-fill
    invented cells if needed.
25. **Fractal-mini tax**: leaf 63 carries a whole-canvas copy (~1/64 of
    poster area) for branding/preview. Measured cost is real but small;
    keep (row42/59 flagship recognizability), note in STRATEGIES.

## Devil's-advocate verdicts (claims attacked, survived)

- Alignment (row71): attacked via the print_poster anomaly — innocent
  (artifact substitution, bin36≡bin47).
- GL early-stop/tol (rows73/74/82): quality deltas ≤0.027 logspec for ~2×
  speed; plateau confirmed by iteration logs (mean 14.8 @ tol0.01).
- FFT tables (row85): neutral speed, kept for drift removal — re-verified
  by cache-grow fix not changing test SNRs.
- Rectify sub-pixel (row77): re-verified this audit via Otsu change
  (finder coordinates unchanged on sim1).
- "JPEG-free grey tier" (row61): survived every transport in gauntlet v4
  (0.215–0.237 flat) and 3-generation re-encode (row87).
