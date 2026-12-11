# HANDOFF — Zephyr work moves to the laptop agent (2026-12-11)

You are taking over **WuBuZephyr**: a C11 audio↔image codec. Audio is encoded
as spectrogram tiles (exact STFT map, Griffin-Lim decode) inside GAAD poster
canvases, with many redundant recovery layers so the same audio survives
phones, printers, chat-app recompression (JPEG/WebP/JXL/AVIF), and simulated
phone photos (`rectify`: QR-finder homography + recovery ladder). Fidelity
tiers range from exact per-tile files (waveform-exact) through GF(256) parity
repair to JPEG-survivable grey spectral posters. Full measured record:
`docs/CATALOG.md` (rows 1–127, every claim has a measurement).

## Repo / build / test (verified commands)

- Repo: `github.com/waefrebeorn/WuBuZephyr`, branch `main`.
- Build: `gcc -O2 -std=c11 -Wall -Wextra -o zephyr c11/zephyr.c c11/zephyr_png.c c11/zephyr_main.c -lm -I c11`
  (or `make` in `c11/`). No dependencies beyond libm.
- Self-test: `./zephyr test` → `test PASS` (SNR table changed deliberately at row126 ladder default fft2048->1024: v2@512 21.44, @1024 24.05; legacy PNG byte-parity for fixed params is the hard gate;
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
- `docs/CATALOG.md` rows 1–127 are the ground truth. `docs/STRATEGIES.md`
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

- ~~hardsim XFAIL~~ FIXED row117: TL corner + all 4 mids glare-destroyed,
  TL quadrant won by a content impostor. The fundamentally-better matcher
  is the perspective-aware Jacobian template audit (per-corner homography
  Jacobian scoring + affine-first multi-site recovery, gated on any settled
  corner <0.6). hardsim + scen_gradient promoted to `check` (suite 13 PASS,
  only scen_motion XFAIL remains).
- ~~scen_motion XFAIL~~ was a generator bug, FIXED row118 (FFT-conv in
  scenarios.py destroyed the poster; shift-average now). True boundary:
  len17 passes exact, len21 fails. Motion sims are pass-level checks.
- QR timing tracks measured NEGATIVE (detection pollution), removed row113.
- Upfront local-normalization and Otsu both regressed benign sims; only
  failure-triggered retries are safe. Pattern: **every rectify change must
  pass the full suite**; generated sims repeatedly exposed gaps that
  hand-made sims masked (rows106/107/115).
- Composite decode recovers spectral envelope, not waveform phase.
  JPEG 4:2:0 kills phasor/thermal-alpha; grey gate is the JPEG tier.
- Wrong-sidecar rectify silently warps to the sidecar canvas (user error,
  documented row112).

## Open queue (suggested order)

1. Promote scen_* suite checks if not yet landed; keep suite green.
2. ~~hardsim + scen_gradient: impostor-corner detection~~ DONE row117:
   per-corner homography-Jacobian template scoring (skew 0.28 -> 0.94,
   kills the false-fire) + affine-first multi-site recovery. Queue
   renumbered by the next agent.
3. ~~Motion-blur scenario at len 9 as a pass-level sim~~ DONE row118
   (generator bug; len9/13/17 all pass exact, boundary at len21).
   Deblur pre-pass: NOT built -- unneeded <=17; scorer prototypes were
   measured on broken files (void). If >=21 recovery is wanted, scorer =
   end-to-end rectify acceptance; C FFT bench 1.77s full-res Wiener.
4. ~~BCH-style format-info block in the margin~~ DONE row119: BCH(63,39)
   t=4, two margin strips, rectify cross-checks canvas/gate/res/depth
   (wrong-sidecar now detectable same-margin; different-margin = unreadable).
   BM decoder had an -O2-hang UB bug (1-based indexing) -- fixed 0-based.
5. ~~Generative-image minting experiment~~ SPEC'D row120 (research only):
   functional-pattern force-integration + module-centre contrast invariant
   (DiffQRCoder/Text2QR/GladCoder). No model run: no local SD/GPU here,
   hosted image APIs barred by standing rules for minted media.
6. Continue the devil's-advocate rows: every load-bearing claim gets a
   negative control (wrong sidecar, 100× canvas, K=32 parity subsets,
   disk-full writes — rows109–112 are the pattern).

## House rules that bit us (learned the hard way)

- Numbers are not evidence for *visual* claims; look at frames.
- Buffered IO success ≠ durability (fclose checks, row110).
- A green suite run with 0 checks is a false green — the script guards it;
  keep the guard.
- `/tmp` fills silently on small root overlays; keep intermediates on the
  data volume, purge regenerable bulk, preserve inputs.
- C11 only in `c11/`; Python is for test/asset tooling (`tools/`).
- Catalog every measurement as a row; commit+push per row.
