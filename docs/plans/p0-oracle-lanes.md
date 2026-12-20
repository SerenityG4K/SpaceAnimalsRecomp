# P0 Oracle Lanes — correctness measurement infrastructure (T10/T11/T12/T13)

**Status:** v3 implemented + detection-matrix published 2026-12-19 · **Harness:** `work/perf/oracle.py`
(gitignored local tooling, same as `arm.py` — entries `lane-a`, `lane-b`, `lane-c`, `verify-golden`,
`selftest`, `tamper`) · **Golden reference:** `work/perf/golden/probe/` (machine-local, regenerable —
see §re-freezing)

> These lanes decide whether rendering output is *correct* after optimization changes. They exist
> to kill the canonical falsification trap of the performance program: **a config that renders
> black frames fast**. No performance verdict is valid unless the config passes the oracle.

---

## Design v3 — the witness gate

The v2 comparator (fp-keyed perceptual compare over the full capture set, LCS-aligned) was
**vacuous-by-construction in both directions**, demonstrated empirically before the redesign:
mutation runs passed it while rendering garbage, and clean runs could fail it on alignment noise.
Two review rounds (external senior model, transcripts in session history) produced the v3 contract:

1. **The witness owns intermediate-output gating.** A *witness* is a named, stable intermediate
   output: frame 2051 main composite (`rt0`, fmt 56, 3840×2160) — the scene's principal render
   target in heavy gameplay. Measured noise at the witness thresholds: mean ≤ 0.45 /
   worst-cell ≤ 5.45 / hot-fraction 0.0 across clean runs.
2. **Correspondence is evaluate-all, never picking (v3.1).** Every probe capture matching the
   witness selector is content-compared against the golden — there is no substitution surface
   because no candidate is ever chosen over another. Per witness:
   - count 0 → **INVALID** (insufficient coverage — window clipped or capture refused);
   - any candidate definite-fails → **FAIL** — a corrupt write cannot hide behind a clean
     sibling, and the verdict names the failing capture(s);
   - no failures but some candidate uncomparable → **INVALID** (evidence incomplete — never
     erases a definite mismatch);
   - all candidates pass → **PASS** — strictly stronger than count==1: every write proven correct.
   Multiplicity is a *diagnostic*, never a failure: submission-structure variance can tag two
   batches with the same frame number (measured in v3-clean4: s01+s13 both wrote the composite,
   pairwise mean 0.15 — both passed budgets; the earlier count==1 contract false-invalidated
   this clean run and was replaced). Budgets: 16×16 stride-3 cells, mean ≤ 1.0,
   worst-cell ≤ 11.0, hot-fraction = 0.
3. **Lane B owns the final image.** Swapchain before-captures at landmark frames, perceptual-exact
   hybrid compare. Composite-RT comparisons are *diagnostic-only* (they ride the racy LCS
   alignment, which is itself demoted to diagnostics — reported, never gating).
4. **The verdict is three-valued.** FAIL beats INVALID beats PASS, aggregated over the lane's
   gating surfaces. **INVALID is not detection** — it means the oracle cannot say, which blocks
   any pass claim just the same. Exit codes: 0 pass / 2 fail / 3 invalid / 1 harness failure.
5. **The comparator is validated independently of the renderer** — the `tamper` lane corrupts
   frozen capture material offline (below).

## Lane A (T10) — witness-gated deterministic probe

`arm.py` + `canon.ks` (frame-deterministic replay) with `RECOMP_RT_SNAPSHOT=2050+2` (every RT
submission of frames 2050–2051, heavy gameplay), `RECOMP_RENDER_SCALE=100`, swapchain captures
shared with lane B, `--resolution 1080 --duration 100`. The runtime copies every render-target/depth
attachment of each submission in the probe window into readback buffers, written as
uncompressed-zlib PNGs (pure function of pixel content — sha256 ⟺ pixel identity) after the GPU wait.

The gate is the witness (above). The full capture set is still collected and compared
diagnostically (fp-LCS alignment, op-drift pairing, tiered perceptual thresholds from the v2 noise
measurements) — reported in the verdict json, **never gating**: the diagnostic surface is where
window-shift occurrence-count variance lives (measured: 65 vs 126 captured rt events across two
equally-clean runs — inclusion structure varies; the witness count does not).

## Lane B (T11) — standalone final-image gate

Final-image comparison only — the closest available approximation of what the player would see.
**As of v3 the lane-b probe runs WITHOUT `RECOMP_RT_SNAPSHOT`**: the final-image gate must be
verifiable free of the sync-forcing rt readbacks, or a synchronization-class defect could be masked
in exactly the frames inspected (see detection matrix — this is not hypothetical).

- **Swapchain present images** — `RECOMP_SWAPCHAIN_SNAPSHOT_DIR`/`EVERY=1025` read back the actual
  swapchain image at present time. The `*_before.png` capture is the clean final frame pre-overlay.
  GPU-side readback, **not** an OS window screenshot (occluded windows capture black on macOS).
- **Compared landmarks: frames 2050, 3075, 4100.** Frame 1025 is masked *with evidence*: the
  title/early region is macroscopically nondeterministic across clean runs (coarse mean diff 34.3,
  p90 89 — not oracle material), while the heavy-gameplay landmarks measure mean 2.2/0.3.
- Composite-RT keys frozen in `composites.json` — diagnostic-only in v3 (see above).

Same perceptual thresholds as the diagnostic surface. Swapchain readbacks do themselves force some
GPU synchronization — a cheaper one than the full rt-capture storm, but nonzero; the residual
masking risk is registered in blind spots.

## Lane C (T12) — no-snapshot soak

`oracle.py lane-c`: a 180 s canon.ks run with **zero capture instrumentation**. Invariants:
crash-free completion, soak length within 8 s of nominal, zero sync-timeout spam
(`GPU not responding` / `stuck wait ended`), zero device loss, zero delivery stalls,
scene-match `accept`, row `ok`. Lane C watches coarse health only — no pixels.

## Comparator validation — the `tamper` lane (v3, PASSED 3/3)

The comparator is proven non-vacuous *offline*, independently of any renderer run, by corrupting
frozen capture material and demanding the right verdict class:

| Test | Corruption | Required | Measured |
|---|---|---|---|
| T1 | witness pixels inverted in a copy of valid probe material | **FAIL** (content) | FAIL — worst-cell 39.2 > 11.0, hot-frac 0.014 > 0 |
| T2 | witness file removed | **INVALID** (coverage) | INVALID |
| T3 | corrupted witness + clean same-fingerprint decoy side by side, both build orders | **FAIL**, corrupt capture named, order-independent | FAIL — `named=True decoy-pass=True` in both orders |

`python3 oracle.py tamper` exits nonzero if any row regresses. `selftest` covers the perceptual
metrics, alignment, and threshold machinery (8/8).

## Detection matrix (T13) — measured 2026-12-19/20, v3.1 evaluate-all gate

Deliberate-defect injections are env-gated in `vk_render.cpp` (never enabled outside mutation arms;
each logs its firings to console.txt as `MUTATION <kind>: N`). Each matrix row is one full probe
run of the same binary + golden. **Fired means the hook fired; reach to a sampled output is only
claimed where independently observed.**

| Run | Injected defect | Fired (console evidence) | Witness | Lane B | Gate | Detection |
|---|---|---|---|---|---|---|
| v3-clean1 | — | — | pass (mean 0.26, worst 3.8) | pass | **PASS** | — |
| v3-clean2 | — | — | pass (mean 0.28, worst 3.7) | pass | **PASS** | — |
| v3-clean3 | — | — | pass (mean 0.15, worst 3.0) | pass | **PASS** | — |
| v3-clean4 | — | — | pass — multiplicity 2 (s01+s13 both pass budgets, mean 0.37/0.32; evaluate-all v3.1) | pass | **PASS** | — |
| v3-clean5 | — | — | pass (fresh in-run under evaluate-all v3.1) | pass | **PASS** | — |
| v3-mut-prefill | `MVK_CONFIG_PREFILL_METAL_COMMAND_BUFFERS=1` — MoltenVK prefills/replays command buffers | n/a (MVK-level) | **FAIL** mean 90.97, worst 128.0, hot 0.90, brightness 91→0 — both duplicated candidates fail (composite black) | **FAIL** brightness ratio 0.00, hist delta 0.777 | **FAIL** | **detected** — catastrophic corruption, end-to-end positive control |
| v3-mut-wrong-copy | every 17th `upload_packaged` row-truncated by ⅓ (block-aligned, VUID-valid) | ≥1, <50 uploads truncated (rate 17; log line at 13.8 s) | pass | pass | PASS | **not detected — fired; reach unproven; no gating detection in this run** |
| v3-mut-stale-desc | every 373rd `tex_write` dropped (accounting believes binding made; slot keeps previous view) | ≥1, <50 writes dropped (rate 373; log at 27.3 s) | pass | pass | PASS | **not detected — fired; reach unproven; no gating detection in this run** |
| v3-mut-no-barrier | every 11th `end_render` pipeline barrier omitted | **15,500+ barriers dropped** across the run (rate 11) | pass (mean 0.2, worst 2.9) | pass | PASS | **not detected — fired massively; reach unproven; no gating detection** |

Lane C mutation rows: **NOT RUN** — the soak carries no pixel surface; its invariants are
health-level.

Standalone lane-B verification (v3-laneb-solo, clean): probe run with **zero rt instrumentation**
(0 rt captures by design), swapchain landmarks 2050/3075/4100 compared → gate **PASS** on lane-b
alone. The final-image gate is thus verified free of the rt-capture sync storm.

Reading the matrix honestly:

- **What the oracle is proven to catch:** catastrophic final-image/intermediate corruption
  (black or grossly wrong frames) — witness and lane B both reject, with an enormous separation
  margin (clean mean 0.2–0.3 vs corrupt 91; clean worst-cell ~3.7 vs corrupt 128 saturated).
- **What it is proven NOT to catch today:** rate-based wrong-copy / stale-descriptor injections at
  the probe-tuned rates, and missing-barrier injection even at massive amplitude. For wrong-copy /
  stale-desc the honest reading is *reach unproven*: firings hit arbitrary boot-storm textures and
  deduped writes, mostly invisible in frames 2050–2051 — the injection as implemented does not
  establish that corrupted content ever entered a sampled output. For no-barrier there is a second,
  structural suspect: **the capture machinery itself forces GPU synchronization**, potentially
  masking exactly the sync class under test — and Metal's strong implicit ordering may make the
  defect genuinely invisible at this cadence. These are published blind spots, not oracle failures:
  the matrix is the acceptance deliverable of T13, and it is explicit.
- A *proven miss* (independently observed corruption in a sampled output that the gate passed)
  does not exist in this matrix — because reach was never independently established for the
  subtle classes. Establishing it is the follow-up below.

## How to run

```sh
cd work/perf
python3 oracle.py lane-a --capture-golden   # ONE TIME per machine/config: freeze golden
python3 oracle.py verify-golden             # integrity-check the frozen golden (hashes)
python3 oracle.py selftest                  # comparator/metric fixtures — must print 8/8
python3 oracle.py tamper                    # offline comparator validation — must print PASSED
python3 oracle.py lane-a                    # witness-gated probe; exit 0 pass / 2 fail / 3 invalid / 1 harness
python3 oracle.py lane-b                    # standalone final-image probe (no rt instrumentation)
python3 oracle.py lane-a --mutation prefill # catastrophic positive control — MUST exit 2
python3 oracle.py lane-c                    # 180 s no-instrumentation soak
```

Every invocation writes `<rundir>/oracle-verdict.json` with per-key detail, including for harness
failures and invalids — the aggregate verdict is persisted for every outcome. Passing runs discard
bulky capture PNGs (verdict + hashes are the durable evidence); failing/invalid runs keep them.
Runs are serial — arm.py refuses contaminated measurement.

## Re-freezing the golden

Goldens are valid for this machine + driver + config triple only. After a driver update, GPU
change, or deliberate rendering change that becomes the new reference: re-run
`python3 oracle.py lane-a --capture-golden` and re-validate (selftest + tamper + 2 clean passes +
prefill control). The freeze refuses vacuous material — including a witness count ≠ 1 in the
golden itself. `verify-golden` re-hashes every payload against its manifest.

## Known blind spots (honest residual register)

1. **Subtle-correction sensitivity is unproven.** The positive control (prefill) is catastrophic.
   Detection of a *localized* regression — one wrong texture, one dropped cascade, one stale
   binding — is neither proven nor disproven: the rate-based injections never established reach.
   Closing this is the follow-up program below.
2. **Synchronization-class masking by construction.** Lane A's rt-capture storm forces GPU
   synchronization a real frame doesn't have; the no-barrier row (15,500 dropped barriers, clean
   pass) is consistent with masking, though Metal's implicit ordering confounds the read. Lane B
   now verifies the final image without the rt storm but its own swapchain readbacks still force
   cheaper sync points. Lane C (zero instrumentation) is the counterweight but watches no pixels.
3. **Witness coverage is one pass in one scene.** The witness contract covers the frame-2051 main
   composite of one mission segment. Regressions confined to other passes/scenes pass. The dedup
   refinement trusts sha256 for correspondence — a *missing* true write masked by a lone
   same-selector capture is a coverage limitation, not a detection event.
4. **Small-region blindness.** Corruption confined to ≤ 1 coarse cell of 16×16 stride-3 in the
   witness passes (measured: a 64×64 block inversion scores worst-cell 15.7 — detected; smaller or
   dimmer corruptions sink under the noise-aware budgets). Documented, not hidden.
5. **Depth comparison is weakened by construction** (min-max-stretch normalization amplifies
   moving-edge noise without bound) — diagnostic tier only; small depth attachments presence-only.
6. **Half-resolution rt captures** — lane A sees RTs at half scale; sub-2-pixel differences are
   invisible there. The swapchain landmarks are full-resolution but cover only the final composite.
7. **Same-machine goldens** — driver/GPU/config changes legitimately shift bits; re-freeze per
   the procedure above. The frozen manifest records provenance (git head, binary hash).
8. **No frame-exactness proof outside the probe window** — the oracle validates the frames it
   inspects; the scene-matcher (T8) covers the rest of the run statistically.

## Follow-up register — dependency-targeted mutation program (deferred, spec'd)

The rate-based injections are vacuous *as a sensitivity proof* because they fire at arbitrary
dependencies. The replacement program, scoped for the next correctness milestone:

1. **Pick a named visible dependency** — e.g. a specific scene texture the frame-2051 composite
   verifiably samples (discoverable by logging texture keys bound during the composite pass in a
   reconnaissance run), or the composite pass's own output barrier.
2. **Single-fire, in-window injection** — corrupt/stall exactly that dependency, once, inside the
   probe window; log proof-of-reach (the dependency's identity + the pass that consumes it).
3. **Paired-run design** — mutated and unmutated runs of the *same build*, same golden; the
   detection claim is the pairwise difference, not an absolute threshold.
4. **One class at a time** — wrong-copy first (most tractable: corruption is content-bearing),
   then stale-descriptor, then missing-barrier (expected hardest — may be genuinely invisible on
   Metal; a negative result there is publishable knowledge, not failure).
5. Owner decision deferred: whether mutation hooks stay env-gated in dev builds (current) or move
   behind compile-time flags in a test branch — see the P0 closure report.
