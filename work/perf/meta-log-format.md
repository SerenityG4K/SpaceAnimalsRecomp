# meta.log wire format and production contract

P1-T5c E3 producer/consumer contract for the per-present extent-metadata stream required by
`work/perf/p1-t5c-followup-design.md` §8.3. This document is written before the runtime
implementation it pins. The stream is evidence, not a verdict: the analyzer recomputes the
Appendix-A typed-triple and pure-halving-chain discriminant independently for every frame.

Fail-closed rule: when the stream, identity evidence, generation evidence, ordinal evidence,
or encoding is in doubt, the consumer reports INVALID/unproven. It never repairs, interpolates,
coerces, or guesses.

## 1. Recon findings — concrete production semantics

### 1.1 The scene-target typed triple

In this runtime the typed triple is the attachment tuple consumed by one dynamic render pass:

| role | NVN state field | required NVN format | Vulkan mapping in `vk_render.cpp` |
|---|---|---:|---|
| `rt0` | color attachment index 0, `GfxState.rt[0]` | 63 | `VK_FORMAT_B10G11R11_UFLOAT_PACK32` |
| `rt1` | color attachment index 1, `GfxState.rt[1]` | 19 | `VK_FORMAT_R16G16_SNORM` |
| `prof` | depth attachment, `GfxState.depth` | 54 | `VK_FORMAT_D32_SFLOAT_S8_UINT` |

The authoritative consumption point is `draw_verrouille` in `vk_render.cpp`: NVN object keys
have already been resolved to `Image*`, compressed/unusable color attachments have already been
dropped, and a new dynamic pass is opened at `vkCmdBeginRendering` when the 18-word render-target
key changes. Recording at pass begin records what the Vulkan pass actually consumes, not merely
what the NVN state last named. A pass that stays open across several draws is one consumption
event; a pass closed and reopened by a hazard or target-key change is a new event because the
attachments are consumed again.

Color roles above index 1 are outside the discriminant. Attachments whose formats are not the
three required formats do not satisfy the corresponding typed role. In particular `rt0/f56` is
outside the triple test even when co-bound.

### 1.2 Object identity and source extents

`s.rt[i]` and `s.depth` are already canonical recomp-internal object keys: `nvn::obj_key` is
`(1<<63)|object-id` for initialized NVN objects whose identity is stored in the object, with the
guest object address as the runtime's own fallback identity. These keys are the required
identity-by-value; they are not host pointers.

An `Image` carries the exact source metadata needed by the discriminant: `nvnfmt`, mip-zero
physical extent `w×h`, `levels`, `layers`, and target. The pass also consumes a view level/layer
(`rt_level/rt_layer`, `depth_level/depth_layer`). The effective consumed extent on each axis is:

```text
max(1, mip0_extent >> view_level)
```

The recorded extents are physical Vulkan-image extents. If shadow scaling is enabled, a scaled
image is therefore represented at the extent actually consumed and raster-readable, not at the
logical guest extent. The frozen validation rows use native scale; no row-4 semantic depends on
shadow scaling.

### 1.3 The pure halving chain

The chain is the ordered `rt0/f63` sequence within one submission generation. The frozen topology
is exactly the Appendix-A topology:

```text
down  /4, /8, /16, /32, /64
then up /32, /16, /8, /4, /2
```

using integer truncation. A qualifying chain is a contiguous 10-element window in production
order: the first five elements strictly decrease on both axes and elements five through ten
strictly increase on both axes, with the /64 element shared as the turning point. The integer
root interval is intersected per axis as in `work/perf/t5b-appendixA.py` lines 96–143. Clamp/dup
prefix elements may exist; they are scanned as possible window prefixes but do not redefine the
topology.

The observed golden population around f6500 includes full-scene triples, smaller coherent
offscreen triples, and one pure chain. Redundant correct triples are therefore normal evidence:
a mutation that hits only one triple is not a valid negative fixture, because the surviving
redundant triples would still satisfy the frame.

### 1.4 The submission producing a present

`nvnQueueSubmitCommands` enqueues each resolved command-list vector separately with
`gpu_submit(list)`. `nvn_gpu.cpp` executes each resulting `Cmds` queue item on the GPU thread by
calling:

```cpp
nvn_execute(*ops, g_exec_presents + 1)
```

Thus one `nvn_execute` invocation is one executable command-list batch — the same submission
granularity as the existing `sNN` render-target capture inventory. The frame ordinal is
structural: all batches for frame `N` are executed after `Present(N-1)` and before `Present(N)`
in strict FIFO order. No command batch from another frame can interleave within that interval.

The present consumes the accumulated output of those batches when `vkr::present(texkey, frame,
crop, ss)` runs on the same GPU thread. `frame` is the same ordinal space used by `state.log`
and by swapchain captures.

### 1.5 Existing counters and why a new one is required

No existing counter is the required submission generation:

- `g_exec_presents` is the executed-present ordinal used for frame attribution; it advances once
  per present, not once per command-list batch.
- `g.pass_serial` numbers dynamic render passes, not submissions, and can advance several times
  inside one batch.
- Vulkan submission serials count `vkQueueSubmit` calls. The renderer may batch, split, flush,
  or omit those for reasons unrelated to the game command-list production order.
- RT capture `nsub` is diagnostic state local to snapshot emission and is not available at the
  present hook.

The generation counter is therefore a new GPU-thread counter defined in §3.

## 2. Stream activation and file naming

The stream is UTF-8 JSONL, one line per executed present, flushed every line so a killed run does
not silently lose its tail. It contains no raster payload.

Primary frozen-row control:

```text
RECOMP_EXTENT_METADATA=1       # write meta.log in the process current directory
RECOMP_EXTENT_METADATA=<path>  # write exactly <path>
RECOMP_EXTENT_METADATA absent, empty, or 0 disables the stream
```

Diagnostic override, following the assignment's naming example:

```text
RECOMP_META_LOG=1 or <path>
```

If `RECOMP_META_LOG` is present and nonzero it enables the stream and takes precedence over the
path in `RECOMP_EXTENT_METADATA`. This override is not used by the frozen roster; row 1/2/4/24
invocations need only `RECOMP_EXTENT_METADATA=1`.

## 3. Generation stamping

`submission_generation` starts at zero and increments exactly once at entry to each GPU-thread
`nvn_execute` invocation, before any operation in that command-list batch is translated or
executed. Empty batches and batches with no relevant render pass increment it too. Presents do
not increment it.

This satisfies the contract structurally:

- production order is generation order, because `nvn_execute` has only one call site and that
  call site is the FIFO GPU thread;
- duplicate generation groups in one frame or in the stream are positive corruption;
- gaps between generation numbers of *recorded* pass groups are normal, because empty or
  irrelevant batches still consume generations;
- the per-frame batch count closes those gaps exactly: all generations attributed to a frame are
  contiguous, even when only some of them contain relevant pass evidence;
- repeated object identity tuples across advancing generations are legitimate target reuse. The
  discriminator is the recomputed triple/chain validity, never tuple freshness.

If a frame's identities change while its recorded generation does not advance, the consumer must
reject fail-closed. Conversely, generation advance with unchanged identities is valid reuse.

## 4. JSONL wire format v1

Line 1 is exactly one header object:

```json
{"version":1,"stream":"extent-meta"}
```

Every following line is exactly one frame record. Example, whitespace shown only for exposition
(the producer emits no extra whitespace):

```json
{"f":6500,"us":530227272634,"vb":221354025,"em":7,"ev":[3,0,18],"gg":[65010,10],"ids":[[1,"800000000000002a",63,3440,1440],[2,"800000000000002b",19,3440,1440],[3,"800000000000002c",54,3440,1440],[4,"800000000000002d",63,860,360]],"rt":[[2,[[7,1,2,3],[1,4]]],[3,[[1,5],[1,6]]]]}
```

### 4.1 Frame-record fields

Records carry exactly these keys:

| field | meaning |
|---|---|
| `f` | positive carried frame ordinal of the executed present; same ordinal space as captures and `state.log` |
| `us` | non-negative host `steady_clock` timestamp in microseconds at present entry; monotonic, epoch unspecified |
| `vb` | non-negative virtual-vblank target tick, mirrored as specified in §7 |
| `em` | carried state-sample bitmask from the `StateSample` in the present queue item |
| `ev` | carried end sample array of length `StateSample.n`, entries u32 or `null`; or `null` when no sample was carried/configured |
| `gg` | exactly `[last,nb]`; see below |
| `ids` | array of newly first-referenced immutable identity definitions, possibly empty |
| `rt` | array of generation groups in first-production order, possibly empty |

`gg=[last,nb]`:

- `nb` is the number of `nvn_execute` command-list batches attributed to frame `f`;
- `last` is the absolute generation of the final such batch when `nb>0`;
- when `nb>0`, `first = last - nb + 1` exactly, because generation increments once per batch and
  batches of a frame are contiguous;
- when `nb=0`, no first generation exists. `last` is the current counter value at present execution
  (possibly zero). A scene-certification frame with `nb=0` is invalid coverage/evidence, never a
  pass.

### 4.2 Identity interning

Each `ids` entry is exactly:

```json
[sid,"keyhex",nvnfmt,w,h]
```

- `sid` is a positive stream-local integer, assigned monotonically from 1 and never reused;
- `keyhex` is the exact `nvn::obj_key` value in lowercase hex without `0x` or padding requirements;
- `nvnfmt` is the exact NVN format number;
- `w,h` are positive physical mip-zero extents;
- the tuple `(keyhex,nvnfmt,w,h)` is immutable for a given `sid`.

If the same key is consumed again with the same format/extents, the same `sid` is reused. If the
same key is consumed with different format or extents, that is a new object incarnation and gets a
new `sid`; both definitions remain in the stream. A frame may reference only `sid`s defined in its
own `ids` array or in an earlier record. Undefined references, duplicate `sid` definitions,
redefinition of a `sid`, malformed keys, nonpositive extents, or duplicate definitions of the same
`(keyhex,nvnfmt,w,h)` under different `sid`s are corruption.

`ids` appears before `rt` in the serialized object so every first-use definition textually precedes
its references within the frame record.

### 4.3 Generation groups and pass events

Each `rt` element is exactly:

```json
[dg,events]
```

- `dg` is a zero-based generation offset. The absolute generation is
  `last - nb + 1 + dg` (`nb` must be positive);
- `dg` must be in `[0,nb-1]`; generation groups are ordered by increasing `dg` and may not repeat;
- `events` is a nonempty array of pass events in production order within that generation.

A pass event is recorded once per dynamic render-pass begin when at least one of the three role
positions (`rt0`, `rt1`, `prof`) actually consumed has NVN format 63, 19, or 54. When recorded,
the event carries all three role positions actually consumed by that pass, including wrong-format
or partially missing members. This is deliberate: the analyzer, not the producer, decides whether
the typed triple agrees.

Each event is a positional array:

```text
[m, ids..., view?]
```

- `m` is the attachment-presence mask: bit 0 (`1`) = `rt0`, bit 1 (`2`) = `rt1`, bit 2 (`4`) =
  `prof`. `m` is in `1..7`; no other bits are valid.
- Exactly `popcount(m)` positive `sid` integers follow, in fixed role order `rt0`, `rt1`, `prof`,
  omitting absent roles.
- `view` is present only when nonzero. Its presence is unambiguous because the number of identity
  fields is fixed by `m`. When absent it means zero.

Examples:

```json
[7,1,2,3]       // rt0 sid 1, rt1 sid 2, prof sid 3, view zero
[1,4]           // rt0-only chain event, sid 4, view zero
[1,4,16]        // rt0-only, sid 4, view bitfield 16
[5,9,3]         // rt0 sid 9 + prof sid 3, rt1 absent, view zero
```

`view` bit layout:

| bits | field |
|---|---|
| 0–3 | `rt0` mip level |
| 4–7 | `rt1` mip level |
| 8–11 | `prof` mip level |
| 12–27 | `rt0` layer |
| 28–43 | `rt1` layer |
| 44–59 | `prof` layer |
| 63 | view-overflow marker (set only if a level/layer cannot be represented; invalid evidence) |

Levels above 15 or layers above 65535 cannot be represented losslessly; the producer sets bit 63
and the consumer rejects the frame fail-closed. Bits not named here are zero.

### 4.4 Strict encoding and consumer invariants

The JSON is strict for consumer purposes: no duplicate object keys, no blank lines, exact key
sets, exact positional shapes, integers in range, lowercase hex identity keys without `0x`.
Malformed JSON or shape drift is corruption evidence, not something to normalize away.

Required stream invariants:

1. ordinals start at frame 1 and increase by exactly one per emitted record; gaps, duplicates,
   and nonmonotonic ordinals are corruption;
2. generation groups expand to unique absolute generations in nondecreasing production order;
   duplicates are corruption, while gaps caused by empty/irrelevant batches are explained by `gg`;
3. every referenced `sid` is defined before use;
4. effective extents are recomputed from interned mip-zero extents plus event view fields — never
   trusted from a cached verdict;
5. a typed triple exists only when one pass event has all three roles, their formats are exactly
   63/19/54 in role order, and their three effective extents agree;
6. `rt0/f63` events in each generation, in event order, are the chain input; the contiguous
   10-event pure-halving topology and integer interval intersection are exactly Appendix A;
7. exactly one distinct typed-triple extent compatible with the qualifying chain(s) may resolve a
   frame. Missing triples/chains, competing compatible extents, disagreeing chains, ambiguous
   candidates, or scratch/offscreen-only tuples are invalid for certification;
8. any mutation of the stream that removes or reorders records is corruption, never a hole to be
   averaged over.

## 5. Row-4 mutation fixtures

The mutation fixtures are metadata-plane validation injections. They do not alter Vulkan rendering
or raster output: row 4 validates that the evidence stream and its consumer reject corrupted or
non-scene evidence fail-closed, while the independent raster sample windows remain outside the
mutation windows. Each injection is scoped to whole frame ordinals and is reversible by construction
because it is applied only to the serialized evidence copy of that frame; no renderer state or
interned identity is rewritten.

Window syntax follows the established mutation-window convention, but each fixture carries its own
window so row 4 can place disjoint windows:

```text
RECOMP_MUTATE_META_WRONG_ROLE=N+K
RECOMP_MUTATE_META_WRONG_SIZE=N+K
RECOMP_MUTATE_META_SCRATCH=N+K
RECOMP_MUTATE_META_SUPPRESS=N+K
```

`N` is the first frame ordinal and `K` the positive count; active ordinals are `N..N+K-1`.
Omitting `+K` means `K=1`. These are not rate knobs. Fixture windows should be pairwise disjoint
and outside every raster sample window. If they overlap anyway, application order is deterministic
(wrong-role, then wrong-size, then scratch), and suppression always determines whether a line is
written; overlapping windows are not a valid row-4 configuration.

### 5.1 Wrong-role attachment injected

Variable: `RECOMP_MUTATE_META_WRONG_ROLE=N+K`.

For every internally valid exact typed-triple pass event in each active frame, swap the `rt0` and
`rt1` identity references and their corresponding view subfields in the emitted copy. The pass still
reports three co-consumed attachments, but role `rt0` now references the object whose interned format
is 19 and role `rt1` references the object whose interned format is 63. No valid typed triple remains
in the frame. The generation numbers are unchanged, so the mutation is reflected at exactly the
generations whose pass evidence was mutated.

Redundant triple events are all mutated deliberately: the natural frame population contains redundant
correct triples, and mutating only one would not test fail-closed rejection.

### 5.2 Format-family member at wrong size

Variable: `RECOMP_MUTATE_META_WRONG_SIZE=N+K`.

For every internally valid exact typed-triple pass event in each active frame, replace its `rt0`
identity and `rt0` view subfields with the first `rt0/f63` pass-event member in the same frame whose
effective extent differs from that triple's own extent. The substituted object remains in the same
format family (`f63`) but at a wrong size, so the triple's three source extents disagree. Candidate
selection is made from the unmutated frame evidence, so substitutions do not cascade within the
frame.

If no differently sized `rt0/f63` member exists in a frame, the fixture cannot fire there. That is
a scenario/windowing failure and must be visible as missing mutation evidence, never hidden by
fabricating an object. The row-4 windows must be pinned where the halving-chain population exists.

### 5.3 Forced scratch-target substitution

Variable: `RECOMP_MUTATE_META_SCRATCH=N+K`.

Using only unmutated same-frame evidence:

1. compute the internally valid exact typed-triple events and their agreeing extents;
2. take the maximum-area extent as the scene extent (first in production order on ties);
3. choose the first valid typed-triple event with a different agreeing extent as the scratch/offscreen
   donor;
4. overwrite every valid typed-triple event in the frame with the donor's three identity references
   and complete view bitfield.

The result is a coherent typed triple — it is not merely a wrong-size member — but it is the
offscreen/scratch tuple rather than the scene tuple supported by the pure halving chain. Since the
large scene tuple no longer exists in the emitted frame evidence, no chain-compatible scene extent
remains and the consumer must reject the frame. Generations are unchanged.

If no distinct coherent offscreen tuple exists in a frame, the fixture cannot fire there. This is a
pinned-population precondition, not a license to synthesize identities. T5b's validated gameplay
population contains smaller coherent triples (for example 306×265 at the 1440 capture window), so
row-4 windows must be placed in validated gameplay segments.

### 5.4 Metadata-write suppression

Variable: `RECOMP_MUTATE_META_SUPPRESS=N+K`.

For each active frame ordinal, do not write the frame record at all. Interned identity definitions
remain interned and may be emitted at a later first surviving reference; the suppressed frames leave
an exact ordinal hole. The consumer must reject the gap fail-closed. This fixture tests the ordinal
and custody fences rather than the triple discriminant.

## 6. Size and overhead posture

Interning keeps stable object identity cost out of the steady-state per-frame records. A gameplay
record normally carries: the present/state header fields, `gg`, zero or few new identity definitions,
roughly three full-size triple events, roughly two smaller triple events, and roughly ten chain-level
`rt0` events spread over a small number of generation groups. Expected steady-state size is about
180–350 bytes/frame depending on the number and width of configured state variables, with larger
records only when new object incarnations are first interned. This is within the assignment's
150–400 byte/frame target and preserves the design's order-of-magnitude cost posture; there is no
raster payload and no GPU synchronization beyond the existing present path.

## 7. Virtual-vblank mirror — semantic limitation

The authoritative `vb` value is computed in `nvn_gpu.cpp` immediately before `state_log_present`
using `rt_cntvct()`, `vi_vblank_period()`, and the GPU-thread monotonic `g_last_vb` clamp. E3 may
not edit `nvn_gpu.cpp`, and the already-committed carriage seam carries only `StateSample`, not `vb`.
The metadata producer therefore mirrors the same formula in `vkr::present` with its own monotonic
last-target clamp.

To avoid perturbing the oracle clock, the mirror does not blindly call `rt_cntvct()` under
`RECOMP_VIRTUAL_CLOCK_HZ`: in non-pure virtual-clock mode every such read consumes a micro-step.
It uses the non-consuming `rt_vclock_frames()` boundary count and the bounded micro-step range. When
the whole possible range has one vblank quotient — in particular the frozen row configuration where
virtual-clock Hz equals the display refresh period — the mirrored target is exact without consuming
a micro-step. Only a range that straddles a vblank boundary falls back to a real `rt_cntvct()` read;
outside the frozen matching-rate configuration, or after a virtual-clock escape-hatch event, a rare
one-period difference from the authoritative `state.log` value is possible.

This is a **SEMANTIC LIMITATION**, not a silent deviation: `state.log` remains the authoritative
vblank evidence stream and shares the same frame ordinal. The metadata mirror is also later in the
present path than the authoritative read. Even in the frozen matching-rate/pure-clock case, a
game-thread virtual-frame boundary can land between those two reads; because the carriage seam does
not carry `vb`, that ordering race can produce a one-period difference without any stream corruption.
Row validation should therefore compare `meta.log.vb` against `state.log.vb` at all sampled/joined
frames, but exact equality is qualified evidence, not a guaranteed invariant: any disagreement
outside the documented boundary-ordering, mismatched-rate, or escape-hatch cases invalidates the
metadata stream qualification.

## 8. Implementation boundary

The implementation may edit only:

- `recomp/runtime/os/vk_render.cpp`
- `recomp/runtime/os/vk_render.h`
- `recomp/runtime/os/nvn_exec.cpp`
- `recomp/runtime/os/nvn_exec.h`

`nvn_gpu.cpp` and `hle_gfx.cpp` remain outside this workstream's custody. The format above is the
pinned producer/consumer contract; any implementation inability to meet it must be reported as a
DESIGN DEVIATION before row 4 is allowed to consume the stream.
