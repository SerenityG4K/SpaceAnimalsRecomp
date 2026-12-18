# P2.1 verdict — bank-set descriptor cache and bind elision

Date: 2026-12-18  
Branch/worktree: `port/macos-arm64`, `.worktrees/SpaceAnimalsRecomp-macos`  
Implementation HEAD at measurement: `0b970675380d134928a6ec1123e296c267cf63ba`

## Verdict

**P2.1 is not complete and must not be treated as shippable yet.**

The static-cache and bind-elision work is behaviorally green, but the dynamic-offset correction that is required to reach the allocation/write targets causes a real Vulkan device loss early in the 3D scene. The oracle failure is therefore not a tolerance or pacing artifact. The large allocation/write reduction observed after that failure is mechanically promising, but it was collected from a run whose GPU work was invalid after frame 399 and cannot be claimed as a performance result.

## Implemented commits

- `c0fae7cc62` — multi-entry direct-mapped bank-set cache, generation invalidation, bank-2/pilot content caches, `RECOMP_BANK_CACHE_STATS`.
- `4929968fc0` — descriptor-set bind elision.
- `41ae6f3600` — exact bank-2 content widths in the cache key.
- `b4a8ae7f29` — cache tables sized for the frame working set.
- `a01756d98b` — bank-set cache keyed by canonical descriptor content rather than shader identity.
- `4f1cb532b6` — ideal static/dynamic reuse-ceiling diagnostics.
- `0b97067538` — bank descriptors converted to `VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC`; real offsets passed at bind time.

## Correctness evidence

Pre-dynamic binary (`41ae6f3600`, binary `727ea35dd38bcdfc4ae744a5020b1393ecb63468a36027643b2e1206694b29af`), run `p21-final-oracle-20261218T214419Z`:

- lane-a: **pass** — 63 shared keys, 17 exact, 43 noisy-pass, 3 masked-depth, zero missing/extra/content failures.
- lane-b: **pass**.
- captures: 63 render-target, 6 swapchain.

Dynamic-offset binary (`0b97067538`, binary `6dd7c4f4ed690c9148d616c798b02236bf52496507058c9bdb2b5d7e0688f48f`), run `p21-dynamic-oracle-20261218T221807Z`:

- Vulkan device lost at frame 399 while reusing a submission slot.
- Display acquisition fails from the next frame onward; zero swapchain captures.
- lane-a: **fail** — 4 shared keys, 59 missing, 155 extra, 3 content mismatches.
- lane-b: **fail**.
- This is a real behavioral defect, not evidence that oracle tolerances need adjustment.

## Measurements

Reference native-resolution pre-change baseline (`rs100`, heavy frames 1900–2100):

| metric | median | p90 |
|---|---:|---:|
| descriptor-set allocations/frame | 832 | 1149 |
| descriptor writes/frame | 3702 | 5534 |
| descriptor binds/frame | 585 | 961 |
| frame interval ms | 33.4682 | 41.3367 |
| submit-call ms | 31.3332 | 39.0487 |
| GPU ms | 34.7161 | — |
| passes/frame | 458 | — |

Static content-key cache (`p21-contentkey-stats-20261218T215932Z`, heavy frames 1900–2100):

| metric | median | p90 |
|---|---:|---:|
| descriptor-set allocations/frame | 814 | 1132 |
| descriptor writes/frame | 3659 | 5498 |
| descriptor binds/frame | 574 | 943 |
| frame interval ms | 32.5071 | 34.7302 |
| submit-call ms | 28.3929 | 30.3543 |

The ideal-reuse counters explain why the static cache cannot meet the target: exact-content reuse ceiling was about **8%**, while the offset-blind reuse ceiling was about **92%**. In other words, the same backing buffer/range combinations recur constantly, but their byte offsets change. A static descriptor-cache key that includes offsets necessarily misses.

Dynamic-offset run (`p21-dynamic-oracle-20261218T221807Z`, heavy frames 1900–2100; **invalid for performance because the device was already lost**):

| metric | median | p90 |
|---|---:|---:|
| descriptor-set allocations/frame | 87 | 97 |
| descriptor writes/frame | 396 | 447 |
| descriptor binds/frame | 947 | 969 |

These allocation/write numbers meet the requested mechanical thresholds (≤150 and ≤600), and the perf line ended at about **1103 reused versus 79 written bank sets/frame**. However, submit calls were failing almost immediately after device loss, so the apparent 16.66 ms interval and ~0 ms submit time are artifacts. They are not a pacing win.

Bind count rose rather than fell in the dynamic experiment because even reused descriptor sets usually need a new dynamic-offset vector. The expensive allocation/update path is still avoided; `vkCmdBindDescriptorSets` itself is comparatively cheap.

## MoltenVK investigation

No arm runs were spent on the following probes. Standalone Vulkan probes on the same Apple M2 Pro/MoltenVK installation showed:

- a compute shader using all 31 dynamic uniform bindings plus one storage binding works under default Metal argument buffers;
- large dynamic offsets (~15 MiB into a 32 MiB buffer) work;
- imported external host memory works with dynamic uniform descriptors;
- split graphics sets (set 0 vertex, set 1 fragment) with 62 dynamic offsets work;
- sparse partially-bound writes for the common bank combination `{2,4,5,6,7}` work;
- 1000 repeated dynamic-offset rebind/draw pairs inside one command buffer work;
- external-host-memory graphics dynamic descriptors work;
- artificial vertex-binding slot pressure works through 22 reserved bindings and fails pipeline creation at 23/24.

SPIRV-Cross/MoltenVK source inspection confirmed the implemented ordering model: dynamic offsets are byte offsets, consumed in descriptor-binding order per set, including entries for unwritten dynamic bindings. The implementation's 31-offset-per-bank-set arrays are therefore correctly formed.

These probes do **not** exonerate MoltenVK, but they rule out the simplest explanations: 31 dynamic bindings alone, split vertex/fragment sets alone, sparse writes alone, imported host memory alone, large offsets alone, or repeated rebinding alone.

## Correctness concern in the current dynamic cache

Independent of the device-loss investigation, the current canonical key needs one more proof or fix before shipment. Direct guest-memory UBOs are safe: backing buffer + range plus a dynamic offset exactly represents the intended memory. Ring-copied snapshots are not obviously safe, because their canonical form is `{ring, 0, range}`; distinct copied contents with the same range can alias unless provenance/content is separately represented. Bank 2 and pilot constants are content-keyed and are therefore covered, but exceptional copies (misaligned UBOs, FOV/fog patch copies) are not yet proven safe. This is a behavior-neutral correctness obligation even if it turns out unrelated to the device loss.

## Residual unknowns

1. Which precise app-specific condition triggers the frame-399 device loss: generated-shader shape, real vertex-stream slot pressure, interaction with the large memory-import phase, a ring-copy provenance/alignment edge, or a MoltenVK argument-buffer defect not reproduced by the probes.
2. Whether a restricted dynamic set (ring-backed banks only, or a smaller subset) can be correct and useful without the failure.
3. Whether copying direct guest UBOs into the ring would avoid the failure is unknown, but that approach is not behavior-neutral without careful synchronization analysis and should not be treated as an easy fallback.
4. One arm run remains in the original budget. It was not burned because no candidate fix currently has enough evidence to make a final oracle run a high-confidence use of it.

## Recommendation

Do not revert the separately committed static-cache/bind-elision work: the pre-dynamic oracle evidence is green. Treat `0b97067538` as an experimental, currently invalid optimization commit. The next implementation step should be a provenance-safe minimal dynamic design plus a targeted reproduction of the frame-399 failure mode, followed by one final oracle run only when the fix hypothesis is strong.
