# GPU compute deswizzle — implementation spec (owner-approved direction 2026-12-19)

## Goal

Move the block-linear → linear texture permutation off the CPU serial path. Storm evidence (probe-storm-20261219T163721Z): per storm frame ~90ms CPU deswizzle (memory-bound, already NEON+STNP+6-thread, no thread scaling per upstream bench) + ~40ms first-encode descriptor writes (inherent, batching-independent). This spec attacks the deswizzle half only. Descriptor writes are out of scope.

## Evidence constraints (do not re-litigate)

- Texture data does not exist in guest memory before the storm frames: no spreading possible.
- Guest memory pools are already imported as VkBuffer via VK_EXT_external_memory_host (vk_render.cpp ~1878-1924) with STORAGE_BUFFER_BIT | TRANSFER_SRC_BIT | SHADER_DEVICE_ADDRESS_BIT usage and device addresses (vkGetBufferDeviceAddress). Zero-copy source reads are possible.
- Game shaders already use device addresses (LDG/STG) through MoltenVK: physical-storage-buffer addressing works in user shaders on this stack.
- Staging output buffers are HOST_VISIBLE|HOST_COHERENT with only TRANSFER_SRC_BIT usage (transit_prendre ~3011, arena creation likewise). GPU compute writing them needs STORAGE_BUFFER_BIT added at creation.
- The permutation contract (upload_packaged ~4837-4913): per level l: wbytes (compressed-aware, unit=4 for BC), rows, bh = min(1<<min(layout0,4), std_block_height(rows)); source layer stride aligned to 512*bh0; destination levels tightly packed, 16-byte aligned offsets.
- GOB permutation (gather inverse of gob_vers_lignes): for output row y, byte x in level:
  r = y%8; gg = (y%(8*bh))/8; br = y/(8*bh); c = x/64; xin = x%64;
  gob_off(br,c,gg) = br*wg*col + c*col + gg*512, col = 512*bh, wg = ceil(wbytes/64)
  YO[r] = ((r&1)<<4)|(((r>>1)&1)<<5)|(((r>>2)&1)<<7); q = xin/16; PO[q] = {0,64,256,320}
  src_byte = level_soff + gob_off + YO[r] + PO[q] + (xin%16)
  Edge semantics: rows beyond R.rows are padding (no write); x tail beyond wbytes clipped; partial GOB reads must not fault — clamp reads to level byte size (values irrelevant since clipped on write side).

## Architecture

New compute shader `desw.comp` (authored in recomp/runtime/os/, compiled to desw_spirv.h by a desw_spirv.py modeled exactly on dlss_spirv.py — same directory, same non-signature rationale).

- Inputs via buffer device addresses in push constants (no descriptor plumbing): src base device address (imported pool buffer address + texture byte offset), dst base device address (staging buffer device address — requires DEVICE_ADDRESS usage flag added at creation, or fallback: binding dst as storage buffer descriptor if MoltenVK refuses device-address writes to host memory).
- Per-dispatch params: one small param block per texture built in the ring or a tiny host buffer: per (level, layer) — src byte offset, dst byte offset, wbytes, rows, bh, and the flattened output-chunk count. One dispatch per texture covering all levels+layers; thread = one 64-byte output row-chunk (16 bytes per lane group of 4 stores, matching the CPU vectorization granularity).
- Fallbacks: shader reads via buffer_reference (GL_EXT_buffer_reference) if supported; fallback plan B: SSBO bindings. Chosen at first compile attempt; both implemented behind constexpr init-time probe is overkill — implement plan A, verify at init with a tiny self-test dispatch (readback memcmp), fall back to CPU globally if the self-test fails.

## CPU-side integration (upload_packaged)

- Threshold: levels belonging to textures with src_total >= 256 KB go GPU; smaller stay on the existing CPU path (they are 1% of storm bytes and carry most edge-case risk).
- GPU path per texture: build param table, one dispatch, then the SAME VkBufferImageCopy regions as today (buffer offsets unchanged — output goes to the same staging allocation).
- Barrier: after the dispatch and before the copies — vkCmdPipelineBarrier2 compute-shader-write → transfer-read on the staging buffer range (or whole buffer). One per texture; batch later if profitable.
- IMPORTANT memory-domain note: staging is HOST_COHERENT host-visible memory. GPU writes then GPU transfer reads stay inside the device domain — no host coherence issue because the CPU never reads the output anymore (except verify mode, which needs an invalidate or relies on coherent memory).
- Hash + sparse fingerprint: stay on CPU workers (read-only over the same source bytes) — unchanged semantics (hashbook, chk_serial, eparse_due). They must be decoupled from the fused deswizzle loop for GPU-path textures: run hash-only jobs.
- im.initialized ordering unchanged; end_render(7) already precedes.

## Verification protocol

1. Self-test at init: tiny synthetic buffer, known permutation, GPU dispatch, CPU memcmp. Failure → permanent CPU fallback + log.
2. RECOMP_DESWIZZLE_GPU_VERIFY=1: per texture, run CPU path into a scratch buffer AND GPU path into staging; memcmp; HLOG any mismatch with texture id/level; never ship-verify. Canon storm run must show zero mismatches.
3. Canon measurement: probe-storm replication; compare f-storm interval, tex_up_desw_ms (should collapse), bt_init_ms (should collapse by the desw portion), worst-2 sum vs control 358ms.
4. Boot smoke + 10min heavy gameplay soak for visual corruption.

## Risk register

- MoltenVK buffer-device-address writes to host memory: mitigated by init self-test + CPU fallback.
- Edge cases (small widths, npot rows, compressed 4x4 units): GPU only for >=256KB textures reduces exposure; verify mode must still pass 100%.
- Ordering: copies must see compute output — explicit barrier, no reliance on queue order alone (validator warning).
- Concurrent game rewrite of source during upload: same exposure as today (single-read not preserved by GPU path! CPU path copies each GOB once for consistency; GPU reads source directly — a concurrent rewrite can tear within a texture. Mitigation: identical practical exposure as before because eparse/hash verification detects change and resends; document in the residual register).

## Phasing (commit per phase)

- P0: shader + compile script + pipeline creation + init self-test behind RECOMP_DESWIZZLE_GPU (default off). No behavior change.
- P1: GPU path for textures >= threshold + barrier + hash decoupling + verify mode. Canon verify run.
- P2: perf measurement, tuning (dispatch shape, threshold), decision to default-enable.
- P3: review pass (external model), residual register, ship.

## P2 measured results (2026-12-19, canon probe-storm replication, M2 Pro 1080p)

All canon runs in work/perf/runs/ of the outer repo; analysis method: per-frame interval in trace.csv, frames 1750-1950 = storm window.

| run | config | storm worst frame | notes |
|---|---|---|---|
| probe-storm-20261219T163721Z | control (no GPU deswizzle) | 165.7 ms | baseline |
| deswpre3-20261219T225518Z | scalar shader + trickle, coverage-only imports | 141.2 ms | imports pre-created, memcpy transit |
| deswv3perf-20261219T232034Z | fast shader + trickle + memcpy transit | 181.8 ms | memcpy traffic inflates memory bandwidth |
| deswv4zc-20261219T232409Z | fast shader + trickle + zero-copy | **93.9 ms** | winner; storm frame out of top-2 |

Decisive measurements along the way:
- vkAllocateMemory ≈ 0.08 ms/MB pinned regardless of granularity (3074 MB one-shot = 253 ms, deswwhole): importing texture memory for a one-shot read never pays at demand time — hence pre-import trickle in idle frames.
- Scalar shader permute: 7.4 GB/s (ALU-bound per-byte division math) vs plain copy 79 GB/s — the vectorized uvec4 fast path (one thread per 16-byte granule, grid-stride) measures 43 GB/s (RECOMP_DESW_BENCH, init-time).
- memcpy-transit variant copies every texture byte an extra time through the memory system; during the storm the machine is bandwidth-saturated and the extra traffic costs more than the imports save — zero-copy won decisively and is the default; RECOMP_DESW_MEMCPY=1 forces the transit path (kept as fallback when imports are refused).

Verification evidence:
- Init self-test: 7 synthetic shapes byte-exact (mip tails with holes, compressed 4x4 units, cube multi-layer, npot rows, partial GOBs), sentinel-filled holes checked for stray writes — every launch.
- deswshipverify2-20261219T233123Z (RECOMP_DESWIZZLE_GPU=1 + VERIFY=1, zero-copy + fast shader + trickle): 200+ textures byte-exact vs CPU deswizzle, 0 VERIFY MISMATCH lines, 0 validation errors in console.
- Alignment gate: GPU path taken only when both src and dst base device addresses are 16-aligned ((srcda | dstda) & 15) == 0, else CPU fallback — required by buffer_reference_align=16 vector path.

## Owner decision 2026-12-19 (post-P3): default-enabled, opt-out, menu-configurable

The feature ships default-ON on macOS (off elsewhere pending the same evidence — the boot self-test keeps the CPU
fallback everywhere). `deswizzle_gpu` is a live setting in the in-game menu (Graphics page, French/English),
effective immediately per-upload — pipeline and self-test are built at boot regardless of the setting so the toggle
never waits. RECOMP_DESWIZZLE_GPU remains as a launch-time env override (now funneled through settings parsing like
the other RECOMP_* overrides: =0/1/true/false), no longer read directly by vk_render.

Deviations from the original architecture section (measured, then adopted):
- Thread granularity: spec said one thread per 64-byte row-chunk; implementation uses one thread per 16-byte output granule with a grid-stride loop (dispatch overflow impossible by construction). The uvec4 vector fast path covers levels with wbytes % 16 == 0 (almost all bytes); scalar per-byte replay covers narrow mip tails.
- Zero-copy inverted to default after measurement; transit-copy demoted to fallback.
- Pre-import trickle (pre_import_seed/pump, 2 windows/frame, 1.5 ms budget, never evicts for a speculative window) added — not in the original spec; motivated by the 8-17 ms vkAllocateMemory cost measured DURING storms vs <1 ms at idle.

## Residual register

- Concurrent rewrite of the source during upload can tear within a texture on the GPU path (the CPU path copied each GOB exactly once). Same practical exposure as before: eparse/hash verification detects change and resends. Accepted per risk register.
- Memory pinning cost: zero-copy imports whole texture pools on demand — canon run imports ~6.2 GB in 156 windows vs 0.6 GB in control. Pages are the game's own texture data (resident anyway), but pinning removes them from the compressible/swappable set. Eviction under budget pressure handles correctness (imports_evinces); on 16 GB machines with memory_saver the trickle stops at budget and never evicts useful windows for speculative ones. No eviction churn observed on the test machine.
- Load-phase worst frame slightly worse with trickle (+5 ms class) — the pump budget is 1.5 ms/frame but import syscalls occasionally exceed it; acceptable against −72 ms on the storm worst.
- Verify mode is dev-only and roughly doubles upload CPU cost (runs both paths + memcmp) — never enable in ship.

## P3 review outcomes (external adversarial review, gpt-6.2-sol, 2026-12-19)

3 criticals, 6 majors reviewed; disposition:

FIXED before ship:
- [C] Shadow-mirror descriptor clobber: the tw_site instrumentation edit had de-dented tex_write(9,...) out of its `if (k == 1)` guard — binding 9 overwritten by every texture view, rendering broken even with the feature OFF. Restored both statements inside the guard. (Also proves: guard assertions on indentation-sensitive edit sites are worthless — review the diff, not the intent.)
- [C] Windows/Linux compilation broken: forward declarations under __APPLE__ but definitions/calls unconditional. Declarations moved outside the guard.
- [C-in-part] RECOMP_DESW_MEMCPY=1 now forces the transit copy ALWAYS (previously short-circuited by already-imported memory, silently voiding the snapshot guarantee the mode exists for).
- [M] Speculative pre-import windows stamped oldest-first for eviction (previously freshly-stamped, so pressure evicted useful windows first); trickle gated on desw_pret() — it no longer pins memory when the feature is off.
- [M] vkBindBufferMemory result checked in import_range (bind failure published a live import before); device-address failure also destroys the import.
- [M] Benchmark re-recording: vkResetCommandBuffer added to the loader and used per iteration; pool creation gains RESET_COMMAND_BUFFER_BIT.
- [M] st_src transit lease no longer leaks when the buffer yields no device address.

TRIED-AND-REJECTED as defects (verified safe):
- Verify-staging recycle race: sweep and recycle share one completion watermark inside free_done_staging(); nothing recycles between them, and slot staging waits a full extra frame. Not a defect.
- In-flight eviction: retire_import defers destruction to timeline completion — GPU never reads freed memory.

DOCUMENTED as residual risk (not fixed):
- [C2, CLOSED 2026-12-20 — post-completion rehash shipped] Zero-copy source consistency: workers hash guest memory BEFORE the GPU dispatch executes; a concurrent game rewrite that restores original content would leave a corrupt texture cached permanently (hash matches, content doesn't). Mitigation now live and default-on (RECOMP_DESW_REHASH=0 disables): every zero-copy upload registers (serial, addr, src_bytes, eparse, up_frame, object identity); when the submission completes on the timeline watermark — the GPU provably no longer reads the source — the sparse fingerprint is re-read (4 KB granularity, the same cost class as the upload-time sample) and compared. Mismatch: `im.initialized = false`, the texture re-uploads from certain content at next use (the same self-healing primitive as the periodic usage recheck), counters + HLOG. Guards: object identity revalidated against g.images without dereferencing, up_frame/eparse unchanged, mem_valid. Non-vacuity evidence: rehash-proofoflife-20261220T035320Z canon run — 200+ zero-copy textures registered/completed/compared during the storm, 0 skipped/invalidated/fatal, scene accept. Remaining honest residual, documented: the rehash is SPARSE — a partial rewrite confined to unsampled spans inside the ~1-frame in-flight window still escapes; RECOMP_DESW_MEMCPY=1 remains the fully race-free escape (copies are the snapshot). No occurrence of the race itself in any soak or canon run.
- Verify readback has no explicit compute→host barrier: correct per Vulkan strict reading, but verify mode is dev-only, the platform is unified-memory coherent, and the oracle demonstrably caught real mismatches during development (non-vacuous in practice).
- 256-thread workgroup: Vulkan floor is 128 — a device incapable of 256 fails pipeline creation → self-test fails → CPU fallback. Self-healing; MoltenVK always supports 256+.
- Staging buffers always carry STORAGE_BUFFER_BIT|SHADER_DEVICE_ADDRESS_BIT usage even when the feature is off: zero cost on supported platforms; allocation-failure fallback path theoretical.
- Trickle queue boundedness: per-seed cap 96 windows, anti-dup by base; stale entries skip the time budget — worst case a few ms of idle-frame work, never memory correctness.

## Step-4 soak results (deswsoak-20261219T233332Z, 620 s continuous, ship config)

36585 frames, zero validation/fatal/mismatch lines in console; visual oracle clean (screenshot mid-run, no corruption); only 2 frames >100 ms in ten minutes (boot warmup f27 147 ms — config-independent — and storm f1773 136 ms); after frame 20000 worst 23.1 ms, mean 16.7 (locked 60). Imports plateaued at 6162 MB by the storm and never grew again — no growth spiral, no refusals, no evictions needed on the 32 GB test machine. Storm-frame variance across runs: 93.9-136 ms vs control 165.7.
