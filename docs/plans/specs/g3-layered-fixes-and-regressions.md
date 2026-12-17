# G3: Layered Fixes and Regressions

> [!IMPORTANT]
> **CONDITIONAL GATE:** Ledger `G3` is `ACTIVE` solely because incidental translator defect `B-01` (`CFINV`) was independently verified and landed at `bffc9fba5b` (`D-03`). **Any original-game patch is STRICTLY CONDITIONAL on [G2](g2-original-guest-audit.md) advancing a candidate to `PROVED-GUEST` (post-`G2-T0`, service-aware anti-vacuity satisfied, contrarian review complete, and explicit owner approval granted).** Decision `D-06` is NOT blanket approval for guest patches. Likewise, any additional translator, shared-runtime, or Darwin fix requires independent verification first.

- **Status:** Conditional draft implementation spec (`ACTIVE` for independently verified incidental fixes; **BLOCKED** for original-game patches pending G2 proof + owner approval)
- **Ledger Gate Status:** `ACTIVE` (`B-01` `CFINV` landed at `bffc9fba5b` before G0 closed; zero original-game patches landed)
- **Program Line:** `port/macos-arm64`
- **Dependencies:** Layer-dependent per [correctness-performance-roadmap.md](../correctness-performance-roadmap.md#L27):
  - *Original Guest fixes:* [G2](g2-original-guest-audit.md) `PROVED-GUEST` + owner approval (+ [G0](g0-baseline-qualification.md) staged packaging and [G1](g1-replayable-gameplay-baseline.md) scenario when available, or an owner-approved directed LaunchServices/state harness comparing patched vs. no-patch when G1 is incomplete).
  - *Incidental Translator / Runtime / Darwin fixes:* Independent reproduction/oracle (+ G0 staged build/preflight whenever the change touches shipped runtime/Darwin/used-op guest code; source-only unused-op translator fixes like `CFINV` can close via compiled emitted-C++ oracle + `verif/`).
- **Unlocks:** Contributes accepted dispositions to [G7: Integration Gate](g7-integration-gate.md) (G7 proceeds whether G3 lands zero or more fixes)
- **Human / Owner Gates:** Explicit owner approval per `PROVED-GUEST` candidate before authoring a patch, settlement of `G3-Q1`–`G3-Q6`, and owner sign-off at each finding boundary
- **References:** [correctness-performance-roadmap.md](../correctness-performance-roadmap.md) · [correctness-performance-ledger.md](../correctness-performance-ledger.md) · [g0-baseline-qualification.md](g0-baseline-qualification.md) · [g2-original-guest-audit.md](g2-original-guest-audit.md) · [DEV-NOTES.md](../../DEV-NOTES.md)

## Objective & Conditionality

Land confirmed correctness fixes one verified finding at a time, strictly in the layer where the root cause lives (`Original Guest`, `Generic Translator`, `Shared Runtime / HLE`, or `Darwin Renderer`), with fail-closed identity guards, red-before-green directed regressions, neighboring/no-op controls, intact no-patch paths, and documented save-compatibility impacts.

No speculative guest patches, no hand-edited generated guest C++, no private-asset modifications, and no cross-layer misattribution are permitted.

## Inputs, Preconditions & Isolation Boundaries

- **Precondition per finding:**
  - **Original Guest finding (`G2` -> `G3`):** Complete `PROVED-GUEST` package from G2 (exact module, canonical VAs, callers, independent invariant, minimized legal-input transition, `G2-T0`-qualified service-aware differential check) + owner approval to patch.
  - **Incidental Translator / Runtime / Darwin finding:** Independent causal proof (e.g., Unicorn discrepancy for translator, isolated deterministic probe for runtime/Darwin).
- **Module & guest-identity scope:**
  - Verified baseline module (`E-06`): title `0400E88025B1A000`, `v131072` / console `1.2.0`, `work/main.bin` SHA-256 `1cdc37f477f4f1493e0cd959ef46b96d4fec4c554450aae46eaf4da76224f80a`.
  - **Cross-phase module alignment (`G2-Q6` / `G3-Q6`):** Original-guest patching must either be explicitly scoped to `main` only, or extend G3 with a per-module identity manifest (module name, binary SHA-256, load base, canonical VA mapping, hook registration path, wrong-module negative control, and per-module no-patch control) before accepting any `sdk`/`subsdk*` G2 finding.
- **Generated-source & private-evidence boundaries:**
  - Never alter `.nup`, `extracted/`, or `work/*.bin`.
  - **Never hand-edit, commit, redistribute, or use generated guest C++ (`recomp/out/`) as a patch source.** Private local regeneration via `fullbuild.py` is required when `recomp/hooks.txt` or used-op `recomp/a64/*.py` code changes, and regenerated C++/objects remain disposable private build artifacts (`correctness-performance-roadmap.md#L10`, `#L21`).
  - Preserve Windows and Linux behavior for all shared-file or Darwin-renderer fixes.

## Scope & Non-Goals

- **In scope (4 strict attribution layers):**
  1. **Original Guest (`recomp/hooks.txt` + native runtime override/wrapper):** Only for owner-approved `PROVED-GUEST` findings.
  2. **Generic Translator (`recomp/a64/*.py`):** Decoder/emitter semantics (like `B-01` `CFINV`).
  3. **Shared Runtime / HLE (`recomp/runtime/`):** Kernel, memory, FS, audio, HID, loader, NVN command queue.
  4. **Darwin Renderer / Host (`recomp/runtime/os/` macOS paths):** MoltenVK/Metal/Cocoa/SDL3 correctness defects.
- **Out of scope:**
  - Performance tuning or visual enhancements (handled in G5 and G6).
  - Bundling unrelated fixes into one commit or relaxing assertions to force green checks.

## Technical Design & Protocol

### 1. Layer Placement & Unverified Codebase Assumptions (Audit Before Subplan)

Before writing any G3 subplan for an original-game hook or runtime dispatch change, perform a read-only audit of the relevant files (all source mechanics below that are not already in `E-01`–`E-07` / `B-01` are **unverified assumptions** here):
- **Hook routing (`recomp/hooks.txt`, `recomp/fullbuild.py`, `recomp/lots.txt`):** Verify read-only how `hooks.txt` routes direct calls through runtime dispatch and how `lots.txt` scopes batch recompilation (currently `E-07` records only that `hooks.txt` has a fiber/coroutine hook and no checkpoint hook).
- **Fail-closed guest identity & no-patch switch (critical requirement):** Verify `fullbuild.py` (`manifest.txt` generation) and `recomp/runtime/os/loader.cpp` read-only. Every original-game patch must fail closed on a verified pinned guest identity check (wrong module/version/fingerprint cannot apply the patch) and expose an explicit runtime no-patch path (exact toggle name/precedence—such as `RECOMP_NO_GAME_PATCHES`—to be frozen in the ledger under `G3-Q2`, not assumed to exist today).
- **Wrapper dispatch safety (`recomp/runtime/runtime.cpp`):** Verify read-only how `rt_dispatch_finalize`, `rt_lookup`, and override registration sort duplicate entries so any wrapper/passthrough guest patch captures the original `RecompFn` safely without invoking an unstable pre-finalize sort or breaking the no-patch fallback.
- **Generic Translator (`recomp/a64/*.py`):** Pair every emitter/decoder fix with a compiled emitted-C++ unit oracle (`translate` -> host `clang++` compile & execute) covering boundary inputs—essential when an opcode is absent from loaded guest text sections (`B-01`).

### 2. Red-Before-Green, Control Discipline & Save-Impact Statement

For every isolated finding:
1. **Red first:** Author the directed regression test (plus negative/control cases) **before** applying the fix and observe the expected red failure.
2. **Minimal isolated fix:** Implement only the fix for that single finding in its attributed layer.
3. **Green + mandatory controls:** Re-run the unchanged regression test to confirm green, plus:
   - a **neighboring / no-op control** (unaffected inputs/states remain unchanged),
   - for guest patches: a **wrong-fingerprint negative test** (patch refuses to apply) and a **no-patch path test** (unmodified guest execution preserved).
4. **Save-Impact Statement (feeds G7):** Every original-guest or runtime-state fix must emit a written Save-Impact Statement specifying whether serialized save bytes, checkpoint structures, or campaign progression semantics change, and defining pre-fix vs. post-fix save expectations.

## Verification, Pass Conditions & Stop/Rejection Rules

### Verification Matrix (Matched to Change Layer)

1. Run the affected full test module and full `recomp/verif/` suite (`RECOMP_VK_TEST_EXE` + fresh pytest temp dir) -> **0 failures, 0 skips**.
2. **Source-only unused-op translator fix (like `B-01` `CFINV`):** Compiled emitted-C++ oracle + `verif/` suffices; relink/fullbuild is not required unless used ops changed.
3. **Runtime / Darwin / used-op translator / `hooks.txt` fix:**
   - Regenerate affected guest module(s) (`fullbuild.py` when `hooks.txt` or used-op `a64/*.py` changed), relink (`link.py`), and follow **G0's non-destructive staged packaging & exact-artifact preflight** (qualifying both dev and staged `.app` executables once G0-T0 settles the staged procedure; never silently overwrite an existing good `.app`).
   - Re-verify the affected **G1 scenario** via LaunchServices (comparing patched vs. no-patch control); if G1 is not yet closed for that scenario, use an owner-approved directed isolated LaunchServices/state smoke harness (explicitly recording that full G1 scenario verification remains open until G1/G7).

### Stop & Rejection Rules

- **Reject / revert immediately** if an isolated fix breaks a same-state control, breaks the no-patch path, fails wrong-fingerprint rejection, omits its Save-Impact Statement (when state-affecting), or regresses `verif/` or gameplay.
- **Stop and re-triage** if fixing a guest symptom uncovers translator or runtime misattribution.

## Review & Ledger Handoff

- **Independent corroboration:** Independently re-observe red-to-green transitions, full `verif/`, dev + packaged preflight (when applicable), and patched vs. no-patch LaunchServices checks.
- **Contrarian review (`agy`):** Attack layer attribution, guest-fingerprint fail-closed logic, wrapper-dispatch safety, Save-Impact completeness, Windows/Linux guard hygiene, and control coverage.
- **Ledger updates:** Record each finding in [correctness-performance-ledger.md](../correctness-performance-ledger.md) with repro/code proof, layer, regression checks, Save-Impact Statement, exact commit SHA, no-patch/wrong-fingerprint results, and review disposition. Owner sign-off required per landed finding.

## Concrete Task Breakdown *(Conditional on G2 / Verified Finding)*

- **G3-T1 — Pre-subplan audit & fail-closed patch infrastructure *(only if G2 proves an Original Guest defect)*:** Audit `hooks.txt`, `fullbuild.py`, `loader.cpp`, and `runtime.cpp` read-only; implement and verify the pinned guest identity check, wrong-fingerprint negative control, frozen no-patch toggle, and safe wrapper original-function capture.
- **G3-T2 — Directed red-before-green regression & controls:** Author the directed regression, neighboring/no-op control, and (if guest) wrong-fingerprint + no-patch checks; observe expected red before editing implementation code.
- **G3-T3 — Isolated single-finding fix & Save-Impact Statement:** Apply the minimal fix in the attributed layer (via a separately approved subplan) and record its Save-Impact Statement.
- **G3-T4 — Layer-matched verification & staged packaging:** Execute affected tests, full `verif/` + exact-artifact preflight, private `fullbuild`/relink/staged `.app` packaging (when required), and G1 or approved directed LaunchServices control check.
- **G3-T5 — Contrarian review & ledger disposition:** Run `agy` review, update the ledger, and obtain owner sign-off before advancing to the next finding or G7.

## Open Questions

- **G3-Q1:** What exact runtime guest-identity fingerprint should gate original-game hooks — full module SHA-256 at load (evaluating boot latency on 252 MB `main.bin`), NSO build-id/header digest verified against mapped bytes, or bounded `.text` + target-prologue verification?
- **G3-Q2 (Cross-Phase Toggle Policy):** Should verified original-game bug fixes ship **default-ON** behind a frozen kill switch (e.g., proposed `RECOMP_NO_GAME_PATCHES=1`) or opt-in until [G7](g7-integration-gate.md) closes? Freeze exact env var names/defaults/precedence in the ledger before the first guest patch lands.
- **G3-Q3:** After auditing `recomp/runtime/runtime.cpp` read-only, if a guest patch must wrap rather than wholly replace a guest function, should G3 add an explicit pre-finalize original-function lookup helper to avoid sort/duplicate-registration hazards?
- **G3-Q4:** When a translator fix touches an instruction *present* in `work/main.bin` (unlike `CFINV`), must G3 regenerate, relink, and re-stage `.app` packaging immediately as part of closing that single finding?
- **G3-Q5:** Must every original-game hook (`hooks.txt` + runtime handler) remain active and portable on Windows/Linux too, or are any fixes scoped Darwin-only?
- **G3-Q6 (Cross-Phase Module Scope, paired with `G2-Q6`):** Should G3 original-game patching support only `main` (`work/main.bin`), or define a per-module identity manifest covering `sdk` and `subsdk*` as well?
