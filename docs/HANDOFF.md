# HANDOFF — Zephyr current state (synced through row187, 2026-12-11)

You are taking over **WuBuZephyr**: a C11 audio↔image codec. Audio is encoded
as spectrogram tiles (exact STFT map, Griffin-Lim decode) inside GAAD poster
canvases, with many redundant recovery layers so the same audio survives
phones, printers, chat-app recompression (JPEG/WebP/JXL/AVIF), and simulated
phone photos (`rectify`: QR-finder homography + recovery ladder). Fidelity
tiers range from exact per-tile files (waveform-exact) through GF(256) parity
repair to JPEG-survivable grey spectral posters. Full measured record:
`docs/CATALOG.md` (rows 1–187, every claim has a measurement).

## Repo / build / test (verified commands)

- Repo: `github.com/waefrebeorn/WuBuZephyr`, branch `main`.
- Build: `gcc -O2 -std=c11 -Wall -Wextra -o zephyr c11/zephyr.c c11/zephyr_png.c c11/zephyr_main.c -lm -I c11`
  (or `make` in `c11/`). No dependencies beyond libm.
- Self-test: `./zephyr test` → `test PASS` (SNR table changed deliberately at row126 ladder default fft2048->1024: v2@512 21.44->19.49 (GL8 default row148, logspec halves), @1024 24.05; legacy PNG byte-parity for fixed params is the hard gate; PNG writer now DEFLATE (pixel-identical, row148)
  legacy tile byte-parity is a hard gate).
- Rectify regression suite: `sh tools/rectify_suite.sh ./zephyr`
  → `SUITE checks=N fails=0` required before keeping any rectify change.
  Assets generate deterministically into `${SUITE_ASSETS:-.../suite}` on
  first run (`tools/suite_assets.py`); scenario sims add via
  `tools/scenarios.py <assets_dir>`.
- Sidecar audit: `python3 tools/audit_sidecar.py <poster.png.shapes.json>`
  (needs numpy+soundfile on PYTHONPATH if not installed).
- Quality measure: `python3 tools/measure.py ref.wav cand.wav`
  (logspec error; lower better; NEVER use numeric metrics alone to judge
  a frame — look at it).

## Architecture map

- `c11/zephyr.c` — STFT/ISTFT exact map, Griffin-Lim polish (env knobs
  `ZY_GL_TOL/BETA/FAST/COARSE/DEBUG`; FGLA + coarse-GL measured NEGATIVE,
  keep env-off), furniture (warmth strip, onset spikes, calibration),
  gates (thermal32/grey64/jsafe16/readable1024/cividis2048/hilbert-fold4096/
  oklab8192), header v4 (exact sample-rate table; `zy_hdr_bw` by restier).
- `c11/zephyr_main.c` — CLI: `encode/decode` (single tile), `gaad-shapes`
  (posters: cascade/Hilbert/`--hilbert N`/`--mixed-res`/`--octave`/
  `--print-margin`/`--parity K`/`--ref-margin`), `gaad-decode` (composite
  + exact fallback + score-triggered hi-res fallback + GF auto-repair +
  alignment + silence-fill), `gaad-repair`, `rectify` (photo recovery
  ladder), `atmos-encode/decode`, `quat-encode/decode`, `quat-vision`.
- `c11/zephyr_png.c` — own PNG writer/reader. **Write paths are fclose-
  checked (row110): never bypass `zephyr_png_write_gen`/`zy_close_write`.**
- `docs/CATALOG.md` rows 1–187 are the ground truth. `docs/STRATEGIES.md`
  tiers, `docs/IMAGE_COMPRESSION.md` gauntlet, `docs/AUDIT_25.md`,
  `docs/SELF_IMPROVEMENT_25.md` process record. README “Current state”
  section is kept in sync.

## Recovery ladders (current state)

Erasure (tiles): exact file → GF parity any-m≤K byte-identical
(`--parity K`, K≤32, P0=XOR) → hi-res octave companion (score-triggered)
→ composite spectral decode → per-tile alignment → silence-fill.
Finder (photos): 4 corners → 3 (parallelogram + template-correlation
refine, row114) → 2 adjacent/diagonal hypotheses (+handedness) → mid-edge
LSQ + mid-agreement audit → pair cascade → convex-hull rescue →
snap-verify all corners → threshold retries → local-normalization retry
(row116, settled-corner template-corr trigger) → orientation cue
(warmth greenness) + aspect-axis rotation norm.

## Known limits (tracked, do not rediscover)

- Arbitrary-angle whole-photo rotation (30/45/60/120°) fails loud by
  design envelope (rows147-148: hull rescue adopts wrong quad, audit
  abstains; double-resampled rotations destroyed even when un-rotated
  exactly). Exact 90/270 work via label normalization. Loud fail is correct.
- Rolling shutter: warp-plane correction shipped (row182, median-profile
  estimator) -- corrects grid-class warps; safety-abstains on golden
  warps (row183 envelope). Photo-plane shear >=17px breaks finder stage.
- Composite decode recovers spectral envelope, not waveform phase.
  JPEG 4:2:0 kills phasor/thermal-alpha; grey gate is the JPEG tier
  (row168: jsafe/g64 invariant Q40-95; YCbCr best waveform compromise).
- Fractal mini OFF by default (row178: measured harmful to composite
  decode 4.261 vs 1.292; ZY_GAAD_MINI=1 aesthetic only).
- Golden layout caps ~35s@res512 (row156 hard COLA caps, loud fail);
  hilbert/grid for long audio (300s verified row157/179).
- Quat posters are digital-native (row167): photo recovery needs a
  margin/schema bridge, deferred. Mono gaad posters = photo path.
- Wrong-sidecar rectify warps to sidecar canvas (documented row112);
  BCH format block (row119, plausibility-gated row181) now flags it
  on warped photos.
- Upfront local-normalization and Otsu both regressed benign sims; only
  failure-triggered retries are safe. Pattern: **every rectify change must
  pass the full suite**; generated sims repeatedly exposed gaps that
  hand-made sims masked (rows106/107/115).

## Open queue (measured frontier, row187)

1. Native suites: `python suite_tmp/work/run_suite.py <exe>` -> 18/18.
   Upstream `tools/rectify_suite.sh` needs the Linux assets path;
   Windows runner is the working gate.
2. GPU FFT is PRODUCTION default-on (rows160-161: HOST_CACHED fix;
   zy_vk_fft_rows in Wiener path; ZY_NO_GPUFFT=1 / ZY_NOVULKAN=1
   controls; GPU radial row144). Spike success != production success
   (row160 ABI bugs) -- always A/B the binary.
3. Poster guidance (rows172-180, mini-off matrix): golden-time ->
   --mixed-res (photo chain 1.549 best); hilbert -> uniform or mixed
   (equivalent; 300s flat 1.221 / photo 1.692); always --print-margin
   for photo path. Rescue layers: exact tiles (fidelity) -> octave
   companions (leaf occlusion, row175) -> GF parity (file loss,
   bit-exact row176) -> composite (photo survival).
4. Devil's-advocate rows continue: every load-bearing claim gets a
   negative control (wrong sidecar, over-limit damage, destroyed
   strips -- rows109-112/181 pattern). BCH false-accept rate ~3.8% of
   random words (row181) -- never trust a lone decode as an oracle.
5. Deferred, honestly bounded: quat photo bridge (row167),
   arbitrary-angle rotation (rows147-148), RS on golden warps
   (row183), pred-mode redesign (row154, logspec-only + loud warn).

## House rules that bit us (learned the hard way)

- Numbers are not evidence for *visual* claims; look at frames.
- Buffered IO success ≠ durability (fclose checks, row110).
- A green suite run with 0 checks is a false green — the script guards it;
  keep the guard.
- `/tmp` fills silently on small root overlays; keep intermediates on the
  data volume, purge regenerable bulk, preserve inputs.
- C11 only in `c11/`; Python is for test/asset tooling (`tools/`).
- Catalog every measurement as a row; commit+push per row.
