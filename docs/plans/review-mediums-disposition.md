# Review mediums disposition — sol62-review-shipwin.md items 6–12, 14–15

Triaged 2026-12-19 after the highs batch (`b42fb86`). None of these are observed user-facing defects;
each is latent, conditional, or a measurement-harness semantic. Deliberate disposition below — the
default-on merge and pacer are owner-verified shipping wins, so unobserved latent correctness items
are documented here rather than rashly patched into a verified-good state.

## Shipped with the highs batch

- **#13 (per-frame vshazsum logging)** — fixed in `b42fb86`: now opt-in via `RECOMP_HAZ_SUMMARY`.

## Recommended small fixes (safe, contained — batch candidates)

- **#9 parse defects only** — `atof` accepts numeric prefixes; `inf`/absurd cap periods accepted.
  Harden env parsing for the frame cap (strict strtod + finite+positive+sanity-bounded check).
  The clock-semantics part of #9 (earliest-return, not shared simulation clock) is a *design
  characteristic*, not a defect: owner-verified 60fps gameplay in practice. Do not redesign.
- **#6 + #10 (scale opt-in copies/atlas subregions)** — contained in the experimental
  RECOMP_SHADOW_SCALE path; fix when that feature is next actively developed.
- **#12 scanner test coverage** — test-only gap; extend the suite to cover the production mapper.

## Documented, deliberately not "fixed"

- **#8 frame-key indexing** — input-replay harness semantics: key tagged N is published inside the
  Nth present, so `0:A,1:-A` never produces a pressed guest sample. Harness authors must write keys
  meaning *after presentation N* (hold ≥ 2 frames for reliable samples). This is now part of harness
  folklore; changing the indexing would invalidate every existing canon keyscript's meaning.
- **#11 fragment-visibility evidence gap** — a research/verification item, not a defect: current
  diagnostics cannot *prove* default merging preserves fragment visibility in all cases. The practical
  evidence (owner-visual confirmation, oracle lanes) supports the merge; a stronger proof would need
  a dedicated study. Parked unless a visual regression report ever implicates it.

## Delicate, latent — fix only with dedicated care (NOT in a batch)

- **#7 precise scanner proves wrong texture slot** — `bounded_const` treats `UMin(constant,
  anything-unresolved)` as the constant. Confirmed by constructed counterexample; **never observed in
  the shipped shader corpus**. If it ever fires, the merge could suppress a needed split (visual
  defect). The scanner is the correctness backbone of the default-on merge — a wrong "fix" here is
  worse than the latent defect. If undertaken: conservative tightening (treat UMin with unresolved
  operand as *unknown* → shader goes wide-open, i.e. safe direction), plus corpus re-verification
  that no shipped shader changes classification. Wide-open is the safe degradation: it merely
  declines to merge.

## Low priority noise

- **#14 menu does not reflect the E-41 interlock** — UX mismatch, cosmetic.
- **#15 warm-cache marker omits scale** — no stale reuse proven; scale is opt-in experimental.
