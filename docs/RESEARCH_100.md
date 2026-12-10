# WuBuZephyr — Research 100: Kevin-Bacon lilypad traversal

Graph walk: DADASPEC / Zephyr-HD (base) → colormaps, multi-res transforms,
shapes/curves, quaternions, psychoacoustic identity, redundancy/fiducials,
VLM readability, art. Each item: finding → Zephyr implication + source.
Priorities: **B**uild (next implementations) / **C**atalog (designed, deferred in
`docs/CATALOG.md`) / **W**atch (monitor). Lines: dB values are measured
where stated; the rest are research-grounded designs, not claims.

## A. Color identity & contrasts (1–15)

1. Perceptual-uniform sequential maps (viridis/plasma/magma/inferno/cividis)
   beat jet: equal dB steps = equal color steps, no false banding. → Zephyr
   thermal mode uses plasma ramp. [B] —
   https://github.com/alexex1993/SimpleSpectr (9 maps, Oklab interpolation)
2. Turbo: rainbow w/ jet's lightness profile but banding smoothed; reveals
   max detail, not perceptually uniform — equal color steps ≠ equal dB. →
   fine-detail contrast tier, NOT archival magnitude. [C]
   https://www.research.google/blog/turbo-an-improved-rainbow-colormap-for-visualization/
3. Cividis optimized for red-green CVD: near-identical readout with/without
   CVD, linear brightness. → colorblind-safe poster tier. [C]
   https://arxiv.org/pdf/1712.01662
4. Crameri batlow/roma/vik: perceptually uniform, CVD-safe, better than
   viridis on some checks (ΔE at 7 steps ≥15.5 under protan/deutan). [W]
   https://www.labcanvas.com/tools/colormap-picker
5. Oklab interpolation when resampling maps keeps perceptual spacing.
   → any future LUT build interpolates in Oklab, not sRGB. [B]
   https://www.labcanvas.com/tools/palettes
6. Diverging maps flood at white zero (most diffs ≈0) — `diffdark` custom:
   dark midpoint so nothing recedes, changes glow. → residual/error tiles
   should use dark-midpoint diverging map, never white-zero. [C]
   https://github.com/Stavion-Colquitt/spectrogram_reader
7. Per-band gamma + frequency emphasis boost (SpectroViewer): faint bands
   lifted without touching ramp. → Zephyr basin-norm is the lossless form. [built]
   https://github.com/kerojohan/SpectroViewer
8. Spectral contrast (peaks/valleys per octave band) as visual channel —
   texture/warmth identity. → sidebar candidate. [C] PerceptoMap (below).
9. Greyscale-order preservation: viridis/cividis lightness monotonic →
   magnitude readable in B/W print + mono downscales. [C]
   https://www.labcanvas.com/tools/palettes
10. DADASPEC hue trick (per-band self-normalized RGB energy) ≠ colormap:
    hue carries *balance*, brightness carries level. → Zephyr chroma strip
    sibling; thermal mode is the complementary pure-level identity. [built]
    https://github.com/dada-bots/dadaspec
11. Chiroptera map tuned for bat calls — proof domain-tuned ramps win. →
    Atmos/spatial and transient tiers may want own ramps. [W]
    https://github.com/kerojohan/SpectroViewer
12. Colormap must match legend (SimpleSpectr derives all colors from active
    map). → Zephyr header/sidebar colors must derive from same ramp. [C]
13. MeasureLab: turbo for fine level differences, viridis family for review.
    → two-audience rule: reviewers get cividis, detail hunters turbo. [C]
    https://github.com/youtube-at-vach/MeasureLab/blob/main/docs/widgets/spectrogram.en.md
14. Plasma's purple→yellow fails teal/green hues (our vision saw teal band
    anomaly) — hue anomalies = data anomalies flag for vision models. [W]
15. 16-bit LUT inverse quantization costs ~10 dB vs phasor channels
    (thermal16 measured 12.23 vs base 12.24 @512 song4 — actually parity
    here because complex-resize dominates; LUT step 1/256 of 140 dB ≈
    0.55 dB steps). Re-measure per config. [B]

## B. Resolutions & abstractions — many spectrograms fused (16–35)

16. CQT: log-freq, constant-Q, pitch-shift-invariant harmonics; fewer bins
    over 10 octaves (~84 vs 1025). → bass resolution tier. [C]
    https://librosa.org/doc/latest/auto_tutorials/01-intro/04-harmony.html
17. CQT mirrors auditory system: fine freq resolution low, fine time high.
    [C] https://en.wikipedia.org/wiki/Constant-Q_transform
18. CQT weakness: low-freq temporal smearing (window > note). → never sole
    layer; pair with STFT transient layer. [C]
    https://imt.hal.science/hal-00782297/document
19. MR-CQTdiff: octave-by-octave multi-res CQTs (b=8/16/32 bins/oct over
    43 Hz–22 kHz), frames halve per lower octave. → Zephyr multi-res poster
    blueprint: one tile per octave band-group. [B]
    https://arxiv.org/html/2509.16603v1
20. Invertible real-time CQT framework (NSGT): exact inverse exists.
    → CQT tile decode is feasible, not display-only. [C]
    https://arxiv.org/html/1210.0084
21. Spectral fusion wins: STFT+CQT fusion > either alone (DCASE scene task).
    → redundant overlapping storage doctrine, measured elsewhere. [C]
    https://dcase.community/documents/challenge2017/technical_reports/DCASE2017_Xing_158.pdf
22. Multi-window fusion (5 windows + wavelet MFCC fused): diverse windows
    carry complementary info. → window as pack variety axis. [W]
    https://journals.plos.org/plosone/article?id=10.1371/journal.pone.0362763
23. Multi-res encoders (8/16/32 ms windows layer-wise): stationary freq info
    fuses best at encoder, not loss. → Zephyr: fuse in ENCODE planes. [C]
    https://arxiv.org/html/2303.14593v1
24. CWT scalogram tiles TF plane variable-size: wide-time low-freq,
    narrow-time high-freq; transient detection strength. [C]
    https://es.mathworks.com/help/signal/ug/time-frequency-gallery.html
25. Scalogram sparsity: crackles=short blobs, wheezes=long bands — shape
    grammar distinguishes sound classes at a glance. → transient tier. [C]
    https://www.nature.com/articles/s41598-026-76165-w_reference.pdf
26. Gabor wavelet combos: weighted sum of resolution ratios localizes BOTH
    impulses (time) and sinusoids (freq) better. → "superposition tile". [W]
    http://www.diva-portal.org/smash/get/diva2:417358/fulltext01
27. Chroma from CQT: pitch-class energy, octave-folded — harmony identity.
    Zephyr chroma strip is the cheap version. [built-variant]
    https://librosa.org/doc/latest/auto_tutorials/01-intro/04-harmony.html
28. Mel filterbank enorm (Slaney 2/(f_hi−f_lo)) area-normalized — DADASPEC
    choice; equal-area bands = equal weight per band. [built via basins]
    https://github.com/dada-bots/dadaspec
29. Octave-band decomposition (3 biquads) + per-band onset (SuperFlux):
    bands analyzed independently, merged weighted. → band onset ticks. [C]
    https://github.com/fabriziosalmi/open-bpm/blob/main/OpenBPM.md
30. Persistence spectrogram (pspectrum): long-term max-hold layer. →
    "all-time loudest" redundancy row. [C] MathWorks gallery (24).
31. Blank-region cropping (BRCW): effective-area fraction ↑ classification.
    → Zephyr gated floor is the codec-side version. [C] (25).
32. Different frame lengths per octave halving redundancy (CQT-Diff+ trick):
    → poster tiles per octave group, durations halve downward. [B] (19).
33. Wavelet/multiresolution analyzer views (MATLAB): multilevel + adaptive
    decompositions as sibling panels. [W] (24).
34. Equal-tempered alignment: CQT bins ON notes → harmonic templates shift-
    invariant; VLMs/CNNs exploit translation equivariance. → note-grid rows. [C]
    https://imt.hal.science/hal-00782297/document
35. resolution ladder doctrine: 512 (summary) / 1024 (detail) / 2048+ (archive)
    already measured in Zephyr bench; CQT adds a *shape* axis to the ladder. [built]

## C. Shapes, curves & math alignments (36–55)

36. Hilbert-curve audio images: bijective 1D→2D, locality preserved, NO
    compression loss, CNN-friendly neighborhoods. → time-fold tile family. [B]
    https://arxiv.org/html/2201.02805v1
37. Hilbert vs Z vs Gray vs H curves: Hilbert best locality on several
    metrics. → Hilbert default fold. [C] (36).
38. Hilbert sonification (solar data): image↔sound via curve traversal —
    reverse direction proven artistic + analytic. → Zephyr poster walk order. [C]
    https://pubs.aip.org/aapt/ajp/article-abstract/89/10/943/859760
39. Hilbert Lab: 65k pixels visited once; spatial relations survive flattening
    better than row-scan. → poster tile ordering candidate. [W]
    https://github.com/Ravi0529/hilbert-curve
40. SFC implementation (sfc-audio): mfcc|sfc switchable front-end. [W]
    https://github.com/amari97/sfc-audio
41. GAAD spiral poster (Zephyr, built): φ-strip macro shapes + local cells;
    vision confirms macro spiral, interiors local-grid. [built]
42. Golden angle 137.508° phyllotaxis: each point fills largest gap; Fibonacci
    arm counts appear. → golden-angle sample ordering for sparse markers. [C]
    https://graph-paper.io/showcase/en/sunflower
43. Fibonacci lattice: equal area per turn, optimal packing/integration
    (MRI use). → sphere/spatial-audio sampling lattice candidate. [W]
    https://arxiv.org/pdf/0912.4540v1
44. Inhibition-grown phyllotaxis: golden angle EMERGES from local inhibition —
    generative art primitive. → procedural poster ornament that also encodes
    onset density by growth rate. [W]
    https://www.emergentmind.com/visualizations/phyllotaxis
45. Fibonacci spiral generator: 13 render modes off one point distribution —
    "one math, many identities" poster engine pattern. [C]
    https://github.com/lukaszlysakowski/fibonacci-spiral-generator
46. Circle inversion of golden spiral = golden spiral (Bridges 2026):
    shape survives inversion — robust under flips/crops. → sync ornament. [W]
    https://archive.bridgesmathart.org/2026/bridges2026-101.pdf
47. Spiral (CQT-wrapped) lens: one rotation = one octave; same note all
    octaves aligns radially — harmonics obvious. → spiral poster tier. [C]
    https://www.audiopluginsforfree.com/telescope-free-audio-analyzer-ovni-audio/
48. Polar stereo sample: stereo radially vs Cartesian scope. → L/R identity
    in polar tiles for spatial (Atmos) posters. [C] (47).
49. Harmonic sieve spiral: wrap spectrum at inter-harmonic distance →
    harmonics of one fundamental line up on a spoke. → fundamental spokes. [C]
    http://www.musanim.com/alex/as_0018.html
50. Log-spiral pitch: linear freq on log spiral = equal harmonic spacing,
    octave spokes at 3 o'clock etc. [C] (49).
51. Shepard helix: pitch = chroma angle + tone-height spoke (J=2c+h).
    → pitch-class hue + octave brightness decomposition. [C]
    https://www.isca-archive.org/maveba_1999/wakefield99_maveba.pdf
52. Chromagram s(t,c): energy over chroma×time, octave-invariant voice
    attributes pop. [C] (51).
53. Circular rhythm plot: polar (r, θ=onset-in-beat); 16th delay = 90°
    rotation — tempo errors become geometry. → rhythm identity ring. [C]
    https://mtosmt.org/issues/mto.07.13.3/mto.07.13.3.benadon.php
54. Piano-roll axes (time×pitch) persist across notation/MIDI/spectrogram —
    VLMs trained on it; Zephyr flip (gate 8) joins that convention. [built]
    (53).
55. Hilbert-order poster walk vs GAAD walk: both order tiles; Hilbert keeps
    temporal neighbors spatially near at ANY crop — sync-by-locality. [B]

## D. Quaternions — understood, not lazy (56–70)

56. Pure-quaternion color image Q=iR+jG+kB: color as ONE algebra object,
    internal (color) vs external (spatial) multivariance separated. [C]
    https://hal.science/hal-04199725v1/file/SPM_Quaternions_HAL.pdf
57. QFT depends on arbitrary unit pure μ (μ²=−1): two-sided QFT with
    different axes = different leakage/symmetry — choice is a design axis. [C]
    https://hal.science/hal-00166555/document
58. Quaternionic polar form: magnitude × axis × phase; quat Gerchberg–Saxton
    retrieves RGB from magnitudes in both domains. → mag-only quat tile +
    GS rebuild = jpeg-tier quat recovery. [B] (Springer 2023).
    https://link.springer.com/10.1007/s11760-023-02615-x
59. Q-STFT / Q-CWT for bivariate signals: polarization features accessible
    in TF — stereo enters TF natively, not as two monos. [C]
    https://arxiv.org/html/1609.02463v1
60. Quaternion embedding of complex signal (bivariate analytic signal);
    ridge = embedding up to corrective term. [C] (59).
61. Polarization spectrogram: QFT atoms C_j-valued; geometric phase readable. [C]
    https://hal.science/hal-01655120/document
62. Quaternion PCP audio separation: STFT/ISTFT multiplex L+R𝔧 quat
    spectrogram; interchannel phase preserved (real PCP loses it). →
    our quat pack = storage form of exactly this representation. [built]
    https://arxiv.org/html/1801.03816
63. Binaural features: ILD + sin/cos IPD (no wrap discontinuity) + IC.
    → quat-vision v2 channels: hue from IPD wound correctly. [B]
    https://arxiv.org/pdf/2609.39732
64. Head-tracked quats (normalized unit) sampled 100 Hz = the OTHER quat
    in spatial audio: orientation stream. → Atmos object quat sidecar. [C] (63).
65. Color watermarking in QFT domain: embed in quaternion magnitude/phase —
    robustness via algebra, not spatial hiding. → poster watermark tier. [W]
    https://ieeexplore.ieee.org/document/1199526
66. Bülow–Sommer 2D QFT orthant restriction: grayscale↔quat bijection. [C]
    https://hal.science/hal-04199725v1/file/SPM_Quaternions_HAL.pdf
67. Right-sided QFT (μ=j) standard for bivariate — our L+R𝔧 choice matches
    published audio convention (62). [built]
68. Measured lesson (Zephyr): raw quat direction per-bin ≈ isotropic for
    broadband music; magnitude-weighted smoothing essential (Zephyr complex
    resize principle). Unsmoothed hue = noise identity FALSE. [built]
69. Quat axis retrieval from magnitude-only: phase retrieval in quat domain
    is harder (noncommutative) — GL analog needs care. [W] (58).
70. Ambisonic WXYZ = quat-shaped (1+3): B-format bed tile as ONE RGBA quat
    per bin is algebraically native, not forced. → Atmos Q1 tier. [C]
    (research §4 prior)

## E. Ears: speed, warmth, resolution, granular time (71–85)

71. Brightness ≈ spectral centroid (perceptual ratio scale); shifts in
    spectral maxima perceived as brightness changes. → centroid curve strip. [C]
    https://www.mcgill.ca/mpcl/files/mpcl/mcadams_2019_timbreacoustperceptcogn_ch2.pdf
72. Warmth = low-mid energy enclosure; brilliance/boominess/roughness are
    venue timbre dims. → warmth strip = low-mid share per frame (sidebar). [B]
    https://d-nb.info/1252737122/34
73. Crossmodal: brighter/higher timbre → lighter colors; warm↔red/orange.
    → thermal ramp aligns with timbre language natively. [C]
    https://pmc.ncbi.nlm.nih.gov/articles/PMC11747214/
74. BUT: timbral brightness tracks color-warmth more than timbral warmth
    does — don't naive-map "warm sound = warm color". Measure centroid. [C] (73).
75. Timbre semantics: brightness/sharpness, roughness, fullness ≈ 3
    psychophysical dims. → 3-channel identity sidebar (centroid/flux/tilt). [B] (71).
76. Onset envelope (spectral flux novelty) + tempo autocorr spikes
    (20–300 BPM) — speed made visible. → onset tick row + tempogram strip. [B]
    https://ics.uci.edu/~majumder/vispercep/visualrhythm.pdf
77. Tempogram: tempo energy over time; rhythmic structure = horizontal
    lines at tempo + harmonics. → tempo lane in poster margin. [C] (76).
78. PerceptoMap: rolloff curves R25–R95 overlaid on STFT — cumulative energy
    contours = warmth/speed at a glance. → contour overlay tier. [C]
    https://github.com/hqrrr/PerceptoMap
79. Onset markers (flux peak-pick vertical lines) — granular temporal
    recovery anchors for humans/VLMs. → Zephyr onset ticks (planned). [B] (78).
80. Fourier tempogram w/ tempo line; autocorrelation tempogram phase-robust.
    → two tempo estimators, redundancy. [C] (78).
81. Six-band filterbank onset trains → comb resonators (Scheirer): bands
    hear rhythm independently. → per-basin onset ticks (9 basins!). [C]
    https://www.iro.umontreal.ca/~pift6080/H09/documents/papers/bello_onset_tutorial.pdf
82. Attack transient timing: onset = start of transient, not peak. →
    tick at flux START (leading edge), not centroid. [C] (81).
83. Spectral contrast per octave (78) = peak/valley = texture identity. [C]
84. Tempo is subjective (×2/÷2 octaves legitimate) — show BOTH octave
    candidates in UI/strips, don't collapse. → dual tempo ticks. [C]
    https://ismir2015.uma.edu.es/articles/196_Paper.pdf
85. Granular recovery: transient quantization in Zephyr exact-map is frame-
    placed; onset ticks give VLMs the grid to count. [B]

## F. Redundancy that survives compression/crop (86–95)

86. QR finder patterns (3 corners): orientation before decode; RS ECC
    distributed codewords repair unreadable modules. → corner fiducials
    on every Zephyr poster/tile. [B]
    https://en.wikipedia.org/wiki/QR_code
87. QR levels L/M/Q/H trade capacity for damage tolerance (7→30%). →
    Zephyr redundancy tiers = ECC levels analog. [C] (86).
88. Interleaved RS blocks: sequential damage spread across blocks —
    burst errors survive. → interleave tiles in poster walk. [C]
    https://patents.google.com/patent/US12524638B1/en
89. Erasure-aware RS: mark low-confidence codewords as erasures (cheaper
    than errors). → JPEG tiles: mark DCT-dead blocks erased, RS over rest. [B] (88).
90. Self-rectifying autocorrelation fiducials: deformation recovered from
    texture statistics, no conspicuous landmarks; survives crops QR can't. [W]
    https://openaccess.thecvf.com/content/WACV2026/papers/Bencheikh_Autocorrelation-based_Fiducial_Markers_for_Traceability_WACV_2026_paper.pdf
91. Asymmetric tags + sync sectors: orientation from asymmetry alone;
    30% symbols wrong still detectable (SCC). → Zephyr header is our sync
    sector; add asymmetry corner. [C]
    https://www.cl.cam.ac.uk/~acr31/pubs/rice-tagcoding-talk.pdf
92. HiQ color QR: center-sampling beats edge sampling (interference at
    borders); CMI cancellation −14% failure. → sample block CENTERS after
    JPEG (we do 8×8 block-mean = center-weighted already). [built]
    https://arxiv.org/html/1704.06447v3
93. Localized damage kills decoders despite global-average BER ok —
    per-block confidence, not global. → per-tile confidence in sidecar. [C] (92).
94. Zephyr time-sync ticks (built): 16 height-coded ticks in chroma strip —
    crop/scale recovery without fiducials. Corner fiducials still TODO. [built]
95. Measured: block-averaged magnitude survives JPEG flat (spec 0.73→0.82
    q90→q50) vs phasor collapse — DCT-grid-aligned redundancy works. [built]

## G. VLM readability & art medium (96–100)

96. SpectroBench (2026): frontier VLMs READ audio from spectrograms —
    spoken words 64–76% (10-choice), tones/chords/melodies ~perfect.
    → conventional spectrogram orientation (flip) is load-bearing. [built]
    https://arxiv.org/html/2612.15377v1
97. 2025 baseline: VLMs near chance on speech spectrograms — parametric
    knowledge gap, improving monthly. → teachable modality docs matter. [C]
    https://aclanthology.org/2025.ijcnlp-short.7/
98. Few-shot VLM spectrogram classification beats commercial audio LMs and
    ≈ humans (GPT-4o 59% ESC-10, 73.75% fold-1 vs humans). → examples in
    poster margins HELP: put reference tiles beside payload. [B]
    https://arxiv.org/html/2411.12058v1
99. VLMs DRAW spectrograms better than they read (47–77% ASR recovery on
    drawn phrases): generation-side legibility ≠ reading legibility.
    → draw-friendly = axis-locked, high-contrast, sparse. [C] (96).
100. Art medium: SFC sonification, phyllotaxis generators, hidden-image
     spectrograms — the poster is artwork AND storage; GAAD shapes +
     thermal + quat-vision are the first three gallery pieces. [built]
     (38, 44, 45)

## Build queue distilled (next, in order)

B1. Corner fiducials + asymmetric corner on tiles/posters (86, 91, 94).
B2. Onset tick row: spectral-flux leading-edge ticks per basin (79, 81, 82, 85).
B3. Warmth/centroid sidebar strips from spectral moments (71, 72, 75).
B4. Hilbert-fold tile family (36, 37, 55) — exact decode by curve inverse.
B5. Octave-group multi-res poster (19, 32): durations halve per lower octave.
B6. Quat-vision v2: IPD wound sin/cos hue (63) + GS magnitude rebuild (58).
B7. Few-shot reference margin: known-tone calibration tiles on poster (98).
B8. Oklab LUT rebuild for thermal ramp (5) + cividis poster tier (3).
