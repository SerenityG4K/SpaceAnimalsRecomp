# Class C CPU cuts (deswizzle/decommit throughput) — landed

Date: 2026-12-09. Follows classc-overlap-and-cpu-cut.md and agy reviews /tmp/agy-perupload-review.md,
/tmp/agy-cuts-code.md (Gemini 4 Neon). All correctness-verified; perf gain is mechanism-level (heavy-scene A/B
is confounded by the game's nondeterministic scene progression — hold-A keyscript reaches the mission load only
stochastically).

## Cuts landed
1. **4-way accumulator hash** (vk_render.cpp Hacheur ~3498, hash_bloc ~3948): the serial 64-bit XOR-mul chain
   (~17 cycles/32 B, ~6.6 GB/s single P-core) is split into 4 independent lanes (~5 cycles/32 B, ~22 GB/s ceiling).
   hash_bloc DELEGATES to Hacheur (no duplicated loop -> no drift). Per-lane `rN ^= rN>>29` kept (anti bit-63
   cancellation). Lane phase resets at every 32 B boundary, so accumulation across 512 B GOB calls in
   envoi_morceau_source matches hash_bloc over the whole range (no cross-GOB hazard). hash_combiner unchanged.
   Digests differ from the old serial hash but are never persisted across runs (safe).
2. **Threading threshold nmc<4 -> nmc<2** (vk_render.cpp ~4513): 2-3 MB textures now parallelize across workers.
3. **Worker + GPU-thread QoS USER_INITIATED** (vk_render.cpp Ouvriers::boucle, nvn_gpu.cpp gpu_thread, macOS):
   avoids E-core scheduling during loads and QoS inversion on mutex handoffs. Not USER_INTERACTIVE (won't preempt
   audio/WindowServer).
4. **Coalesced mem_decommit mmap** (memory.cpp ~1767): consecutive non-live 16 KB host pages merged into one
   mmap(PROT_NONE) run instead of one syscall per page (a 34 MB unmap was 2176 syscalls / ~3 ms under the exclusive
   lock). Live pages still memset individually; pins respected; trailing run flushed.
5. **ARM64 stnp non-temporal stores — OPT-IN** (RECOMP_DESWIZZLE_STNP, vk_render.cpp gob_vers_lignes): default off
   (normal vst1q_u8). agy flagged it may be neutral/negative on M2 (8 strided row streams thrash write-combining);
   the existing `dmb ish` barrier before the GPU copy is retained. A/B before enabling by default.

## Verification
- 4-way hash bit-identity (hash_bloc == Hacheur across random lengths 0..2000, GOB 512 B accumulation, and split
  boundaries [32],[64],[512],[32,512,96,512,160]): independent Python replication PASS.
- Full macOS suite 142 OK (1 skip) after each stage; memory subset (decommit/pinned/adjacent) OK after coalescing.
- In-game RECOMP_TEX_AUDIT=10 hold-A run: 0 stale (hash consistency in practice); renders valid; no crash.
- Build clean including the stnp inline asm.

## Note
Heavy-scene deswizzle throughput A/B not cleanly captured (scene nondeterminism); the gain rests on the verified
algorithm change + agy's cycle analysis. The mem_ensure fast path (classc-overlap-and-cpu-cut.md) remains the
primary source-stall fix; these cuts target the deswizzle/decommit CPU itself.