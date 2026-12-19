# Cutscene per-pass fixed cost — verdict (2026-12-19)

**Scope.** Attack the 552-590 µs/pass average GPU cost in the intro cutscene (canonical window
f1100-1899 AND desc_writes ≥ 1500; gameplay comparison f1900-2100). Arms budget 6, all spent:
csdiag, csmeta, csprobe, cse1 (prior session), csts (ARM5 control), cselide (ARM6 elision).
All work env-gated default-off, committed on `port/macos-arm64` (`8cde88f` + this doc).

## Verdict in one paragraph

The "per-pass fixed cost" framing is **refuted by direct measurement**. Per-pass GPU timestamps
(RECOMP_PASS_TS, vkCmdWriteTimestamp2 at recording start and after each end_render, two independent
samples of frame 1300) show the cost distribution is violently skewed, not fixed: one shaded main
pass burns **10.6-10.7 ms (≈51 % of the frame)** with only 85 draws, the two 8192² shadow passes
burn **3.3+0.8 / 6.8+0.9 ms (20-33 %)**, and the remaining ~40 passes cost **9-590 µs each** with a
small-pass floor of ≈10-30 µs. The 587 µs/pass average is an arithmetic artifact of dividing a
content-dominated total by the pass count. What the money actually is: fragment-shading bandwidth of
the main pass dominated by PCF sampling of a 134 MB (8192² D16) shadow map, plus the intrinsic
clear+store bandwidth of that giant depth target. Both are **game-content costs**, not engine
overhead, and no structural lever in scope removes them.

## Evidence base

### 1. Per-pass decomposition (RECOMP_PASS_TS=1300), control run csts-20261219T051340Z

`f1300 total pass-chain 20833 us over 47 timestamps` (cselide second sample: 24425 µs, same shape):

| pass | µs (run1/run2) | draws | what |
|---|---|---|---|
| q1-q4 | 203+104+73+92 = 472 | 66/12/8/15 | 1024² D32 shadow, same view L0/0, split by game barriers |
| q5-q6 | **3342+827 = 4169** (run2: 6755+850) | 244/212 | 8192² D16 shadow, same view L0/0, 2 passes |
| q7 | 428 | 85 | main pass part 1 (prepass), 2193×918 nrt 2 + D32S8 |
| q8-q13 | 9-66 (sum 140) | 1 each | SSAO z-downsample chain, genuine data dependencies |
| **q14** | **10597 / 10703** | **85** | **main shaded pass — 51 % of frame GPU** |
| q15-q19 | 51-851 (sum 1385) | 1 each | DOF chain half-res |
| q20-q45 | 9-675 | 1-8 | post chain (tilemax, bloom, motion blur), UI, backbuffer |

The small-pass fixed-cost floor is ≈10-30 µs (q10-q13), not 550 µs. Pass medians are dominated by
content size: the 590 µs passes (q40) are full-res fullscreen work, not overhead.

### 2. What makes the monster pass cost 10.6 ms

csmeta VK_DEBUG frame 1300, main-pass region: 86 draws using `main.shader_graph[standard]` (full
PBR) sampling the **8192² shadow object 71 times** plus the SSAO output texture. Arithmetic check:
2.0 Mpix × scattered PCF taps into a 134 MB texture with 128 B cache lines is multiple GB of
effective traffic — exactly the 10 ms scale. The first 8192² shadow pass itself (3.3-6.8 ms) is
the clear+store of that target (rasterization inside it is free — csprobe proved skipping all big
depth draws changes nothing; depth compression makes exact bandwidth arithmetic unreliable, which
also explains the run-to-run 2× variance q5 3.3 vs 6.8 ms).

### 3. Medians (canonical windows, n, gpu/interval/submit/passes)

| run | cutscene f1100-1899 dw≥1500 | gameplay f1900-2100 |
|---|---|---|
| ph-final baseline | gpu 26.052 passes 44 n 288 | (medium gameplay, divergent scene) |
| csts control | gpu **25.923** passes 49 n 247 | gpu 32.8 passes 458 (heavy segment) |
| cselide | gpu **25.614** passes 49 n 236 | gpu 33.2 passes 459 |

Cutscene control reproduces the baseline (25.9 vs 26.0) — instrumentation cost nil. Elision delta
(25.9 → 25.6) is noise; pass counts identical because elision never fired (below). Gameplay window
note: canon.ks is non-deterministic past the loading screen — in these two runs f1900-2100 is the
455-pass heavy segment, not the medium gameplay of ph-final; both arms diverge identically so the
A/B pairing is unaffected, and no regression is visible (32.8 vs 33.2 ≈ noise, same scene).

## Per-lever results

### E1 — MVK_CONFIG_SYNCHRONOUS_QUEUE_SUBMITS=0 (cse1, prior session) — DONE, prediction confirmed
submit_call collapses to 0.00 ms everywhere including heavy cutscene; interval unchanged
(23.1 vs 22.4-25.7). **The GPU is the sole rate limiter; pipeline overlap is worth nothing until
gpu_ms drops.** No further investment in submit-path overlap justified.

### optimal_layouts — analyzed, not worth an arm
Cost: per pass-begin one extra pipeline barrier (GENERAL→ATTACHMENT_OPTIMAL, srcStage ALL_COMMANDS)
plus the matching transition back in end_render. Benefit on MoltenVK: **none** — Metal has no image
layouts; transitions are cosmetic except for their barrier semantics, and the begin barrier is
nearly free because the end-of-previous-pass barrier already drained the pipeline. Measurement
already exists in prior arms: csmeta/csprobe controls (optimal=0) 26.1 ms vs ph-final (optimal=1)
26.052 ms — no measurable difference. The scanner-guard interaction (precise scan refused under
optimal layouts) is correct conservatively but moot in the heavy window: passes end why=3 (game
barriers) and scanner vs-events are zero there regardless. **Recommendation: not a lever; leave the
ini as-is.** (Zero-risk config-flip claim is not supported — it buys nothing either.)

### RECOMP_BARRIER_ELIDE=1 — implemented, measured, REJECTED on evidence
Implementation (nvn_exec.cpp): forward stream scan per Barrier op — eligible only in depth-only open
passes (nrt=0), elides when no hazard (attachment feedback via texture-pool-resolved handles,
storage-image bindings, copies, dispatch, counters, pool changes) appears before the next target
change/submission; view level+layer compared so cross-layer cascades never merge. vkr::barrier then
does nothing — the pass continues, no end_render, no barrier_all, no tile round-trips.

Measured: **zero effect** (25.6 vs 25.9 noise) because the lever never fired — RECOMP_ELIDE_LOG=1300
decision log, 79 barriers in frame 1300: 58 in color passes (nrt≥1, ineligible by design — those
chains have real data dependencies), 4 with no open pass, 6 misc, and **all 11 shadow-region
barriers blocked by the conservative storage-image rule**: the game leaves small noise/lookup
textures (723×302 fmt 37/13 etc, verified in vkdbg) bound as images across the frame; mere binding
presence kills eligibility. Depth-only shadow draws (`fs -`, no fragment shader) never write storage
images, so a refined scan (per-program image-use introspection, or window sampling cross-check)
could safely unblock them — **but the refinement is not worth it**: the addressable budget,
measured directly in the decomposition, is only q6 (827 µs, mostly load+drain overhead) + q2-q4
(≈270 µs) ≈ **1 ms of 26 ms (≈4 %)** even if elision were perfect. Rejected with evidence.

### Store/load elimination & memoryless — do not apply, documented
Almost every target in this pipeline is consumed downstream (shadow maps are sampled, main depth
feeds SSAO, every post-chain output feeds the next pass). The one provably-transient intermediate
state — split-pass continuation content — is exactly what barrier elision addresses, and it is
small (above). Memoryless attachments cannot express continuation content (it must persist across
the boundary). Full-overwrite load elimination is already handled by clear-fusing for cleared
passes; partial-overwrite passes can't be proven without game knowledge.

### Barrier-scope narrowing — not justified
end_render emits a wide barrier set (execution-only memory barrier srcVS/FS plus per-attachment
image barriers with maximal dstAccess). Narrowing dstAccess requires the same lookahead the elision
scan has, but the payoff is overlap between passes — and E1 plus the decomposition show the GPU is
saturated with serial work whose cost is content bandwidth, not idle overlap gaps. The small-pass
floor (≈10-30 µs including all barrier effects) bounds the total win at ≈1 ms even if every small
pass became free. Not justified.

## Honest residuals

1. The 10.6 ms main pass is fragment bandwidth on a 134 MB shadow map plus PBR lighting — a
   game-content cost. The only conceivable engine-side attacks (e.g. depth-texture sampling
   fast paths in MoltenVK, fp16 render targets) are outside the per-pass fixed-cost scope and
   unproven; shadowmap re-render skipping is game logic, off-limits.
2. q5 variance (3.3 vs 6.8 ms across two runs of the same frame) is unexplained — possibly depth
   compression ratio variance or streaming interference; worth one line of future investigation.
3. The 8192² shadow pair costs 4.2-7.6 ms/frame combined; its rasterization is free but its
   clear+store is intrinsic to the game's choice of a giant shadow target re-rendered every frame.
4. Gameplay-window regression checks are inherently noisy: canon.ks diverges after the loading
   screen; the two arms diverged identically here, but cross-run comparisons of f1900-2100 mix
   scenes. Within-run A/B pairing is required for any future lever.
5. SSBO writes in depth-only passes are not visible to the elision scan (documented residual in
   code); depth-only shaders (`fs -`) make them implausible, but the refined scan would need
   per-program introspection to be fully sound.

## Shipped (all default-off, env-gated)

- `RECOMP_PASS_TS=N` — per-pass GPU timestamp decomposition, `[passts]` log. Diagnostic, keep.
- `RECOMP_BARRIER_ELIDE=1` + `RECOMP_ELIDE_LOG=N` — the scan + decision logging. Measured, rejected
  as a lever; code retained for the record and any future refined-scan experiment.
