# P0 Oracle Lanes — correctness measurement infrastructure (T10/T11/T12)

**Status:** implemented + validated 2026-12-18 · **Harness:** `work/perf/oracle.py` (gitignored local
tooling, same as `arm.py` — entries `lane-a`, `lane-b`, `lane-c`, `verify-golden`)
**Golden reference:** `work/perf/golden/probe/` (machine-local, regenerable — see §re-freezing)

> These lanes decide whether rendering output is *correct* after optimization changes. They exist
> to kill the canonical falsification trap of the performance program: **a config that renders
> black frames fast**. No performance verdict is valid unless the config passes the oracle.
> The validation campaign below demonstrates why this matters: the prefill mutation produces a run
> that the scene matcher accepts as a perfect measurement run — while the actual rendered frames
> are black.

---

## Lane A (T10) — deterministic GPU fixture

### What it does

A probe run: `arm.py` + `canon.ks` (frame-deterministic replay) with

```
RECOMP_RT_SNAPSHOT=2050+2        # capture every RT submission of frames 2050–2051 (heavy gameplay)
RECOMP_RENDER_SCALE=100          # canonical config pin
RECOMP_SWAPCHAIN_SNAPSHOT_DIR=<build/full>/scsnap    # (shared with lane B)
RECOMP_SWAPCHAIN_SNAPSHOT_EVERY=1025
--resolution 1080 --duration 100
```

The runtime copies every render-target/depth attachment of every submission started during the
probe frames into readback buffers, written as uncompressed-zlib PNGs after the GPU wait
(`rt_<frame>_<NNN>_<label>_f<fmt>_<WxH>.png`). The oracle collects them into the run dir and
compares against the frozen golden (63 keys across frames 2050–2051).

### Comparison semantics — perceptual-exact hybrid

The PNG writer is a pure function of pixel content (hand-rolled, uncompressed zlib, no timestamps —
vk_render.cpp `write_png`), so file sha256 ⟺ pixel identity. That made byte-exact comparison the
first design candidate — **and the validation investigation killed it** (see §byte-determinism):
canon.ks replay is scene-deterministic but *not* pixel-deterministic. The final comparator:

1. **Keys** are frame-agnostic `(submission-label, format, dims)` — e.g. `s08_op3_rt1_f42_2580x1080`.
   The frame counter advances on the presentation thread and tags boundary-straddling submissions
   with the adjacent frame number in different runs (measured: 8 keys drifted frame membership
   between two clean runs); the submission label is stable. Frame drift is reported informationally.
2. **Op-index drift pairing.** The op ordinal of the same logical pass jitters (measured:
   `s05_op258_*` ↔ `s05_op260_*` across runs — same pass, one attachment byte-identical). Leftover
   missing/extra keys are fuzzy-paired on same submission/attachment/format/dims with |Δop| ≤ 8 and
   content-compared; unpaired keys are structural failures.
3. **Content per key**, tiered by measured noise behaviour:
   - *spatial tier* (large attachments): coarse-grid (~12×7 cells) mean ≤ 4.0, p90 ≤ 10,
     hot-cell fraction (cells > 32) ≤ 5%, plus color worst-cell ≤ 64; brightness-histogram
     delta ≤ 0.02; brightness ratio within [0.6, 1.67]. Depth attachments skip the worst-cell
     ceiling (normalization amplifies moving-edge noise without bound — measured 45 on one
     isolated cell while p90 stayed 0.0) but keep the hot-cell fraction.
   - *distribution tier* (small color attachments < 120 k source pixels): spatial comparison
     skipped — measured noise concentrates there (independent small scene-view renders, mean
     8–11, no static regions to dilute it); histogram + brightness still gate.
   - *presence-only* (small depth < 1 MP): min-max-stretch normalization makes them noise-amplifying
     by construction (measured worst-cell 87 at 306×265 vs 1.8 at 2580×1080).
   - *tight* keys (near-uniform goldens): mean ≤ 1.5 so fill-color flips can't hide.
   Exactness (sha256) is recorded informationally per key: 17 keys are byte-exact in **all three**
   clean validation runs (flat fills, simple attachments) — a real exact core, just not the majority.
4. **Vacuity fences:** golden freeze refuses < 20 keys, a missing probe frame 2050, or all-black
   composites; compare refuses probe sets < 20 keys or missing swapchain captures. Empty-equals-empty
   can never pass.

## Lane B (T11) — black-box landmark compare

Final-image comparison only — the closest available approximation of what the player would see:

1. **Swapchain present images** — `RECOMP_SWAPCHAIN_SNAPSHOT_DIR`/`EVERY=1025` read back the actual
   swapchain image at present time (frames 1025, 2050, 3075 within a 100 s run). The `*_before.png`
   capture is the clean final frame pre-overlay. GPU-side readback, **not** an OS window screenshot
   (occluded windows capture black on macOS — that path is rejected by design).
2. **Composite RTs** — the top-3 content-rich large color captures per probe frame (flat/uniform
   intermediates ranked below content-rich ones; depth excluded), frozen in `composites.json`.

Same perceptual thresholds as lane A. **Landmark mask, with evidence:** frame 1025 (title/early
region) is macroscopically nondeterministic across clean runs (coarse mean diff 34.3, p90 89) and
is excluded; the heavy-gameplay landmarks 2050/3075 measure mean 2.2/0.3 and are the compared
surface. Lane B evaluates over the same probe-run material as lane A (one run, both verdicts —
the oracle is run-budgeted; see blind-spot 3).

## Lane C (T12) — no-snapshot soak

`oracle.py lane-c`: a 180 s canon.ks run with **zero capture instrumentation**, invariants:

| Invariant | Source | Requirement |
|---|---|---|
| crash-free completion | arm row `exit_reason` | `terminated-sigterm` (survived until harness kill) |
| soak length | `duration_actual_s` | ≥ duration − 8 s |
| sync-timeout spam | log `GPU not responding` / `stuck wait ended` (vk_render.cpp `wait_serial`) | 0 |
| device loss | log `DEVICE LOST` | 0 |
| delivery stalls | log `NO FRAME DELIVERED` / `frames are delivered again` | 0 |
| scene validity | `analysis.scene_match.verdict` | `accept` |
| row health | arm row `status` | `ok` |

## How to run

```sh
cd work/perf
python3 oracle.py lane-a --capture-golden   # ONE TIME per machine/config: freeze golden
python3 oracle.py verify-golden             # integrity-check the frozen golden (hashes)
python3 oracle.py lane-a                    # probe run; exit 0 pass / 2 oracle-reject / 1 harness failure
python3 oracle.py lane-b                    # same probe, lane-B verdict gates the exit code
python3 oracle.py lane-a --mutation prefill # mutation control — MUST exit nonzero
python3 oracle.py lane-c                    # 180 s no-instrumentation soak
```

Every invocation writes `<rundir>/oracle-verdict.json` with per-key detail. Passing runs discard
bulky capture PNGs (verdict + hashes are the durable evidence); failing runs keep them.
Runs are serial — arm.py refuses contaminated measurement.

## Validation evidence (measured 2026-12-18)

Binary `recomp_main` sha256 `71b1fbfe9851…`, worktree git `7a7756b9ba`, all runs scene_match
**accept** and arm status **ok** — including the mutation run.

### Verdict matrix

| Run | exit | Lane A | Lane B | detail |
|---|---|---|---|---|
| `valpass1` (lane-a entry) | 0 | **pass** — 19 exact, 41 noisy, 3 op-drift, 3 masked, 0 fail | **pass** — 6 composites + 2 landmarks | clean |
| `valpass2` (lane-a entry) | 0 | **pass** — 17 exact, 43 noisy, 0 op-drift, 3 masked, 0 fail | **pass** | clean |
| `valpass3` (lane-b entry) | 0 | **pass** — 17 exact, 43 noisy, 3 op-drift, 3 masked, 0 fail | **pass** | clean — demonstrates the lane-b entry end-to-end |
| `mutprefill` (prefill) | **2** | **FAIL** — 59 missing, 102 extra keys; black composites (`s01…3840x2160` brightness 91.2 → 0.0, mean diff 92.8, hist Δ 0.785) | **FAIL** — composite missing/black; swapchain 2050+3075 brightness ratio 0.00, mean diff 81/74, hot-cell fraction 0.98/0.99 | mutation-control rejection, both lanes |
| `soakc` (lane-c) | 0 | — | — | **pass**: exit_reason terminated-sigterm, 180.9 s, 5963 frames, all invariant signatures 0, scene accept |

**3 consecutive clean passes + mutation nonzero + soak pass: acceptance met.**

### The mutation evidence is the raison d'être of the oracle

`MVK_CONFIG_PREFILL_METAL_COMMAND_BUFFERS=1` produces a run that is *a valid measurement run by
every other criterion in the program* — scene_match accept, status ok, normal duration — while the
rendered output is black: the swapchain final images at both heavy-gameplay landmarks have
brightness ratio 0.00 vs golden. This is exactly the falsification trap (black frames, fast).
Every oracle layer trips independently: structural keys (59 missing / 102 extra — prefill also
restructures submissions), composite content (black), depth content (black), final image (black).

### Byte-determinism investigation result (the design pivot)

Captures are **not** byte-identical across clean runs. Measured on the first two clean runs:
44 of 60 shared keys differed in bytes. Noise characterization:

- amplitude small, support wide: coarse-cell mean ≤ 2.2, p90 ≤ 4.5 on scene captures; brightness
  histograms essentially invariant (Δ 0.003); but localized worst-cells spike to 20 (color) /
  45+ (depth, normalization-amplified) around moving objects — the simulation runs on wall-clock
  deltas, so moving geometry/camera micro-offsets are inherent.
- structural jitter exists too: op ordinals shift (op258↔op260), frame-counter tagging drifts at
  window boundaries; the keying design neutralizes both.
- 17 keys are byte-exact in all three validation runs (uniform fills and simple attachments) —
  exactness is real where the content is simple, and recorded per-key in every verdict.
- the title/early region (frame 1025) is macroscopically nondeterministic (mean 34) — masked.

Hence the shipped design: perceptual-exact hybrid with evidence-derived thresholds at 2–6× the
measured noise floor and 10–40× below corruption signatures (black fills shift brightness means
by 80–90 points and histogram delta to 0.7–0.8).

## Re-freezing the golden

Goldens are valid for this machine + driver + config triple only. After a driver update, GPU
change, or deliberate rendering change that becomes the new reference: re-run
`python3 oracle.py lane-a --capture-golden` and re-validate with the matrix above. The freeze
refuses vacuous material. `verify-golden` re-hashes every payload against its manifest.

## Known blind spots (honest residual register)

1. **Mutation coverage is narrow.** Prefill validates detection of black/missing/structural
   corruption. It does not prove detection of *subtle* regressions (wrong lighting tint, one
   dropped shadow cascade). T13's mutation suite (stale descriptor, missing barrier, wrong copy)
   is the task that measures real sensitivity — these lanes are the harness it plugs into.
2. **Probe window is narrow** — frames 2050–2051 plus landmarks 2050/3075 of one mission segment.
   Regressions confined to other scenes pass. Widening costs run budget.
3. **Shared-instrumentation caveat.** Lanes A/B validate over runs carrying both RT-snapshot and
   swapchain readbacks; the readbacks force GPU synchronization points a real frame doesn't have.
   A pure synchronization-class bug could be masked in exactly the frames inspected. Lane C (zero
   instrumentation) is the partial counterweight but watches only coarse invariants, not pixels.
4. **Depth comparison is weakened by construction.** The capture path min-max-stretches depth into
   grayscale, so normalized depth noise is unbounded at moving edges: depth keys skip the
   worst-cell ceiling (hot-fraction still gates), and small depth attachments are presence-only.
   A corruption confined to small depth attachments is invisible.
5. **Small color attachments are distribution-only** (< 120 k source pixels): spatial corruption
   confined there is invisible at cell level (histogram/brightness still gate).
6. **Half-resolution color captures** — lane A sees RTs at half scale (the readback blits down);
   sub-2-pixel differences are invisible there. The swapchain landmarks are full-resolution but
   cover only the final composite.
7. **Small-region blindness.** Any corruption confined to ≤ 5% of coarse cells in one attachment
   passes — the price of absorbing moving-object noise spikes. Documented, not hidden.
8. **Same-machine goldens** — driver/GPU/config changes legitimately shift bits; re-freeze per
   the procedure above. The frozen manifest records provenance (git head, binary hash).
9. **No systematic frame-exactness proof outside the probe window** — the oracle validates the
   frames it inspects; the scene-matcher (T8) covers the rest of the run statistically.
