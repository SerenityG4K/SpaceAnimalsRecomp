# G2: Original Guest Audit

> [!IMPORTANT]
> **G2 PROOF STOP (Ledger Spec Review Triage):** Read-only static audit and anchor tracing may proceed immediately in parallel with G0 (`D-06`), **but do NOT promote any candidate from `LEAD` to `PROVED` solely from equal Unicorn/recomp execution.** Promotion requires a qualified `main` differential harness (`G2-T0`), proven legal reachability, independent invariant proof, and explicit accounting of any service/import-stub side effects.

- **Status:** Draft implementation spec — read-only static audit active in parallel with G0 under Decision `D-06`; candidate promotion held behind `G2-T0` and the G2 proof stop
- **Ledger Gate Status:** `ACTIVE` (`E-06` verified initial anchors; `E-07` scout handoff open for independent re-verification; `B-02` checkpoint/retry lead open; zero original defects proved yet)
- **Program Line:** `port/macos-arm64`
- **Dependencies:** Existing read-only guest binary `work/main.bin` (title `0400E88025B1A000`, `v131072` / console `1.2.0`); does **not** wait on G1 completion or stock console footage
- **Unlocks:** [G3: Layered Fixes and Regressions](g3-layered-fixes-and-regressions.md) on a per-finding basis once causal instruction proof, finite reachability, service-aware differential verification, and owner review pass
- **Human / Owner Gates:** Owner choices on `G2-Q1`–`G2-Q6` (including `.vscript` inspection, harness build authorization, module scope, and ambiguous-intent policy), plus owner review of each proved candidate defect (and final G2 closure) before any fix enters G3
- **References:** [correctness-performance-roadmap.md](../correctness-performance-roadmap.md) · [correctness-performance-ledger.md](../correctness-performance-ledger.md) · [DEV-NOTES.md](../../DEV-NOTES.md)

## Objective & Conditionality

Systematically audit original Star Fox (`0400E88025B1A000`, `v131072` / console `1.2.0`) ARM64 gameplay logic to find and rigorously prove latent defects in code (`D-02` — no visible runtime symptom required), while cleanly separating original-game logic from incidental translator, shared-runtime, and Darwin-renderer behavior (`D-03`).

**Missing stock Switch 2 `1.2.0` footage is NOT a blocker, and code-only findings remain fully in scope (`D-02`).** Instruction-level invariant proofs and properly bounded differential execution proceed locally without waiting for console captures. Where a suspected behavior depends on ambiguous designer intent rather than an internal invariant violation (e.g., self-contradictory state corruption, dangling ownership, integer wrap, or broken reset symmetry), log it as an explicitly scoped `ORACLE-GAP` rather than guessing or proposing a speculative patch.

## Inputs, Preconditions & Isolation Boundaries

- **Verified guest artifact (`E-06`):**
  - `work/main.bin` SHA-256 `1cdc37f477f4f1493e0cd959ef46b96d4fec4c554450aae46eaf4da76224f80a`, loaded at canonical base `0x7104000000`.
  - `recomp/a64/module.py::Module.from_work("main")` parses the flattened Horizon NSO image's `MOD0`/`.dynamic` metadata, symbols, relocations, and 248,842 `.eh_frame_hdr` unwind-backed function ranges.
- **Starting anchors & re-verification rules (`E-06`, `E-07`, `B-02`):**
  - Capstone confirmed four direct references to `checkpoint_gold_rings` and one to `Set Checkpoint with Current State`; narrowest observed function starts at `0x710de65aa0` (reference at `0x710de660c4`, calling `0x710f737810`). Behavior remains **unproven**.
  - `E-07` boundaries: host filesystem migration/backup/mount logic must not be mistaken for guest checkpoint semantics; `/save_game_data.save` is runtime-observed rather than a confirmed static string anchor in `work/main.bin`; and candidate save-game `.vscript` paths/leads from `E-07` require independent re-verification against actual bytes before use. Trace save-path construction or filesystem SVC call sites rather than assuming a static embedded string.
- **Read-only workspace & differential-harness precondition:**
  - `recomp/out/main` and an extracted romfs tree do not exist in this worktree (`E-07`). Static audit must stay strictly read-only (`Module.from_work("main")`, Capstone, and authorized read-only `.nup` inspection if `G2-Q1` permits; never alter `.nup`, `work/*.bin`, or commit extracted assets or generated guest C++).
  - **No ready `main` differential harness is claimed to exist yet:** Implementation internals of `recomp/bench/harness.py`, `guest.py`, and runtime stubs (such as whether they stub imports/SVCs to zero or require full-module dylib builds) are **unverified against implementation source** here and must be audited and settled in `G2-T0` before any differential proof run can count toward `PROVED-GUEST`.

## Scope, Non-Goals & Finite Audit-Closure State Machine

### 1. Priority Waves (Preserving Code-Only Findings)

- **Wave 1 (`B-02`):** Checkpoint / save / restore and mission-retry lifecycle (reset/restore symmetry, stale state across retries, gold rings/score/ammo/wingman/damage persistence, save serialization vs. runtime state).
- **Wave 2 (by bounded reachability from Wave 1 and mission/campaign controllers):** Scoring & counter boundaries (saturation, wrap, off-by-one, signed/unsigned comparisons), duplicate event triggers, route-branch transitions, and boss-phase/defeat cleanup and ownership.
- **Explicit non-defects:** Nintendo's `1.2.0` patch list (`E-05`: Corneria restart, Aquas/Area 6 mutual defeats, Titania Goras, Venom cross-mode) is a **control/regression matrix**, not a bug backlog, unless freshly reproduced on `v131072`. Exact causal sequences (including any reported restart+refight freeze sequence and reported `1.1.0` checkpoint/gold-rings extra-life fix) must be **re-verified against Nintendo's official patch notes** before populating G2 controls.
- Never treat string references, inferred struct layouts, hypothesized invariants, or decompiler guesses as proof; never author fixes inside G2 (route proved fixes to [G3](g3-layered-fixes-and-regressions.md)).

### 2. Finite Closure Inventory & Terminal Dispositions

To prevent unbounded exploration and support a legitimate zero-defect close:
- **Finite closure inventory (`G2-T1a`):** Before closing Wave 1 or Wave 2, G2 must lock an enumerated inspection set defining:
  - exact entry addresses/symbols,
  - bounded caller/callee traversal depth or controller scope, and
  - explicit handling of indirect branches, vtables/function-pointer tables, and script-dispatched callbacks (resolve within budget or record explicitly as `UNRESOLVED-EDGE` / `ORACLE-GAP`; never silently drop).
- **Script-inspection boundary (`G2-Q1`):** The owner authorized necessary source/resource inspection. Keep original guest artifacts private and unmodified. If a script cannot be resolved or its semantics cannot be independently established, retain a binary-only scope for that item and record the unresolved script-dependent transition as `ORACLE-GAP`, never `CLEARED` by assumption.
- **Mandatory terminal dispositions** (every inventoried item must end in exactly one):
  1. `PROVED-GUEST` — passes all proof requirements (including `G2-T0` harness, service-aware differential check, legal reachability, and independent invariant) -> eligible for owner review and G3.
  2. `PROVED-INCIDENTAL` — verified translator, runtime, or HLE defect -> routed to G3 under its actual layer (`D-03`).
  3. `CLEARED` — audited within the closure boundary, with an invariant or historical control actually established by an adequate oracle. For service-dependent paths, require a validated service/HLE oracle or a proved covering service-free invariant; a zero-stubbed run alone cannot clear service effects. Otherwise use `ORACLE-GAP`.
  4. `ORACLE-GAP` — blocked on ambiguous designer intent needing stock `1.2.0` confirmation, uninspected script/service semantics, or unresolved indirect/script dispatch.
  5. `OUT-OF-SCOPE` — verified dead/editor/debug descriptor or outside the locked Wave-1/Wave-2 closure boundary (rationale recorded).
- **Valid zero-defect closure:** G2 may close cleanly with **zero** `PROVED-GUEST` findings once every item in the locked Wave-1/Wave-2 inventory holds a corroborated terminal disposition, passes `agy` contrarian review, and receives owner sign-off.

## Technical Design & Protocol

### 1. Instruction-First Call-Graph & State-Domain Tracing

1. Start from verified anchor addresses (`E-06`, verified save/filesystem call sites) using `Module.from_work("main")` unwind-backed function bounds and Capstone ARM64 disassembly.
2. Separate **script/metadata descriptors** (registration tables, debug/editor labels, vscript bindings) from **runtime state mutators and readers**.
3. Trace real callers up to active mission/checkpoint/save/campaign dispatchers to establish legal state domains and gameplay reachability.

### 2. `G2-T0` Prerequisite: Differential Harness & Service-Stub Qualification

Before any candidate may advance from `LEAD` to `PROVED-GUEST`, G2 must audit `recomp/bench/harness.py`, `guest.py`, and runtime stubs read-only and settle (`G2-Q2`) an approved differential comparator workflow for `main` slices—specifying artifact provenance, non-distribution/cleanup rules if private out-of-tree probe builds are used, negative controls, and exact import/SVC handling.

### 3. Service-Aware Candidate Proof Standard (Closes Stub-Oracle Vacuity)

A candidate original-game finding advances from `LEAD` to `PROVED-GUEST` only when all five requirements are satisfied:
1. **Exact guest provenance & reachability:** Module (`main`, or `sdk`/`subsdk*` if permitted by `G2-Q6`), exact canonical VA range(s), instruction sequence(s), and verified caller chain demonstrating reachability under normal gameplay inputs and legal state domains.
2. **Independent invariant:** Formal statement of the required state invariant (e.g., identical retry sequences from identical checkpoint state restore identical counters; an owned object/listener cannot fire twice or leak across retry/unload) derived from the game's internal state contract.
3. **Minimized normal-input state transition:** Concrete legal pre-state, sequence of valid guest transitions, and diverging post-state demonstrating the violation.
4. **Mandatory service-dependency classification (anti-vacuity rule):**
   - **Service-free slice:** No imported service, HLE shim, or SVC executes on the judged control/data path. Bounded Unicorn-vs-recomp comparison is admissible when identical memory/register observation and non-vacuous execution of the target branch are proved.
   - **Service-dependent slice:** Execution crosses filesystem, kernel, OS, or imported-module boundaries. **Prohibit** promoting any candidate from a stubbed/zero-return differential run where stubbed return values control the judged branch or bypass real host/HLE/service side effects. To advance, G2 must either **(a)** isolate a pure service-free sub-invariant that fails independently of service-stub returns (separately documenting the service-crossing envelope), or **(b)** pair the slice with an explicitly modeled, separately validated service/HLE state-transition oracle and prove the judged branch is not controlled by zero-stub artifacts.
5. **Differential comparator check (`G2-T0` qualified):** Run the bounded Unicorn slice against recompiled C++ on identical inputs, proving identical data observation, non-vacuous target-branch execution, and negative-control sensitivity.

### 4. Attribution Triage

- **Unicorn ≠ Recomp:** A divergence needs investigation; it may indicate translator, runtime/HLE, fixture, service-model, or comparator differences. It does not prove the original guest is correct, nor identify the responsible layer by itself.
- **Unicorn == Recomp AND an independent invariant is violated on a legal reachable state:** A possible **Original Guest** finding, not proof by agreement alone. Confirm the target path executed and all service-stub effects were faithfully accounted for before contrarian review and owner disposition.
- **Behavior matches a verified control, or intent remains ambiguous:** Record as `CLEARED` only when the required path, invariant and any relevant service effects are adequately covered; otherwise use an explicitly scoped `ORACLE-GAP`. Agreement between execution engines does not resolve designer intent.

## Verification, Pass Conditions & Stop/Rejection Rules

### Pass Conditions

- **Per-finding promotion (`LEAD` -> `PROVED-GUEST`):** All five proof requirements above met, using a `G2-T0`-qualified harness and satisfying the service-dependency anti-vacuity rule (no stub-controlled false proof).
- **Gate-level finite closure:** Every item in the locked Wave-1 and Wave-2 closure inventory holds a corroborated terminal disposition (`PROVED-GUEST`, `PROVED-INCIDENTAL`, `CLEARED`, `ORACLE-GAP`, or `OUT-OF-SCOPE`), including valid zero-defect closure, without requiring stock console footage or excluding code-only findings.

### Stop & Rejection Rules

- **Proof stop (active):** Reject any promotion claiming `PROVED-GUEST` solely from equal Unicorn/recomp execution without qualified harness provenance, legal reachability, and service-stub accounting.
- **Reject a candidate** if evidence rests only on string matches, inferred types/structs, unverified decompilation, synthetic states outside legal gameplay domains, or paths whose target branch did not execute.
- **Stop before G3** if attribution mixes original-game semantics with translator/runtime divergence; resolve layer attribution first.

## Review & Ledger Handoff

- **Independent corroboration:** Re-run the Capstone/module trace and qualified differential test independently on every promoted finding, and audit closure-inventory coverage for zero-defect or cleared items.
- **Contrarian review (`agy`):** Challenge reachability (dead/editor/debug code vs. active gameplay), legal state preconditions, service-stub influence, indirect-edge cutoffs, and layer attribution.
- **Ledger updates:** Update `E-06`/`E-07` follow-ups, `B-02`, and finite closure dispositions in [correctness-performance-ledger.md](../correctness-performance-ledger.md) with exact addresses, layer, invariant, differential/service status, and review disposition. Owner approval is required before any proved original-game finding enters G3 patching or before G2 closes.

## Concrete Task Breakdown

- **G2-T0 — Differential harness & service-stub audit *(hard gate before promoting findings; does not block `G2-T1` static tracing)*:** Audit `bench/harness.py`, `guest.py`, and stub behavior read-only; settle `G2-Q2` and qualify the exact `main` differential workflow, negative controls, and service-stub policy.
- **G2-T1 — Anchor & caller resolution (`E-06` / `E-07`):** Disassemble `0x710de65aa0`, `0x710f737810`, and the remaining three `checkpoint_gold_rings` references via `Module.from_work("main")`, separating script descriptors from state mutators/readers, and re-verifying runtime save-path callers and exact vscript string leads.
- **G2-T1a — Finite closure inventory & fallback lock:** Enumerate Wave-1 and Wave-2 entry symbols/addresses, traversal depth/cutoff, indirect/script-edge rules, historical Nintendo controls, and the binary-only fallback for unresolved script semantics.
- **G2-T2 — Checkpoint/save/retry state-machine mapping:** Map the checkpoint-set, mission-retry, save-write, and reload lifecycle within the locked Wave-1 inventory and define legal state domains and symmetry/ownership invariants.
- **G2-T3 — Bounded reachability expansion (Wave 2):** Traverse locked Wave-2 edges into scoring/counter updates, route transitions, and boss-defeat/cleanup paths, recording any unresolved edges explicitly.
- **G2-T4 — Invariant proof & service-aware differential checks:** For each candidate, classify service dependence, prove the independent invariant on a minimized legal-input transition, and run the `G2-T0`-qualified Unicorn-vs-recomp check without stub vacuity.
- **G2-T5 — Terminal dispositions, contrarian review & ledger handoff:** Assign final terminal dispositions across the entire Wave-1/Wave-2 inventory (allowing valid zero-defect closure), run `agy` contrarian review, and update the ledger for owner disposition.

## Open Questions

- **G2-Q1 (technical, not an authorization request):** Can the needed `.vscript` metadata be resolved and inspected privately from the existing NUP without modifying or distributing guest artifacts? The archive index uses hexadecimal fingerprint-like names (`E-13`); plaintext filename misses do not establish absence.
- **G2-Q2:** Following `G2-T0`'s read-only audit of `recomp/bench/harness.py`/`guest.py`, what exact differential artifact path should G2 authorize for `main` slices (existing/cached bench dylib vs. authorized private out-of-tree single-function/slice probe builds with provenance and cleanup rules), and how will service-dependent paths be modeled or partitioned?
- **G2-Q3:** What exact finite closure criteria (caller/callee depth, active-dispatcher reachability threshold, predicate satisfiability, and indirect/callback cutoff) define Wave-1 and Wave-2 completion?
- **G2-Q4:** After re-verifying Nintendo's official `1.1.0` and `1.2.0` patch notes (including exact restart/refight and checkpoint/gold-rings causal chains), which historical control cases should be verified at code/state level in G2 versus deferred to G7?
- **G2-Q5:** When an audited routine shows an asymmetric reset or boundary condition that could plausibly be intentional game design (rather than internal state corruption), should it be dispositioned immediately as `ORACLE-GAP (needs stock 1.2.0)`?
- **G2-Q6:** Should G2/G3 original-game patching scope be explicitly restricted to `main` (`work/main.bin`), or should G2 also promote findings in `sdk`/`subsdk*` (which would require per-module identity manifests and hook rules in G3)?
