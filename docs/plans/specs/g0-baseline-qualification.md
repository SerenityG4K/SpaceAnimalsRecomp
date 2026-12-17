# G0: Local Baseline Qualification

> [!IMPORTANT]
> **G0 QUALIFICATION STOP (Ledger Spec Review Triage):** **Do NOT overwrite the existing signed `SpaceAnimalsRecomp.app` or start another game run** until fail-closed private-data isolation, non-destructive staged packaging/rollback, and defensible full commit-to-object-to-artifact provenance are specified and verified. Read-only planning and source inspection (`G0-T0`) may proceed while this stop is active.

- **Status:** Draft implementation spec — **Active Wave** under Decision `D-06` (execution of builds/runs held behind the G0 qualification stop)
- **Ledger Gate Status:** `PARTIAL` (`E-01` through `E-04` recorded; fail-closed isolation, staged packaging, exact-artifact preflight, and full commit-to-object-to-artifact provenance remain open)
- **Program Line:** `port/macos-arm64` (starting point `ef78b7d93b7daf893bffd00ab5fae265d084c6af`, current `HEAD` `bffc9fba5b` with `CFINV` fix `B-01`)
- **Dependencies:** Existing verified guest inputs (`0400E88025B1A000`, `v131072` / console `1.2.0`, `work/main.bin`) and bench host (`E-01`: Apple M2 Pro, `arm64`, macOS 27.0.1)
- **Unlocks:** [G1: Replayable Gameplay Baseline](g1-replayable-gameplay-baseline.md) (and downstream [G4](g4-m2-pro-profiling-and-ranking.md), [G5](g5-same-quality-optimization.md), [G6](g6-visual-quality-evaluation.md), [G7](g7-integration-gate.md)); [G2: Original Guest Audit](g2-original-guest-audit.md) runs in parallel with G0
- **Human / Owner Gates:** Owner sign-off on `G0-T0` verification findings and open policy choices (`G0-Q1`–`G0-Q6`) before lifting the G0 stop; final owner review of provenance receipt, clean-default qualification run, and contrarian review before closing G0 in the [living ledger](../correctness-performance-ledger.md)
- **References:** [correctness-performance-roadmap.md](../correctness-performance-roadmap.md) · [correctness-performance-ledger.md](../correctness-performance-ledger.md) · [DARWIN-DEFERRED.md](../../../recomp/DARWIN-DEFERRED.md) · [DEV-NOTES.md](../../DEV-NOTES.md)

## Objective & Conditionality

Define and verify a fail-closed local qualification procedure that produces a single, reproducible, provenance-verified macOS `arm64` benchmark bundle (`SpaceAnimalsRecomp.app`) and an isolated LaunchServices execution procedure on the current `port/macos-arm64` line. No reusable LaunchServices isolation harness is claimed to exist yet; establishing and verifying that procedure is part of G0.

Every downstream measurement in G1, G4, G5, G6, and G7 must trace back to an exact git commit, verified object-build inputs, exact dev/bundle/library SHA-256 digests, and confirmed shipped graphics defaults (`D-04`). G0 is part of the owner-approved initial wave (`D-06`), subject to the G0 qualification stop above, and does not modify gameplay behavior, guest code, or shipped defaults.

## Inputs, Preconditions & Isolation Boundaries

- **Codebase line:** `port/macos-arm64` at `bffc9fba5b` (or a clean recorded follow-up commit on that line; no rebase, upstream merge, or alternate-port base per `D-01`).
- **Guest & read-only inputs:** Existing `manifest.txt` and read-only NUP/work assets for title `0400E88025B1A000`, internal `v131072`, console `1.2.0` (`work/main.bin` SHA-256 `1cdc37f477f4f1493e0cd959ef46b96d4fec4c554450aae46eaf4da76224f80a`). Never alter or redistribute the `.nup`, extracted code, generated guest C++, linked game, saves, caches, screenshots, or private traces.
- **Fail-closed private-data isolation (pre-launch, not post-boot):**
  - Qualification runs must propagate an isolated `RECOMP_DATA_DIR` (read-only-linked or copied manifest/cache/default config inputs), an isolated `RECOMP_SAVE_DIR`, and an explicit private log/CSV output path **before** any process reaches game initialization.
  - **Verified fallback hazards (`E-12`, `E-15`):** The packaged launcher may fall back to its embedded data pointer, `$PWD`, or the user's profile if the data override is absent/invalid. Existing real-binary flags can have side effects before a safe receipt. Do not use them for negative isolation tests. A pre-launch guard must fail closed even if the LaunchServices environment channel itself is dropped.
- **Resolved baseline gap from `E-03` / `E-04`:**
  - `E-03` booted the existing `.app` (`c6cda75b...`) with a copied `recomp.ini` enabling 85% render scale, `fp16=true`, `optimal_layouts=true`, and `overlap_upload=true`. That smoke proved liveness only; it is **not** a valid default-preset baseline (`D-04`).
  - `E-04` established that the booted `.app` binary (`c6cda75b...`) differed from `recomp/build/full/recomp_main` (`6e7fed92...`), and hashes alone do not establish compile-time commit. G0 must close this provenance gap from commit to objects to staged bundle.

## Scope & Non-Goals

- **In scope:**
  - Read-only `G0-T0` audit of build, packaging, LaunchServices env/log propagation, and preflight mechanics before lifting the G0 stop.
  - End-to-end commit -> object -> executable -> staged `.app` -> bundled library provenance verification.
  - Non-destructive staged packaging and rollback preservation of the prior known-good signed `.app`.
  - Fail-closed LaunchServices isolation and private log capture verification prior to any gameplay boot.
  - Headless `verif/` + Vulkan preflight qualification covering **exact-artifact** provenance (dev and packaged, without mutating the signed bundle).
  - Isolated LaunchServices smoke boot at confirmed shipped defaults (`D-04`) with a defined `RECOMP_FRAME_CSV` warmup/slot-lag validation rule.
- **Out of scope:**
  - Running builds, overwriting the existing `.app`, or launching the game before `G0-T0` settles the stop conditions.
  - Gameplay route scripting, performance bottleneck ranking, visual tuning, or stock Switch 2 captures (handled in G1, G4, and G6).

## Technical Design & Protocol

### 1. Full Commit-to-Object-to-Bundle Provenance (No Stale-Object Loophole)

- `python3 link.py` + clean `git status` alone is **not** valid provenance: pre-existing `.o` files on disk could originate from a prior commit, generator revision, hook set, or compiler environment (`E-04` confirmed binary hashes alone do not prove compile-time commit).
- G0 must establish a complete provenance chain from:
  1. clean recorded git commit (`HEAD` SHA and clean working tree status),
  2. generated/compiled guest and runtime objects (all modules linked into `recomp_main`),
  3. development executable (`recomp/build/full/recomp_main`),
  4. staged packaged `.app` (`SpaceAnimalsRecomp.app`) and its bundled libraries (`libMoltenVK.dylib`, `libSDL3.0.dylib`), plus host OS/chip/toolchain versions.
- **Build mechanics (`E-08`):** `link.py` reads existing object lists without revalidating guest object keys; `fullbuild.py` regenerates batches to compute cache keys. The completeness of a provenance receipt and isolation of all build inputs remain unverified. Before closing G0, the subplan must verify and enforce either:
  - **(a)** a full regeneration/key-validation pass across all linked modules on the qualification commit, or
  - **(b)** an explicit audited object-provenance receipt verifying every linked object's input key, generator digest, compiler identity, and object list hash.

### 2. Non-Destructive Staged Packaging & Rollback

- Overwriting the existing known-good `SpaceAnimalsRecomp.app` in place before qualification succeeds is **prohibited**.
- **Verified packaging hazard (`E-08`):** With the default Darwin output, `link.py` invokes `paquet_macos.py` without checking its exit status; `paquet_macos.py` removes an existing output bundle before assembling its replacement. A nondefault linker output avoids that auto-package branch but does not isolate shared objects. No command that can implicitly mutate or delete the existing `.app` may run until staging is verified safe.
- **Staged protocol:**
  1. Build and package candidate artifacts into a **fresh staged bundle path** outside the existing known-good `.app`.
  2. Run all provenance, `file`, `otool`, `codesign --verify --deep --strict`, and non-mutating exact-artifact preflight checks on the staged bundle.
  3. Only after all staged checks pass, promote the staged bundle using a verified rollback procedure that preserves the complete previous `.app` bytes, either by retaining the prior bundle intact or by keeping a verified full backup outside the promotion path. A provenance receipt supplements that rollback artifact; a receipt alone cannot restore it. Verify platform-specific promotion/rollback semantics before use.

### 3. Fail-Closed LaunchServices Isolation & Log Capture

- **No harness claimed:** G0 does not assume an existing LaunchServices wrapper handles `RECOMP_DATA_DIR`, `RECOMP_SAVE_DIR`, `RECOMP_FRAME_CSV`, or `--log`.
- **Pre-launch verification required:** Before any visible gameplay boot, G0 must define one exact LaunchServices launch procedure (including explicit private `--log` path and stdout/stderr capture, without inventing unverified `open` flags here) and prove in a **harmless non-gameplay probe** that:
  - `RECOMP_DATA_DIR`, `RECOMP_SAVE_DIR`, and log/CSV destinations propagate intact into the launched `.app` child process, and
  - execution **fails closed** before accessing game files or creating directories if any required isolation variable is unset, dropped, or resolves to the owner's active data/save locations.
  - Do not use `--save-dir` with `RECOMP_SAVE_DIR` absent as the negative test: `host_main.cpp:916–920` calls `save_dir_path()`, whose `save_root()` can create profile directories and migrate an old save (`svc_fs.cpp:395–445`). A no-game flag is not, by itself, a no-side-effect probe.
- Post-boot log verification of resolved paths and settings remains mandatory as a **secondary** corroboration check, never as the primary guard against owner-data contamination.
- **Unexecuted probe candidate (`E-15`):** Test LaunchServices transport using a disposable script bundle and scrubbed environment, then test the exact candidate launcher with a harmless fake child and private canaries. Include missing/empty variables, inherited decoys, malformed or duplicate log arguments, out-of-root paths and symlink escapes. The fake-child result is evidence about the harness, not direct empirical proof of the compiled game process. A guard activated only by the environment being tested is insufficient; any qualification-specific guard must be active independently of that channel. Before choosing it, resolve and document its effect on exact-artifact equivalence, normal launch behavior, provenance, and all-path containment.
- **Launch-path normative boundary (superseding `DARWIN-DEFERRED.md §9` for benchmarks):**
  - Qualified runtime measurements must use the packaged `SpaceAnimalsRecomp.app` via LaunchServices.
  - Direct binary execution is excluded (on this host/build, local observations showed roughly half-rate ~30 fps pacing consistent with timer coalescing/App Nap; exact OS causality across configurations is not asserted as a universal macOS law).
  - `recomp/tools/lancer_macos.py` is excluded from qualified G0+ measurements because it does not guarantee the packaged `.app`'s pinned bundled `libMoltenVK.dylib` and signature provenance. It forwards caller-supplied `SDL_*` variables, so the library is not necessarily Homebrew; actual selection depends on the environment and search path.
- **Shipped defaults confirmation:** Confirm at runtime via resolved config/logs that all shipped graphics and memory defaults are active (`D-04`, e.g., `render_scale = 100`, `volumetric_fog = true`, `fp16 = false`, `optimal_layouts = false`, `overlap_upload = false`, `frame_pacing = true`, `fast_rendering = true`, `show_fps = false`, `refresh_rate = 60`, plus pinned virtual output resolution once `G0-Q3` is settled). Exact default field values in `settings.h` / `vk_render.cpp` / `host_main.cpp` must be cross-checked against runtime logs rather than assumed.

### 4. Exact-Artifact Preflight & Telemetry Semantics

- **Dev vs. bundled artifact mismatch (`E-02`, `E-04`):** `recomp/build/full/recomp_main` and `SpaceAnimalsRecomp.app/Contents/MacOS/recomp_main` are distinct binaries (differing at minimum in install-name rewriting, rpaths, and code signature), and `E-02` notes that the executable-backed preflight and emitted-instruction regression currently exercise different artifacts.
- **Fail-closed preflight rule:** Running `RECOMP_VK_TEST_EXE` against the dev executable alone does **not** qualify the packaged `.app`. G0 must qualify **both** the dev executable and the packaged `.app` executable under separate evidence rows, using a preflight path that **never writes inside or mutates the signed `.app` bundle**. The current `test_darwin_vk_preflight.py` creates a temporary directory in `exe.parent` and hard-links the executable there (`E-08`), so it cannot safely be pointed at the in-place signed bundle; a staged approach must also preserve and verify the intended library resolution.
- **Loader identity (`E-16`):** The existing hard-link changes the executable-relative rpath, and the windowless precompile path searches named Vulkan libraries independently of the launcher-selected SDL library. A passing capability report does not prove that the bundled MoltenVK was used. The exact-artifact procedure must preserve the intended layout and observe the loaded SDL/Vulkan library paths and identities; reject a mismatch or unobserved loader. Actual selection remains unmeasured.
- **Telemetry & `gpu_ms` validity rule:**
  - Headless preflight (`--precompile`) and visible LaunchServices gameplay boots are strictly separate checks.
  - Treat `RECOMP_FRAME_CSV` as an **instrumented comparator** (exact GPU timestamp query and per-frame flush behavior in `vk_render.cpp` are treated as unverified until checked alongside `G0-Q5`), not an uninstrumented oracle, until overhead is quantified before G4.
  - **Slot-lagged `gpu_ms` warmup/trim rule:** Because `E-03` observed 200 finite ordered frame rows (`#2–201`) with 198 positive GPU timings (initial slot-lag frames before timestamp collection settles), G0 must explicitly specify a warmup trim count `N` (settled in `G0-Q7`), record total finite ordered rows, trimmed initial rows, and require **zero non-finite, out-of-order, or non-positive `gpu_ms` rows** after the trim window.

## Verification, Pass Conditions & Stop/Rejection Rules

### Pass Conditions

1. `G0-T0` read-only audit completes and owner signs off on the staged packaging, object-provenance, pre-launch isolation, and packaged-preflight procedures before lifting the G0 stop.
2. Full commit -> object -> dev executable -> staged `.app` -> bundled `libMoltenVK.dylib`/`libSDL3.0.dylib` provenance receipt is recorded on a clean commit.
3. `file` reports `arm64`, `codesign --verify --deep --strict` exits `0`, and `otool` confirms `@rpath` / bundled library isolation with no Homebrew rpath leakage on the promoted `.app`; a complete byte-preserving rollback bundle is retained and verified, with its receipt kept separately.
4. From `recomp/`, full `verif/` + Vulkan preflight passes with **0 failures and 0 skips** on the dev executable, **and** packaged-artifact preflight passes via the non-mutating staged path without modifying the signed `.app`.
5. Pre-launch LaunchServices isolation probe proves `RECOMP_DATA_DIR`, `RECOMP_SAVE_DIR`, `RECOMP_FRAME_CSV`, and private `--log` propagation and fails closed when un-isolated.
6. Isolated LaunchServices smoke boot on confirmed shipped defaults produces finite strictly increasing `RECOMP_FRAME_CSV` rows, zero invalid `gpu_ms` rows after the defined warmup trim `N`, private log confirmation of isolated paths and defaults, and zero `PANIC`/`DEVICE_LOST`/access-violation markers.

### Stop & Rejection Rules

- **Hard stop (active now):** Do not overwrite the existing signed `.app` or launch another game run until `G0-T0` closes the isolation, staging, and object-provenance gaps.
- **Reject provenance** if object keys/inputs across linked modules cannot be tied to the recorded commit, if `git status` is dirty, or if `lancer_macos.py` or direct binary execution was used.
- **Reject qualification** if packaged-artifact preflight was skipped, if the signed bundle was mutated during testing, or if copied non-default settings (`E-03`) were active.

## Review & Ledger Handoff

- **Independent corroboration:** Re-run `codesign --verify --deep --strict`, dev + packaged preflight/`verif/`, object-provenance check, and isolated `RECOMP_FRAME_CSV` + private log checks independently.
- **Contrarian review (`agy`):** Attack commit-to-object provenance completeness, pre-launch LaunchServices env/log fail-closed behavior, staged rollback safety, dev-vs-bundle preflight parity, and `RECOMP_FRAME_CSV` instrumentation bias.
- **Ledger updates:** Record verified evidence rows in [correctness-performance-ledger.md](../correctness-performance-ledger.md) (exact commit, digests, commands, results, and untested scope). Remember that verified evidence rows alone do not approve a gate; G0 advances to `PASS` only upon explicit owner gate review.

## Concrete Task Breakdown

- **G0-T0 — Read-only tooling audit & procedure lock *(must complete before lifting G0 stop)*:** Audit build/object caching, `link.py`/`paquet_macos.py` staging hazards, `svc_fs.cpp`/`host_main.cpp` path/log fallbacks, LaunchServices env forwarding, and `test_darwin_vk_preflight.py` isolation constraints; lock fail-closed procedures with owner sign-off.
- **G0-T1 — Full commit-to-object-to-staged-bundle build *(gated on stop lift)*:** Build/validate objects from clean commit, package to a fresh staged bundle without touching the prior `.app`, and record full provenance digests.
- **G0-T2 — Binary, signature, dyld & rollback verification:** Run `file`, `codesign --verify --deep --strict`, and `otool` checks on dev and staged `.app` artifacts; retain a complete verified prior bundle for rollback and its separate provenance receipt.
- **G0-T3 — Exact-artifact `verif/` & non-mutating Vulkan preflight:** Run full `recomp/verif/` + preflight for the dev executable and non-mutating preflight for the packaged `.app` executable (0 failures, 0 skips, signed bundle untouched).
- **G0-T4 — Pre-launch isolation probe & isolated default-preset LaunchServices smoke:** Verify fail-closed LaunchServices env/log propagation in a harmless probe, then run isolated LaunchServices smoke at shipped defaults and validate trimmed `RECOMP_FRAME_CSV` + private log invariants.
- **G0-T5 — Corroboration, contrarian review & ledger sign-off:** Independently verify all load-bearing receipts, run `agy` contrarian review, and present G0 ledger update for owner `PASS` decision.

## Open Questions

- **G0-Q1:** What exact LaunchServices invocation and fail-closed pre-launch guard should propagate and verify `RECOMP_DATA_DIR`, `RECOMP_SAVE_DIR`, `RECOMP_FRAME_CSV`, and private `--log` capture without mutating the signed `.app` or falling back to `lancer_macos.py`?
- **G0-Q2:** After `G0-T0` inspects `link.py`/`paquet_macos.py`, should staged non-destructive packaging and exit-status checking be fixed directly in those project scripts (via an approved subplan) or enforced externally by a G0 qualification wrapper?
- **G0-Q3 (Owner Preset Choice):** Should G0/G1 qualify the baseline at a pinned `1920x1080` `16:9` virtual output or at the M2 Pro bench display's native `auto` resolution?
- **G0-Q4:** What exact non-mutating mechanism should execute Vulkan preflight (`RECOMP_VK_TEST_EXE`) against the packaged `.app` executable alongside the dev executable without writing temp directories inside the signed bundle?
- **G0-Q5:** How will G0 quantify `RECOMP_FRAME_CSV` overhead (e.g., comparing CSV-on vs. CSV-off against an external presentation/frame counter) before G1/G4 rely on CSV timing?
- **G0-Q6:** Should commit-to-object provenance require full regeneration/key validation across all linked modules or an audited receipt? Define and verify complete linked-object coverage, generated-source and input keys, generator and compiler/toolchain identities, relevant flags/environment, object-list hash and final artifact digest; incomplete coverage must fail closed.
- **G0-Q7:** What initial warmup-trim count `N`, justified by observed telemetry rather than assumption, governs `gpu_ms` validation?
