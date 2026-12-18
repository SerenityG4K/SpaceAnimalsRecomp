# Phase P0 Spec — Measurement Foundation

**Status:** DRAFT pending owner review · **Effort:** ~1 day · **Blocks:** all perf claims in P1–P4

## Goal

A repeatable, noise-resistant measurement protocol plus the canonical-scene baseline, so every subsequent optimization is judged by the same yardstick. The bistable fast/congested regime makes single runs meaningless; this phase encodes the discipline that defeats it.

## Scope

### In scope
1. **Canonical scene definition.** One heavy-gameplay scene captured by keyscript: the existing `holda.ks` (hold-A + steering) reaches gameplay ~frame 8100. Confirm it exercises a heavy scene (Corneria-class: shadows, volumetric fog, SSAO, bloom chain, hundreds of draws). If the current script's gameplay segment is light, extend/replace the keyscript — the scene MUST have ≥35 passes/frame and ≥500 draws to be canonical.
2. **Comparison protocol (the "P0 protocol").** Frozen in `docs/plans/measurement-protocol.md`:
   - ≥2 independent runs per arm (3 when results disagree), fresh `RECOMP_SAVE_DIR` per run
   - metrics over gameplay window frames 8200–12500: fps, sp33 count, sp25 count, goodwin% (120-frame windows, max interval ≤25 ms)
   - perf-log stats: submission avg/max, commands ms/frame, present ms/frame, GPU wait
   - full-run tail metrics: % frames >20 ms, >33 ms, longest bad stretch
   - caveat register: metrics that go invalid under some configs (e.g. `submission` is enqueue-only when `MVK_CONFIG_SYNCHRONOUS_QUEUE_SUBMITS=0`)
3. **Baseline capture.** The P0 protocol applied to the current build (post-fif3) at default res AND at internal 3440×1440, producing the reference table all later arms compare against.
4. **One Instruments/psign capture** (best-effort): Metal System Trace or `MVK_CONFIG_PERFORMANCE_TRACKING=1` + `MVK_CONFIG_PERFORMANCE_LOGGING_FRAME_COUNT=120` on the canonical scene, splitting CPU time inside `vkQueueSubmit` (command encoding vs descriptor tracking vs residency vs GPU gap). If Instruments proves impractical headless, document why and fall back to in-process timers (`dtm.mark()` instrumentation already exists in `draw_verrouille`).
5. **Harness hardening.** One-command runner script (`work/perf/arm.sh` or python) that: kills leftovers, wipes save dir, launches with the arm's env/config, waits, analyzes, appends a row to `work/perf/results.tsv`. Eliminates hand-launch mistakes.

### Out of scope
- Any optimization itself.
- CI integration (local harness only for now).

## Requirements & acceptance criteria

| # | Requirement | Acceptance |
|---|---|---|
| R1 | Canonical scene validated heavy | perf log of the baseline shows ≥500 draws/frame and ≥35 render-target switches in the gameplay window |
| R2 | Protocol document frozen | `measurement-protocol.md` committed; a fresh reader can reproduce a run + analysis without asking questions |
| R3 | Baseline table | `work/perf/baseline-p0.md` with both resolutions, all metrics, and run-to-run variance visible across repetitions |
| R4 | Submit-time CPU split best-effort | either a Metal System Trace-derived breakdown or documented in-process timer numbers for encode-vs-descriptor-vs-submit components |
| R5 | One-command arm runner | `arm.sh <name> <env overrides>` produces csv+log+analysis row; verified by running one dummy arm end-to-end |

## Interfaces produced for later phases

- `measurement-protocol.md` — the mandatory claim standard (referenced by every P1–P4 acceptance criterion).
- `arm.sh` runner + `results.tsv` — the experiment infrastructure.
- `baseline-p0.md` — the reference numbers.
- Validated canonical keyscript (possibly extended) — reused by every correctness/perf oracle.

## Risks

1. **Scene not actually heavy** — the entire program then measures the wrong thing. Mitigation: R1 hard check first; extend keyscript into a heavier segment if needed (frame-stats inspection).
2. **Instruments impractical headless** — mitigate by falling back to in-process timing (R4 documents whichever happened).
3. **Keyscript nondeterminism** — steering inputs may produce different scenes run-to-run (AI/traffic variance). Mitigation: variance visible in the baseline repetitions; if too large, tighten the scene definition.

## Open questions

*None at spec time — resolved during execution if the canonical scene fails validation.*
