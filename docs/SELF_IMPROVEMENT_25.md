# SELF_IMPROVEMENT_25 — recursive failure review (2026-12-11)

Process: mine past sessions for failures, extract the MECHANISM that would
have prevented each class, apply it (code/script/checklist), repeat 25×.
Items marked with a tool path are enforced by that artifact now; others are
standing rules recorded in the audio-image-codec skill.

| # | Failure (evidence) | Mechanism fix |
|---|---|---|
| 1 | Inline measure snippets crashed after expensive decodes: mono `ref[:,0]` IndexError ×3, format TypeError, SameFileError | `tools/measure.py` canonical, ndim-safe; smoke-test any new snippet before a bg chain |
| 2 | `PYTHONPATH=.../pylips` typo ×2, measurements lost | tools insert pylibs into sys.path themselves; no hand-typed env in chains |
| 3 | `/usr/bin/time` absent → whole GL sweep lost, stats `-nan` | `command -v` every external tool pre-flight; portable `date +%s` timing |
| 4 | RC124 timeouts ×5 (GL64 decodes 900–1500s) | cost-probe first (GL0 timing); timeout = measured×3; tol defaults |
| 5 | Patch anchor AssertionErrors ×3 | read exact lines before patching; small hunks; build+test after EACH patch |
| 6 | Wrong-function patch (`poster_h undeclared`) | context read is mandatory, not pattern-grep patching |
| 7 | Segfaults found late (WebP ASan, gaad list-end, poster RC139) | ASan/UBSan sweep in the loop (`make asan`); crash = root-cause before moving on |
| 8 | print_poster overwritten → weeks of wrong diagnosis (0.370 ghost) | never reuse output names across experiments; provenance (bin/date) in catalog rows |
| 9 | Sidecar `cp` forgotten ×5 before gaad-decode | rectify auto-copies sidecar (bin57) |
| 10 | Stale binary (gauntlet ran bin3; "cur==bin47?" unverified) | `zephyr version` build stamp; cp-to-cur in the same command as build |
| 11 | Parallel bg jobs on ~1-core box throttled each other | serialize heavy CPU jobs (queue, don't fan out) |
| 12 | Foreground sleep-poll yielded mid-command to bg | commands sized <550s foreground or explicit bg+notify; poll via tools, never sleep |
| 13 | PIL perspective coeff direction reversed; wasted run | synthetic round-trip test for geometry helpers before sims |
| 14 | Rectify CLI picked output PNG as sidecar | typed arg preference (*.json) + permutation tests in suite |
| 15 | strstr JSON parsing fragility (peaks spacing, sr) | tolerant parsers now; tEXt-embedded sidecar long-term |
| 16 | Flagship v3 "done" then found all-res256 | `tools/audit_sidecar.py` gate (res dist/dursum/slivers/overlaps/peaks) before commit |
| 17 | Otsu rectify regression shipped past one sim | `tools/rectify_suite.sh`: all 4 sims, exact finder coords, exit-code gate |
| 18 | v4 sr-index written into v3 tiles by repair (1.8M≠4.8M frames) | format-change checklist: grep ALL sites touching a header field (write/read/repair/expect) |
| 19 | Alignment blamed for an artifact substitution | same-day A/B with old binary before theorizing; suspect provenance first |
| 20 | Metrics quoted as frame-quality evidence (user ban) | vision_analyze required for readability claims; metrics only for transport/decay deltas |
| 21 | README catalog range stale by 18 rows | README range updated in the same commit as the catalog row (checklist) |
| 22 | Disk fills (/tmp y4m dumps, posters 787M) | pre-flight df on long jobs; purge regenerables after cataloging |
| 23 | Context loss → UNVERIFIED pile across compactions | docs-as-state: CATALOG/AUDIT/STRATEGIES updated per commit |
| 24 | sleep-290 polling ×6 wasted turns | one bg chain with internal sequencing + wait/log tools |
| 25 | Measure snippets retyped ~20× with drift | tools/ canonical scripts; inline `-c` banned for anything used twice |

## Meta-lesson

Every expensive failure this session was a *verification-order* failure:
the expensive step ran before the cheap check (measurement script untested,
binary stale, artifact wrong, patch uncompiled, cost unprobed). The fixes
above all move a cheap check to before the expensive step. That ordering —
probe, then spend — is the single rule behind 18 of the 25.
