# P2.1 Implementation Spec — Multi-entry bank-set descriptor cache

**Written:** 2026-12-18 · **Status:** ready for execution (blocked only on OracleLanes golden freeze completing — do not rebuild before)
**Evidence base:** rs100 heavy trace — per frame: 832 desc_allocs / 3,702 desc_writes / 585-966 desc_binds; submit_call 31.3 ms of the 33 ms frame. This is the monster.

## Target mechanism (vk_render.cpp draw_verrouille, lines 9386-9560)

Current: `static CacheEtage cache[2]` — ONE entry per stage (vertex/fragment). Hit requires same recording
generation (`g_banques_gen`), same shader module, same bank list, identical VkDescriptorBufferInfo array.
Any A→B→A shader alternation in consecutive draws defeats it — hence ~832 allocs/frame.

## Design v1 (1 day, do this first)

1. Replace per-stage single entry with **direct-mapped tables**: `static CacheEtage cache[2][64]`.
2. Key hash: shader module pointer + the `banques[]`/`infos[]` byte content actually used in the hit test
   (fnv1a over nb entries of banques ints and infos triples — buffer handle, offset, range; infos are
   padding-free in practice and memcmp is already the equality test, so byte-hash is consistent).
   Index = hash & 63. Collisions evict silently — entries are pure cache, no ownership.
3. Hit test unchanged per entry (gen + sm + n + memcmp banques + memcmp infos) — correctness logic
   identical, just indexed.
4. Validity lifetime unchanged: `g_banques_gen` invalidates everything at recording boundaries
   (entries carry gen; no clearing pass needed). Pool pressure DROPS because allocations per recording drop.
5. `RECOMP_NO_BANK_CACHE=1` keeps meaning "bypass entirely" (as today); add `RECOMP_BANK_CACHE_STATS=1`
   printing hit/miss/evict counts per frame to the perf line or stderr — the acceptance metric.
6. The `surveille` (RECOMP_DRAW_WATCH) path must keep bypassing the cache exactly as today.
7. Fragment-stage bank-2 texture-handle block (`b2_*`) and bank-0x18 pilot block (`p_*`) ring-reuse
   logic is INDEPENDENT of the set cache and must keep working per-entry: move those per-entry
   (they already live inside CacheEtage — verify each slot's blocks stay consistent with its own copies;
   the memcmp-hit requirement on infos transitively covers this because ring offsets are part of infos).

   CAREFUL — subtle correctness point: today `ce.b2_*` content-copy reuse is decided against the SINGLE
   cache entry. With 64 entries, the "meme" test must be per-slot or decoupled. Cleanest: hoist bank-2/0x18
   ring-block reuse OUT of CacheEtage into two small standalone content caches (keyed purely on content
   bytes, not shader), then the set cache only keys on resulting (buffer, offset, range). This separation
   keeps ring reuse effective even when the set cache evicts.

## Acceptance

- `RECOMP_BANK_CACHE_STATS=1` in a canon.ks run: hit rate ≥80% in heavy frames; desc_allocs median drops
  from ~832 to ≤150/frame; desc_writes from ~3,702 to ≤600/frame.
- Oracle lanes green (Lane A exact-match — output must be pixel-identical: the cache is behavior-neutral).
- Arm-measured heavy interval improvement recorded as a row; expectation: submit_call drops materially
  (measure honestly — if interval doesn't move, the encode-cost model is wrong and we learn where).

## Design v2 (2-3 days, evaluate after v1 measures)

Dynamic-offset UBOs for ring-resident banks (bank 2, bank 0x18, patched copies): descriptor written once
per recording, per-draw cost becomes a bind-with-offset. Guest-memory UBOs (bank_from_guest) can't use
ring offsets — mixed model. Only pursue if v1 leaves >4 ms/frame of descriptor-encode cost in submit_call.

## Sister fixes (same batch, separately committable)

- **texset bind elision** (vk_render.cpp:9545-9546 + 10140): track per-CB/bindpoint whether g.texset is
  already bound; skip redundant rebinds of the 212,992-slot set. Trivially behavior-neutral.
- `RECOMP_TEX_WRITE_BATCH=1` default-on evaluation (separate arm test first).
