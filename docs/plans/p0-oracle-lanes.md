# P0 Oracle Lanes — correctness measurement infrastructure (T10/T11/T12/T13)

**Status:** v4 noise-tolerant redesign implemented 2026-12-20 · calibration corpus in progress
(see §noise-calibration — sections marked ⏳ PENDING are not yet ratified evidence) ·
**Harness:** `work/perf/oracle.py` (machine-local tooling, same as `arm.py` — entries `lane-a`,
`lane-b`, `lane-c`, `verify-golden`, `selftest`, `tamper`, `noise-study`) ·
**Golden reference:** `work/perf/golden/probe/` format-4 (machine-local, regenerable —
see §re-freezing) · **Noise envelope:** `work/perf/golden/noise-table.json`

> These lanes decide whether rendering output is *correct* after optimization changes. They exist
> to kill the canonical falsification trap of the performance program: **a config that renders
> black frames fast**. No performance verdict is valid unless the config passes the oracle.

---

## Design v4 — the noise-tolerant oracle (owner decision 2026-12-20)

The v3 design assumed a noise model that measurement then falsified. The measured truth of the
vdisk+seekfp era (commit `2acf5d6`, pushed) is:

- **Boot and title are quasi-frame-exact** across clean runs — pixel noise there is negligible.
- **Gameplay carries inherent episodic ±1–3-frame burst straddles.** The paired streams
  re-converge after each burst, but inside a burst the same frame index holds different scene
  content, and pixel chaos amplifies the difference. Mean |diff| by segment after the vdisk fix:
  tutorial 1.52, rings 5.66, free-flight 7.91 (was 3.36/14.57/15.54 pre-fix — the fix halved
  divergence but cannot remove it). Quiet gameplay noise floor 1–3, active scenes 5–15,
  transient spikes to 40+.
- The cause is **architectural CPU-work-vs-frame racing** in the recompiled engine: no harness-side
  cadence lock can remove it. The virtual clock (`RECOMP_VIRTUAL_CLOCK_HZ=60`) makes `rt_cntvct` a
  pure function of presented-frame count — input-scripted progression is frame-indexed — but the
  race lives below the clock, in when CPU work lands relative to frame boundaries.
- **Owner decision 2026-12-20:** deep job-system remediation is rejected as a direction. Residual
  noise is accepted as inherent; the oracle must be noise-tolerant — structural signatures plus
  per-segment calibrated pixel budgets plus input-synced stationary-segment gating.

The v4 contract:

1. **The witness owns intermediate-output gating** — unchanged from v3. Two witnesses now:
   the main scene composite (`rt0`, fmt 56, 3840×2160) at frames **6501 and 6502** of the
   frame-indexed canonical script — dual-frame cross-coverage, so a corruption visible in only
   one of two adjacent frames still trips the gate, and each frame's independent straddle noise
   is absorbed by its own envelope.
2. **Correspondence is evaluate-all, never picking** (v3.1, unchanged). Every probe capture
   matching the witness selector is content-compared against the golden. Per witness:
   count 0 → **INVALID**; any candidate definite-fails → **FAIL**; no failures but some
   uncomparable → **INVALID**; all candidates pass → **PASS**. Multiplicity is a diagnostic,
   never a failure.
3. **Gate thresholds are noise-adaptive.** `noise-study` measures the clean-noise envelope per
   key+statistic over a recalibration corpus (N clean probes + the golden, pairwise) and freezes
   it as `golden/noise-table.json` — per-(frame,key) for lane-a rt events, per-landmark for
   swapchain keys, per-witness-id for the witness lane. Every gate threshold is
   `max(base, envelope × NOISE_MARGIN)` with `NOISE_MARGIN = 2.0` (owner-ratified). Quiet frames
   keep tight gates; active frames stop false-failing on inherent noise. **The honest cost:
   detection sensitivity in active scenes is reduced by exactly the width of the noise envelope —
   this is registered in blind spots, not hidden.**
4. **Lane B owns the final image** — unchanged primacy. Swapchain before-captures at landmark
   frames (every 1025 frames; the 220 s probe reaches ~frame 16400 → 16 landmarks), perceptual
   compare with the same envelope-widening. Composite-RT comparisons and the fp-LCS alignment are
   diagnostic-only, never gating.
5. **The verdict is three-valued** — FAIL beats INVALID beats PASS. INVALID blocks any pass claim
   without counting as detection. Exit codes: 0 pass / 2 fail / 3 invalid / 1 harness failure.
6. **The comparator is validated independently of the renderer** — the `tamper` lane corrupts
   frozen capture material offline (below), and `selftest` covers alignment/metric fixtures (8/8).

## Lane A (T10) — witness-gated deterministic probe

`arm.py` + `canon-frame.ks` (frame-indexed replay — input state is a pure function of the
presentation frame, `input.cpp:736-746`) with `RECOMP_RT_SNAPSHOT=6500+4` (every RT submission of
frames 6500–6503 — rich rings/dialogue gameplay in the post-vdisk timeline: HUD on ~4600,
dialogue/rings-rich 6000–8000), `RECOMP_RENDER_SCALE=100`, swapchain captures shared with lane B,
`--resolution 1080 --duration 220` (the probe reaches ~frame 8800–9500 in 140 s at ~65 fps; 220 s
covers the window plus the landmark tail). The runtime copies every render-target/depth attachment
of each submission in the probe window into readback buffers, written as uncompressed-zlib PNGs
(pure function of pixel content) after the GPU wait.

The gate is the witness pair (above). The full capture set is still collected and compared
diagnostically (fp-LCS alignment, op-drift pairing, per-key noise-adaptive thresholds) — reported
in the verdict json, **never gating**: the diagnostic surface is where window-shift
occurrence-count variance lives.

## Lane B (T11) — standalone final-image gate

Final-image comparison only — the closest available approximation of what the player would see.
**The lane-b probe runs WITHOUT `RECOMP_RT_SNAPSHOT`**: the final-image gate must be verifiable
free of the sync-forcing rt readbacks, or a synchronization-class defect could be masked in
exactly the frames inspected.

- **Swapchain present images** — `RECOMP_SWAPCHAIN_SNAPSHOT_DIR`/`EVERY=1025` read back the actual
  presented frames at GPU side (not OS screenshots — occluded windows capture black on macOS).
  Landmark 1025 (title/early region) is masked: measured macroscopically nondeterministic across
  clean runs, not oracle material.
- Swapchain readbacks themselves force some GPU synchronization — cheaper than the rt-capture
  storm, but nonzero; the residual masking risk is registered in blind spots.

## Lane C (T12) — no-snapshot soak

`oracle.py lane-c`: a 180 s canon-frame.ks run with **zero capture instrumentation**. Invariants:
crash-free completion, soak length within 8 s of nominal, zero sync-timeout spam
(`GPU not responding` / `stuck wait ended`), zero device loss, zero delivery stalls,
scene-match `accept`, row `ok`. Lane C watches coarse health only — no pixels.

## Witness off-by-one motion analysis (measured 2026-12-20, golden material)

The dual-frame witness choice carries a measured design tension. Inter-frame motion diff on the
golden composite itself (witness comparator, consecutive window frames):

| Pair | mean | worst-cell | hot-frac |
|---|---|---|---|
| 6500 vs 6501 | 0.39 | 6.91 | 0.000 |
| 6501 vs 6502 | 0.65 | 13.51 | 0.014 |
| 6502 vs 6503 | 0.99 | 21.76 | 0.028 |

Motion **increases** across the window — the witness frames are not in a stationary segment
(dense B-net input 5800–7400 keeps the scene advancing). Implication, honestly faced: a probe
straddling by exactly one frame at the witness measures diffs of this magnitude — far above the
base thresholds (WIT_MEAN 1.0 / WIT_WORST 4.2). Two regimes are possible, and the noise-study
corpus decides which one is real:

- **Straddles rarely reach the witness frames** (streams re-converge before 6500): envelopes stay
  tight, gates stay sensitive, and a rare deep straddle false-fails — visible as such in the
  corpus as outlier pairs, which the margin absorbs only if they recur.
- **Straddles commonly reach the witness**: the envelope widens toward inter-frame magnitudes and
  worst-cell corruption detection at the witness is honestly degraded — the gate then rests on
  mean-wide corruption plus the quiet-segment keys. If the corpus shows this, the witness frames
  must move to a stationary segment (owner-decision "input-synced stationary-segment gating"
  made literal) or the sensitivity loss must be ratified as-is.

**Answer emerging from the corpus's first probes (2026-12-20, v40cal1/2):** the second regime is
real. Both probes fail the base witness gate with worst-cells 25–30 and hot fractions up to 0.097 —
an order of magnitude above the base floors. A frame-alignment experiment on v40cal1 decides the
noise *nature*: probe frame 6501 best-matches golden frame 650**3** (mean 0.56, worst 11.6) rather
than its nominal 6501 (worst 43.7), and probe frame 6503 matches **no** golden frame well (worst
~50 against all of 6500–6503). A clean capture-timing straddle would align every probe frame to
*some* golden frame at near-zero diff; it does not. The simulation itself diverges — object
trajectories in active content amplify sub-frame CPU-race jitter into genuinely different scene
states, and no frame-indexed comparator can close that gap. Consequence: at active-content frames
the achievable gate width is bounded below by scene chaos, and worst-cell sensitivity there is
frames — already ratified as a direction in the owner decision — becomes the load-bearing question
put to the owner.

**Freeze-lottery control (2026-12-20, v40cal1/2):** one escape hatch is closed. If the frozen
golden itself straddled at the witness frames, every golden-vs-probe comparison would be noisy
while probe-vs-probe stayed quiet — a freeze artifact, curable by re-freezing. Measured: at 6501,
probe-vs-probe mean 3.07/worst 25.9 against golden-vs-probe 1.46–2.97/worst 24.7–27.9; 6502 the
same. The probes diverge from *each other* exactly as much as from the golden — no freeze lottery,
A lane-b per-landmark preview on two probes suggested quiet content at landmark 2050 — **falsified
at N=15** (bimodal content modes, not quiet content; see the noise-calibration section). The
preview numbers are kept here as the record of how the small-sample trap reads: 2050 measured
mean 0.03–0.09 / worst 0.7–2.25 across both probes (brightness 52 — real rendered content,
27 passes/frame), while every active-gameplay landmark carries mean 7–37 / worst 40–190.
Frame 2050's rendering is moderately rich (27 passes, 137 desc_writes/frame — enough for dense
stale-desc/no-barrier injection), but texture uploads are
sparse there as everywhere (64 upload frames in the whole 16.7k-frame timeline, clustered at
streaming transitions) — wrong-copy ecology constrains any relocation window choice.

**Noise-study tooling upgrades landed in the same pass:** the lane-b/lane-a measurement loops are
parallelized (order-preserving pool.map over order-independent max-absorption — bit-identical
envelopes, ~1 h serial → minutes), and every comparison's [mean, p90, worst] sample is recorded in
the noise table per key — the corpus distribution, not just its max. `noiseq.py` reads the table
into p50/p90/max per key with golden-vs-probe populations split, the input the
percentile-vs-max-absorb gating decision needs.

## Noise calibration (v4 core procedure) — corpus complete 2026-12-20 (v40cal, N=15)

`python3 recalibrate.py N TAG` runs N sequential lane-a `--keep-captures` probes and finishes with
`noise-study --write-noise-table`. The noise-study:

- validates every rundir (status ok, scene_match accept, no mutation env, provenance consistent
  with the golden — binary sha, resolution, clock pin) — calibrating on contaminated material is
  worse than no calibration;
- measures pairwise clean-vs-clean diffs: golden-vs-probe **and** probe-vs-probe (both directions
  are needed — a probe pair can straddle where neither golden pair does);
- absorbs per-(frame,key) rt-event statistics over LCS-aligned pairs, per-landmark lane-b
  statistics, and per-witness-id witness statistics;
- writes `golden/noise-table.json` with `rt`, `lane_b`, `witness`, `witness_by_id` sections.

**Corpus results (v40cal, N=15, measured 2026-12-20 18:27–18:38).** Envelope widths per key class,
as frozen in `golden/probe/noise-table.json` (384 rt keys, 15 lane-b landmarks, 2 witnesses, n=120
samples per witness):

- **Witness composite-main-6501/6502:** envelope mean 5.78/5.82, worst-cell 57.9/58.5 → gates
  mean ~11.6, worst ~117 after the ×2 margin. noiseq distribution: mean p50 2.7 / p90 5.1,
  worst p50 ~26 / p90 ~50 — **systematic** (p90/max 0.86–0.87), not episodic: noise of this
  magnitude is the norm at these frames, not a rare tail. Worst-cell sensitivity at the witness
  is honestly degraded to large-amplitude corruption only — the owner-ratified trade, now measured.
- **Lane-b per-landmark:** NO quiet active-gameplay content exists at N=15. Landmark means (max
  over 120 comparisons): 12300–16400 15.9–14.5 (the quietest band, worst 88), 10250 37.8,
  6150 18.6, 7175 24.1, 8200 31.1 — every gate wide. noiseq: all landmarks systematic
  (p90/max 0.84–1.00).
- **The 2-probe preview's quiet-2050 claim is FALSIFIED — small-sample luck in a bimodal
  distribution.** At N=15, landmark 2050 measures mean max 53.5 / p90 156.9 / worst 222.5,
  hist-delta 0.59 — macroscopic content divergence. The population split shows why the preview
  misled: golden-vs-probe median mean 0.42 (half the probes match the golden nearly exactly)
  against max 53.3 — the opening-cinematic region falls into (at least) two divergent content
  modes and runs land in one or the other; v40cal1/2 happened to share the golden's mode.
  4100 shows the same bimodality (mean p50 1.10, max 48.3). Consequence for any relocation
  design: quiet content does NOT exist at fixed frame indices in the early timeline — "input-synced
  stationary-segment gating" cannot mean "pick a cinematically-quiet frame index", because the
  content at that index diverges categorically across runs. What relocation could still mean:
  gate on segments the input script FORCES stationary (a held pause menu, a dialog wait), where
  divergence is structurally suppressed by the input itself.
- lane-a rt-event envelopes (diagnostic-only surface): spatial-tier max mean 20.3, worst 167.8 —
  wide-area chaos in active content, as expected; the per-key envelopes still tighten the many
  quiet intermediate keys (HUD/UI targets measure near-zero).
- Margin-violation printout: present on the active keys — expected, the violations are the noise
  the envelopes exist to absorb; they are evidence of calibration need, not of harness failure.

**Validation-probe first pass (2026-12-20, v40mat-valA/B) — the validation probe earned its cost
immediately:** the clean lane-a probe FAILED lane-b on every noisy landmark, and the failure
numbers exposed a load-bearing retrofit gap — the v4 noise-tolerant design measured and froze
per-landmark lane-b envelopes in the noise table but **no gate ever consumed them**: lane-b compared
at base thresholds (mean 2.1 / worst 13.6) against envelopes sitting at mean 37.8 / worst 128.7
(landmark 10250). The witness lane — wired correctly — passed comfortably (mean 0.62–0.9 against
its envelope gate 11.6). Two further first-of-kind gaps surfaced in the same pass, both the direct
consequence of valA/valB being the FIRST lane-b gate evaluations ever run under noise-tolerance:

- **Brightness-ratio noise was never enveloped.** At bimodal cinematic landmarks content diverges
  categorically — 3075 measured ratio 0.01 (valA: probe frame near-black, golden dim) and 0.39
  (valB) against a fixed base band of [0.6, 1.67]. The statistic is noise-dominated there exactly
  like the pixel statistics. Fixed by extending the noise table with per-landmark bright_lo/hi
  sample ranges and the gate with an envelope-derived band (margin outward, multiplicative).
- **The final landmark is harness-marginal.** The 220 s probe ends at frame ~16292 (valA) or 17270
  (valB) while landmark 16400 requires reaching it — corpus n=28/120 samples shows most runs never
  do. Duration is provenance-fenced, so the gate learned the artifact-aware rule instead: a
  landmark beyond `frames_captured` is reported *unreached* (harness boundary, not evidence), a
  landmark missing below it stays coverage-invalid.

Fix verification was offline against the kept captures (no probe burned): re-evaluated under the
wired env5 gates, valA passes 13/14 compared landmarks and valB 14/15, the sole remainder being
the 3075 brightness class the regenerated table then covers. `tamper` consequence: B1 channel-rotate
migrates into the expected-undetected register — its amplitude at the noisy test landmark is below
the envelope, same class as T1/T3/W4 (see the tamper section).

**Validation second pass (2026-12-20 19:17/19:20, regenerated table) — PASS on both lanes.**
`v40mat-valA` rc=0: gate pass, witness pass, lane-b pass — 15 landmarks compared, no failures, no
coverage gaps, no unreached landmarks (this run reached frame 16400). `v40mat-valB` rc=0 the same.
The noise-tolerant oracle now accepts clean runs on both lanes — the calibration milestone the v4
design was built toward, reached after the wiring gaps above were closed. The validation probes'
own arc is the evidence that validation is not ceremony: the first pass caught a retrofit that had
never been wired, a statistic that had never been enveloped, and a landmark the harness could not
reliably reach — none of which any offline fixture had surfaced.

## Comparator validation — the `tamper` lane

The comparator is proven non-vacuous *offline*, independently of any renderer run, by corrupting
frozen capture material and demanding the right verdict class. Current rows (v3.2 per-pixel
comparator):

| Test | Corruption | Required | Status |
|---|---|---|---|
| T1 | wrong-texture-copy witness | **expected undetected** — pinned honesty boundary | MIGRATED 2026-12-21 (matrix-anchored) |
| T3 | amplified corrupt + clean decoy (wrong-texture shape × channel rotation) | FAIL, corrupt named, order-independent | PASSED 2026-12-21 (redesigned at convictable amplitude) |
| W4 | GOB-scrambled witness (deswizzle/permutation class) | **expected undetected** — pinned honesty boundary | MIGRATED 2026-12-21 — even wholesale permutation measures mean 6.09 / worst 49.5 against gates 11.6/117; the mechanism is saturated below the floor |
| W5 | channel-rotated witness (format-confusion class) | FAIL | PASSED 2026-12-21 |
| B1 | lane-b channel-rotate | FAIL | PASSED 2026-12-21 — after the landmark-key collision fix below |
| B2 | lane-b wide-area darkening | FAIL | PASSED 2026-12-21 — same fix |
| B3 | lane-b 64×64 black patch on real dark floor | **expected undetected** — the living honesty boundary | **REVALIDATED 2026-12-21** (1179,194 lum 4.1 real floor; pass mean 0.00 worst 1.1 — the boundary holds) |

**Tamper-lane noise-tolerance consequence — redesign DECIDED 2026-12-21 on matrix amplitude
evidence.** T1 (wrong-texture-copy, mean ~5.9), T3 (corrupt+decoy) and W4 (mean 6.09 / worst 49.5)
read **invalid** instead of fail — their corruption amplitudes are below the noise-tolerant witness
gates. The v4 matrix supplies the calibration the redesign was waiting for: real corruption of the
staleness class measures mean 19.6 (detected, 1.7× the mean gate), real single-upload wrong-copy
corruption measures amplitude ~1–2 (undetected), catastrophic prefill mean 144 (detected). Against
those anchors:

- **W4 and T1 migrate to the expected-undetected register beside B3.** Amplification is not a
  redesign option for them: even *wholesale* GOB permutation of the witness produces mean 6.09 —
  the mechanism is saturated below the floor, and the matrix proves real wrong-copy corruption is
  lower still. Their sub-noise status is realism-aligned, not a comparator gap: at these frames,
  natural scene chaos dominates permutation classes by physics. What is preserved: the rows still
  run and their verdicts are pinned — a future comparator or golden change that makes them
  *detectable* is itself a regression signal (the honesty boundary works both directions).
- **T3 (corrupt+decoy) is redesigned at convictable amplitude.** The row's purpose is selection
  integrity — the comparator must convict the *corrupt* candidate, not be seduced by a decoy —
  which is amplitude-independent. Amplifying the corruption into the detected band (matrix-anchored:
  mean ≥ 20) is legitimate for a comparator-mechanics test and does not misrepresent realism,
  because the row never claimed to model an amplitude class.

This is not comparator breakage and never was: it is the owner-ratified trade made literal —
sub-noise corruption is indistinguishable from noise *by design*, and the gate honestly reports
"cannot convict, cannot acquit". After the migration `oracle.py tamper` returns to exit-zero green;
the pre-migration nonzero state was a known, understood state, not a regression hunt.

**Landmark-key collision — found and fixed during the redesign (2026-12-21).** The synthetic lane-b
rows B1/B2 had silently keyed their synthetic landmark as `2050_before` — a *real* noise-table
landmark. After the noise-table regeneration widened that frame's envelope (brightness band
included), the synthetic comparisons inherited real-noise limits and even full channel rotation
was absorbed: B1/B2 false-passed, i.e. the tamper lane reported FAIL-rows as green while the
mechanics under test were no longer exercised at convictable amplitude. The synthetic landmark now
lives off the real keyspace (`tamper_before`, frame 9999 — no noise entry, no mask), so lane-b
mechanics rows compare at base thresholds as designed. B3 deliberately keeps the real key — its
purpose is pinning real noise-floor behavior, envelopes included. Lesson registered: synthetic
fixtures must never share identifiers with the production noise/manifest keyspace; absorption by
inherited envelope is silent.

`python3 oracle.py tamper` exits nonzero if any row regresses. `selftest` covers the perceptual
metrics, alignment, and threshold machinery (8/8 as of the v4 retrofit).

## Detection matrix (T13) — v4 current record (measured 2026-12-20/21, frame-windowed)

The v4 matrix reruns the v3.1 rows with frame-windowed injections (`RECOMP_MUTATE_WINDOW` — the
ordinal published by `nvn_execute`, the same one that drives the captures) against the noise-table
thresholds. **Every arm fired inside the capture window — reach is proven by construction, closing
the v3.1 "reach unproven" hole.** Classifier: `work/perf/analyze-matrix.py v40mat`.

| Arm | Injected defect | Fire evidence | Witness | Lane B | Gate | Classification |
|---|---|---|---|---|---|---|
| v40mat-valA / valB | — (clean validation) | — | pass | pass | **PASS** | calibration milestone — noise-tolerant oracle accepts clean runs on both lanes |
| v40mat-prefill | `MVK_CONFIG_PREFILL_METAL_COMMAND_BUFFERS=1` | n/a (MVK-level) | **FAIL** mean 144.4, worst 188, hot 1.0 (gates 11.6/117) | **FAIL** all 15 landmarks | **FAIL** | **detected** — positive control |
| v40mat-wrongcopy | `RECOMP_MUTATE_WRONG_COPY=7`, window 6300+203 | fired frame 6437, in-window | pass | pass | PASS | **honest negative, as configured** — sparse upload ecology (zero uploads at the probe-tight window, hence the widened window): a single row-truncated upload is amplitude ~1–2 against a mean gate of 11.6, far below the noise floor |
| v42mat-staledesc | `RECOMP_MUTATE_STALE_DESC=13`, window 6500+4 — live-slot sweep (see below) | fired frame 6500, in-window — 542 live slots swept on the first fire alone | **FAIL** mean 19.58, worst 95.14, hot 0.38; brightness 144.4→124.8 | **FAIL** | **FAIL** | **detected** — mid-amplitude positive control for the descriptor-staleness class |
| v40mat-nobarrier | `RECOMP_MUTATE_NO_BARRIER=7`, window 6500+4 | fired frame 6500, in-window — cadence 7 over ~148 in-window `end_render` events implies ~21 fires | pass | pass | PASS | **honest negative** — dense in-window firing, zero detection. Consistent with the v3.1 structural suspects: Metal/MoltenVK implicit ordering absorbs the class, and the capture machinery's forced synchronization masks what remains. The sync class is undetectable in this stack — carried in the residual register, not retried |

Reading the v4 matrix:

- **The oracle's sensitivity floor is now bounded from both sides.** It detects catastrophic
  corruption (prefill, mean 144) and mid-amplitude corruption (stale-desc, mean 19.6 — less than
  2× the mean noise gate); it does not detect amplitude ~1–2 single-event corruption (wrong-copy).
  That is the noise-tolerance trade-off working as designed, not a hole: the floor sits exactly
  where the noise envelopes put it.
- **Console-log fire counts are blind between fire #1 and every 50th** (`HLOG` at `fired == 1 ||
  fired % 50 == 0`). "Cumulative 1" in a log means 1–49 actual fires; in-window fire *frames* are
  always exact when logged. Classifications above use the cadence arithmetic noted per row.
- **The stale-desc arm required redesign mid-matrix — the most important finding of the run.**
  The v1 hook (drop every 13th `tex_write`) fired zero times despite correct env and proven window
  machinery. `trace.csv.tw` (per-frame write composition by call site) showed why: `tex_write` is
  called only 2,204 times in the entire 16,788-frame session and **zero times in steady gameplay**
  — the texture descriptor array is bindless-style, written once per texture at creation (a boot
  storm), never rewritten mid-game. The dense ~3,980 writes/frame at the capture window are
  per-pass bookkeeping writes (uniform banks, display chain, depth mirror) going through direct
  `vkUpdateDescriptorSets` calls that bypassed the hook entirely. A write-drop mutation targeting
  texture descriptors **cannot manifest in steady gameplay in this engine** — the population does
  not exist. The v2.1 redesign preserves the defect class semantics instead of the mechanism: on
  fire (in `end_render`, a dense in-window event source with correct ordinals), every live sampled
  slot (host accounting `g_slot_vue`, bindings 0–6) is rewritten with the dead-image view **without
  updating the host accounting** — the accounting believes the binding made, the slots show stale
  content, exactly the cache-invalidation defect class, with Vulkan-valid writes (no device loss).
  A blind first version (64 consecutive slots of binding 0) fired in-window and detected nothing —
  the visible scene samples only live slots, which the final version targets by construction.

### v3.1 historical record — superseded, do not cite as current evidence

> ⏳ **This matrix was measured 2026-12-19/20 against the v3.1 gate, the pre-vdisk timeline, and the
> frame-2050 window. It is preserved as the historical record. The v4 matrix above supersedes it.**

Deliberate-defect injections are env-gated in `vk_render.cpp` (never enabled outside mutation arms;
each logs its firings to console.txt as `MUTATION <kind>: N`). Each matrix row is one full probe
run of the same binary + golden. **Fired means the hook fired; reach to a sampled output is only
claimed where independently observed.**

| Run | Injected defect | Fired (console evidence) | Witness | Lane B | Gate | Detection |
|---|---|---|---|---|---|---|
| v3-clean1..5 | — | — | pass (means 0.15–0.37) | pass | **PASS** | — |
| v3-mut-prefill | `MVK_CONFIG_PREFILL_METAL_COMMAND_BUFFERS=1` | n/a (MVK-level) | **FAIL** mean 90.97, worst 128.0, hot 0.90 | **FAIL** brightness ratio 0.00, hist 0.777 | **FAIL** | **detected** — catastrophic positive control |
| v3-mut-wrong-copy | every 17th `upload_packaged` row-truncated by ⅓ | ≥1, <50 uploads | pass | pass | PASS | **not detected — fired; reach unproven** |
| v3-mut-stale-desc | every 373rd `tex_write` dropped | ≥1, <50 writes | pass | pass | PASS | **not detected — fired; reach unproven** |
| v3-mut-no-barrier | every 11th `end_render` barrier omitted | **15,500+ dropped** | pass | pass | PASS | **not detected — fired massively; reach unproven** |

Reading the v3.1 matrix honestly:

- **Proven to catch:** catastrophic final-image/intermediate corruption — enormous separation
  margin (clean mean 0.2–0.3 vs corrupt 91).
- **Proven NOT to catch (v3.1):** rate-based injections at probe-tuned rates. The honest reading
  is *reach unproven*: rate-based firings hit arbitrary boot-storm textures and deduped writes,
  mostly invisible in the compared frames. For no-barrier there is a structural suspect besides:
  the capture machinery itself forces GPU synchronization, potentially masking the sync class
  under test — and Metal's implicit ordering may make the defect genuinely invisible.

## How to run

```sh
cd work/perf
python3 oracle.py lane-a --capture-golden   # ONE TIME per machine/config: freeze golden
python3 recalibrate.py 15 v40cal            # clean-noise corpus + noise-table (after each refreeze)
python3 oracle.py verify-golden             # integrity-check the frozen golden (hashes)
python3 oracle.py selftest                  # comparator/metric fixtures — must print 8/8
python3 oracle.py tamper                    # offline comparator validation — must print PASSED
python3 oracle.py lane-a                    # witness-gated probe; exit 0 pass / 2 fail / 3 invalid / 1 harness
python3 oracle.py lane-b                    # standalone final-image probe (no rt instrumentation)
python3 oracle.py lane-a --mutation prefill # catastrophic positive control — MUST exit 2
python3 oracle.py lane-c                    # 180 s no-instrumentation soak
```

Every invocation writes `<rundir>/oracle-verdict.json` with per-key detail. Passing runs discard
bulky capture PNGs (verdict + hashes are the durable evidence); failing/invalid runs keep them.
Runs are serial — arm.py refuses contaminated measurement.

## Re-freezing the golden

Goldens are valid for this machine + driver + config triple only. After a driver update, GPU
change, or deliberate rendering change that becomes the new reference: re-run
`python3 oracle.py lane-a --capture-golden` and re-validate (selftest + tamper + recalibration
corpus + validation probe + prefill control). The freeze refuses vacuous material — including a
witness count ≠ 1 in the golden itself, and a probe-frame set inconsistent with `PROBE_FRAMES`.
`verify-golden` re-hashes every payload against its manifest. **Every refreeze invalidates the
noise table — recalibrate before trusting any gate.**

## Known blind spots (honest residual register, v4)

1. **Noise-envelope sensitivity cost — measured, not rhetorical (v40cal corpus).** Noise-adaptive
   thresholds widen gates by envelope ×2, and the measured envelopes are wide: witness mean gate
   ~11.6, worst-cell gate ~117; lane-b active-gameplay landmark gates mean ~30–76, worst ~176–260
   (quietest band 12300–16400 mean ~30, worst ~176). Corruption smaller than the local noise
   envelope passes — the deliberate owner-ratified trade, now quantified. Worse: the noise is
   *systematic* (p90/max 0.84–1.00 across all keys), so no percentile-trimmed gate can tighten this —
   large-magnitude noise is the norm at active frames, not a rare tail. What the gate still
   catches: corruption wider than these envelopes (wide-area or high-amplitude, the prefill class
   measures mean ~91 against a mean gate of 11.6). What it cannot: subtle localized corruption at
   active frames — a single wrong texture or dropped cascade is very unlikely to clear worst ~117.
   The mean gate is the more sensitive surface for broad corruption; worst-cell is close to a
   catastrophic-only detector at the witness frames.
2. **Subtle-corruption reach is now bounded, not unproven (v4 matrix, 2026-12-21).** Mid-amplitude
   corruption is detected: the stale-desc sweep measures witness mean 19.6 against a noise gate of
   11.6 and fails both lanes. Single-event low-amplitude corruption is not: one row-truncated
   texture upload (amplitude ~1–2) passes. The sensitivity floor sits between those two points,
   exactly where the noise envelopes put it — quantified, owner-ratified, no longer open.
3. **Synchronization-class masking by construction.** Lane A's rt-capture storm forces GPU
   synchronization a real frame doesn't have. Lane B's swapchain readbacks force cheaper sync
   points. Lane C (zero instrumentation) is the counterweight but watches no pixels.
4. **Witness coverage is two frames of one scene.** The witness contract covers the frame-6501/6502
   main composite of one mission segment. Regressions confined to other passes/scenes/frames pass.
5. **Small-region blindness.** Corruption confined to ≤ 1 coarse cell of the witness grid passes
   (measured: 64×64 black patch on dark floor is invisible to ANY comparator — black on near-black
   yields tiny per-pixel diffs by physics). Documented, not hidden.
6. **Depth comparison is weakened by construction** (min-max-stretch normalization amplifies
   moving-edge noise without bound) — diagnostic tier only; small depth attachments presence-only.
7. **Half-resolution rt captures** — lane A sees RTs at half scale; sub-2-pixel differences are
   invisible there. The swapchain landmarks are full-resolution but cover only the final composite.
8. **Same-machine goldens** — driver/GPU/config changes legitimately shift bits; re-freeze per
   the procedure above. The frozen manifest records provenance (git head, binary hash).
9. **No frame-exactness proof outside the probe window** — the oracle validates the frames it
   inspects; the scene-matcher (T8) covers the rest of the run statistically.

## Follow-up register — dependency-targeted mutation program (active, frame-windowing first)

The rate-based injections are vacuous *as a sensitivity proof* because they fire at arbitrary
dependencies, mostly during the boot asset storm — outside the compared frames. The replacement
program:

1. **Frame-windowed injection — MATRIX COMPLETE 2026-12-21 (v40mat sequence).** The mutation hooks
   in `vk_render.cpp` are frame-windowed via `RECOMP_MUTATE_WINDOW=N+K`: the first in-window event
   always fires, then the cadence applies, and the console log carries the frame ordinal as proof
   of reach-by-construction (commits 91862c2 + 7747974 — the frame ordinal publication needed
   external linkage; TLS pinning added in 925aed2 after the execute-thread wall-time ordinal proved
   unreliable for write-path events). **Outcomes — see the matrix table above:** prefill detected
   (positive control), stale-desc detected after the v2.1 live-sweep redesign (the v1 tex_write
   drop-hook was structurally vacuous — write population absent in steady gameplay), wrong-copy an
   honest negative as configured (sparse upload ecology, single-fire amplitude below the noise
   floor — the pre-registered ambiguity, resolved in favor of "below noise floor" being the
   documented operative reading since reach of a single upload into the composite remains
   unproven), no-barrier an honest negative (~21 in-window fires, zero detection — the sync class
   is undetectable in this stack, settled). One ordinal-mechanics bug surfaced and was fixed during
   the matrix: write-path events do not observe the execute thread's wall-time ordinal, so
   `nvn_execute` now pins a thread-local ordinal the hooks prefer (925aed2).
2. **Named visible dependency** — pick a specific scene texture the frame-6501 composite
   verifiably samples (discoverable by logging texture keys bound during the composite pass in a
   reconnaissance run), or the composite pass's own output barrier.
3. **Single-fire, in-window injection** — corrupt/stall exactly that dependency, once, inside the
   probe window; log proof-of-reach (the dependency's identity + the pass that consumes it).
4. **Paired-run design** — mutated and unmutated runs of the *same build*, same golden; the
   detection claim is the pairwise difference, not an absolute threshold.
5. **One class at a time** — wrong-copy first (most tractable: corruption is content-bearing),
   then stale-descriptor, then missing-barrier (expected hardest — may be genuinely invisible on
   Metal; a negative result there is publishable knowledge, not failure).
6. Owner decision deferred: whether mutation hooks stay env-gated in dev builds (current) or move
   behind compile-time flags in a test branch — see the P0 closure report.

**Post-matrix refinement candidates (registered, not started):**

- **wrong-copy sensitivity** — the single-fire amplitude is below the noise floor by design of the
  current ecology; a detectable variant would target the streaming upload bursts instead of the
  sparse background traffic (trace.csv shows an 18-upload burst at frame 7146 — the densest
  in-gameplay upload moment), or truncate every upload inside the probe-tight window rather than
  one-in-seven in a wide window. Either variant trades realism for amplitude; whether the class
  needs a detectable instance is an owner call — the floor is already bounded without it.
- **stale-desc window-locality** — the v2.1 sweep corruption persists for the rest of the run (no
  rewrite ever heals it — which is the defect being simulated). If future matrix rows need
  window-localized corruption, a restore pass at window end rewriting the accounting views back
  into the slots is mechanical (the host accounting never lost them).
- **uniform-bank cache class** — the *real* production stale-descriptor risk in this engine is the
  per-draw uniform-bank cache (`repris`/eviction path, the dense write population), not the
  texture array. A v3 mutation targeting that cache's invalidation is the most faithful injection
  of the actual historical defect class; the v2.1 sweep is the texture-side stand-in and is
  documented as such in the matrix table.
