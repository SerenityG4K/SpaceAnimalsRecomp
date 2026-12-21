# P1 Execution Runbook — long-horizon orchestration with adversarial revision loops

**Status:** OWNER-SETTLED 2026-12-21 — all five embedded decisions (OQ-1..OQ-5) resolved by Fabrizio,
remaining sections (§4 ledger protocol, §7 sequencing, §8 stall rules) settled as written. This
runbook is the execution contract for P1. **Parent artifacts:** `docs/plans/specs/phase-p1-spec.md`
(SETTLED v2), `docs/plans/subplans/p1-subplan.md` (SETTLED, task inventory T1–T13 unchanged).
Where this document and the subplan conflict, the subplan wins until the owner says otherwise.

---

## 1. Execution resources and hard constraints (SETTLED practice, restated)

| Constraint | Consequence for scheduling |
|---|---|
| **NEVER parallel probes** — one `recomp_main` at a time | Probe time is the scarce serial resource; the runbook budgets it explicitly (§6) |
| **NEVER rebuild while a probe runs** | Build windows are scheduled between probe windows, never concurrent |
| lane-a probe ≈ 4.5 min · lane-b similar · lane-c soak 3 min | Full A+B+C gate ≈ 15–20 min serial wall time including evaluation |
| Measurement protocol T17: alternating A/B arms, repetitions mandatory (bistable regime — single runs are luck) | Every quantitative claim costs 4–10 probe runs; cheap tasks are the ones that are pure code |
| KK spike timebox ½ day TOTAL including acquisition (SETTLED in subplan) — enforcement per OQ-5: at the timebox, escalation consult, not mechanical stop | The clock starts at T1, not at first boot attempt |
| Oracle machine-local: noise table + golden live in `work/perf/golden`, not the repo | Verdict artifacts must cite noise-table vintage + golden freeze hash |

## 2. The revision loop (core of this runbook)

### 2.1 Channels and their honest strengths

| Channel | What it is | Strength | Cost/latency | Failure mode to design around |
|---|---|---|---|---|
| **agy** (Antigravity, Herdr pane) | Read-only adversarial audit with exact provenance (file sha256, commit refs) — evidence: `agy-review-wave2.md` found real defects in oracle.py | Fast, interactive, can be re-questioned mid-review | Minutes; free | Availability is a runtime fact — pane may be dead/occupied; quality varies with brief precision |
| **sol 6.2** (advisory model) | Written adversarial review of design/evidence — evidence: `sol62-review-hitchfix-suppositions.md` correctly split symptom from root cause | Strongest reasoning available; best at logic-gap and fallacy hunting | API-costed per call; async | Not interactive; one shot per brief — the brief must carry everything |

`OWNER-RESOLVED — Fabrizio 2026-12-21 (OQ-1)`: **sol 6.2 is the primary channel for all review
rounds** — in-flight, boundary, and design reviews alike. **agy is the fallback when the sol usage
quota is depleted or near depletion, and the loop reverts to sol when the quota resets.**
Operational consequence: the executor tracks sol quota state per review round — quota-exhaustion
signals (provider 429/insufficient-quota errors, or quota-check failure) flip the channel to agy
with the flip recorded in the review file's provenance; a cheap sol probe (small review question)
tests reset before reverting. If BOTH are unavailable, the loop does not silently degrade: the task
is marked `review-pending` in the ledger and may not be cited as evidence by later tasks until
reviewed. (Implementation work may continue — evidence citation may not.)

### 2.2 Review brief contract (both channels)

Every review request ships: (a) exact provenance — commit, file sha256s, run directory names; (b) the
settled constraints it must not re-litigate (owner decisions quoted verbatim); (c) the specific
questions asked — never "review this" open-endedly; (d) pointers to raw evidence, not summaries of
summaries. Reviews land as dated files in `work/perf/` named `<channel>-review-p1-<task>-<date>.md`.

### 2.3 Triage discipline (SETTLED practice from the advisory-triage runbook, restated)

1. Staleness first — grep current file state for every claim before acting; verdict per finding:
   valid / stale / partly-valid / wrong.
2. Checkable factual claims verified against primary sources before entering any doc.
3. Process-violation findings outrank nits. Findings about *our own reporting accuracy* get maximum
   seriousness — re-verify before defending.
4. Integration in one coordinated pass, recorded in the artifact's changelog — including retractions
   of our own prior claims.
5. **No advisory ever closes an owner decision.** Advisory-derived design changes are labeled
   proposals until the owner settles them.

## 3. Task-by-task orchestration matrix

Legend — Oracle demand: `none` (no rendering-behavior change), `lane-a` (behavior-neutral proof),
`A+B` (rendering-path change — regression check), `A+B+C` (full gate). Review channel per OQ-1
settlement: **sol 6.2 primary on every task, no exceptions** (OWNER-RESOLVED OQ-2 2026-12-21 —
every high-level task T1–T13 gets an adversarial round; agy substitutes on quota depletion per OQ-1).
Measurement tasks are no exception: their numbers-in-tables verdicts get reviewed too — the cheap
rounds are the price of never trusting self-verdicts.

### WS1 — KosmicKrisp spike (½ day hard cap, clock starts at T1)

| Task | Executor shape | Oracle | Review loop | Ledger artifact |
|---|---|---|---|---|
| T1 KK acquisition + inventory | Pure download/inventory — zero probes | none | **sol** | E-entry: KK inventory facts (binary shape, conformance evidence) |
| T2 Feature-coverage matrix | Small probe binary or in-game diagnostic — no game probes | none | **sol** — the predicted-gaps table is a falsifiable artifact, prime review target | E-entry: coverage matrix with per-feature provenance |
| T3 Loader seam refactor | Code + one lane-a behavior-neutral proof | lane-a | **sol** — this is P4-RHI groundwork; design review BEFORE implementation + diff audit after | E-entry: behavior-neutral proof (lane-a green, binary-identical golden compatibility) |
| T4 KK bring-up ladder | Headless→clear→boot; each rung documented | lane-a sanity at boot rung (per subplan) | **sol** — failure-surface interpretation at whichever rung fails | E-entry: exact failure surface per rung |
| T5 KK accept/fallback decision | Verdict document | lane-a on KK if PASS-candidate | **sol** — the verdict itself; accept/reject is owner-facing either way | `work/perf/kk-verdict.md` or `kk-infeasibility.md`; ledger gate row |

### WS2 — fif3 validation (parallel with WS1; pure probe time)

| Task | Executor shape | Oracle | Review loop | Ledger artifact |
|---|---|---|---|---|
| T6 fif3 vs fif3-ref alternating arms | 6–10 probes serial (~1 hr) | none (measurement only) | **sol** | `work/perf/p1-fif3-verdict.md` |
| T7 sq0 retest under fixed schema | shares T6 probe windows where combinable | none | **sol** (batched with T6 one round — same evidence base) | E-entry folded into fif3 verdict |

### WS3 — Submission lanes (the core surgery)

| Task | Executor shape | Oracle | Review loop | Ledger artifact |
|---|---|---|---|---|
| T8 Lane A: bounded in-flight | **Design doc FIRST (½–1 page) → sol review → implement**; K=2/3/4 tuning arms = 6–9 probes | **A+B+C before adoption** | **sol design + sol diff** — design review BEFORE implementation, diff audit after (two rounds; this lane touches wait/fence ordering, the deadlock-risk surface) | E-entry: enqueue_wait boundedness + no translate/record regression, per-K numbers |
| T9 Lane B: fewer submits | Inventory first (pure analysis), then arms | **A+B+C before adoption** | **sol** — the inventory of which submits must stay separate is a falsifiable audit artifact, plus design review if the merge shape is non-obvious | E-entry: submit_count AND end-to-end totals (the pinned failure mode — fewer submits ≠ less cost — must be answered explicitly) |
| T10 Lane C: async/prefill | Extends g.async — read it first | **A+B+C before adoption** | **sol design review** — the honesty constraint (async moves cost, never removes it) makes self-deception the main risk; external review is the countermeasure | E-entry: totals across translate+record+submit, never the moved column alone |
| T11 Deadlock-freedom proof | Argument + stress probe | none beyond adoption gates | **sol** — proofs of negative properties are exactly where adversarial review pays most | E-entry: the proof text + stress evidence |

### WS4 — Acceptance

| Task | Executor shape | Oracle | Review loop | Ledger artifact |
|---|---|---|---|---|
| T12 Combination arms + verdict | 8–12 probes serial (~1.5 hr) | lanes as measurement requires | **sol** — the P1 verdict is the phase artifact; it feeds P4 scale decisions | `work/perf/p1-verdict.md`; ledger gate row updated |
| T13 Oracle gates on adopted combination | A+B+C serial (~20 min) | **A+B+C full** | **sol** — the review audits gate-provenance and verdict interpretation, not the oracle itself | E-entry: gate greens with provenance hashes |

## 4. Ledger integration protocol (OWNER-SETTLED 2026-12-21)

The correctness-performance-ledger.md stays the single evidence index:

1. **Every task close-out lands one E-entry** the same day: claim, evidence pointer (run dir /
   verdict file), VERIFIED or UNVERIFIED status, noise-table/golden vintage where measurement-dependent.
2. **No entry is written VERIFIED before its review loop completes** (where the matrix assigns one).
   Unreviewed results enter as UNVERIFIED with `review-pending` — visible, honest, citable-with-caveat.
3. The ledger's gate board gets a P1 row per WS gate, not per task — gates are WS-level.
4. Review waves themselves are ledgered as evidence artifacts (negative knowledge included: a review
   that finds nothing is still recorded — silence otherwise looks like absence of review).

## 5. Oracle cadence — OWNER-RESOLVED OQ-3 2026-12-21: HEAVY

**Full A+B+C at every lane adoption, not just at T13.** The owner chose maximum rigor over probe
cost: lane adoptions (T8/T9/T10) each gate on the full oracle before the lane may be called adopted,
because the mutation matrix now gives those gates meaning and because these lanes touch exactly the
submit/fence/descriptor paths the matrix detects. Behavior-neutral proofs keep their cheaper cadence
(lane-a once for the loader seam), and measurement-only tasks still burn zero oracle time — the
heaviness is concentrated where rendering behavior changes. Cost accepted: +40–60 min serial per
lane, +2–3 hr total probe budget — see §6.

## 6. Probe-time budget — feasibility check

| Consumer | Est. probes | Est. serial time |
|---|---|---|
| T6/T7 fif3+sq0 arms | 6–10 | 0.75–1.25 hr |
| T4 KK ladder (if it boots at all) | 3–6 | 0.4–0.75 hr |
| T5 KK cross-driver combination arm (only if KK passes) | 4–8 | 0.5–1 hr |
| T8 K-tuning arms | 6–9 | 0.75–1.1 hr |
| T9/T10 lane arms | 8–12 | 1–1.5 hr |
| T12 combination acceptance | 8–12 | 1–1.5 hr |
| Oracle regression + adoption gates (T8/T9/T10 **A+B+C ×3** per OQ-3, T13 A+B+C) | ~16 | 2.5–3.5 hr |
| **Total** | **51–63** | **≈ 7–9.5 hr serial probe time** |

Against the subplan's 2.5–3.5 day estimate: probe time alone is 0.9–1.2 days of pure serial wall
time after the OQ-3 heaviness settlement. The estimate holds ONLY IF probes run back-to-back in
unattended batches (they can — arm.py is scripted) and code/review work fills probe windows.
**This is the runbook's central scheduling consequence: batch probe sequences, write/review during
probe windows, never idle-wait.** If the serial budget proves binding in practice, the honest
escalation is to the owner — not silent cadence reduction.

## 7. Sequencing

```
Day 1:  T1+T2 (KK inventory/coverage) ║ T6/T7 probe batch starts (unattended)
        T3 design → sol review (during probe windows)
Day 2:  T3 implement + lane-a ║ T4 KK ladder · T5 verdict → sol
        T6 verdict draft
Day 2–4: T8 design → sol → implement → arms ║ T9 inventory → arms ║ T10 design → sol → implement
        (oracle A+B at each lane adoption)
Day 4:  T11 proof → sol · T12 combination batch (unattended) · T13 full oracle gate
        p1-verdict.md → sol final review → owner gate
```

Parallelism rule: exactly one probe sequence at a time; everything else (code, reviews, verdicts)
fills the probe windows. WS1/WS2 genuinely overlap; WS3 lanes are sequential in probes but may
overlap in design/code.

## 8. Stall and fallback rules (OWNER-SETTLED 2026-12-21; OQ-5 as recorded)

- **KK timebox escalation (OWNER-RESOLVED OQ-5 2026-12-21)**: at ½ day, the executor does NOT
  mechanically stop nor silently continue — the full failure surface + ladder state goes to an
  adversarial escalation consult (sol 6.2 per OQ-1) framed as "solutions, opinions, angles not yet
  tried, honest dead-end assessment". The consult's output plus an executor recommendation goes to
  the owner, who makes the continue/stop call. The escalation itself is ledgered as an evidence
  artifact either way.
- **Advisory channel dead** → substitution per §2.1; both dead → `review-pending` ledger marking.
- **A lane's oracle regression appears mid-adoption** → the lane pauses, regression diagnosed first
  (systematic-debugging discipline); never "tune around" an oracle red.
- **Probe results contradict a settled design assumption** (e.g. bounded in-flight makes things
  worse at all K) → documented negative result is a valid lane outcome per the phase exit check;
  no sunk-cost escalation.
- **Owner unavailable at a decision point** → work continues on non-deciding tasks; decision-gated
  work waits. No proxy decisions.

## 9. Embedded owner decision points (labeled, unsettled)

| # | Question | My proposal |
|---|---|---|
| OQ-1 | Reviewer assignment | **SETTLED 2026-12-21: sol 6.2 primary for all rounds; agy fallback on quota depletion/near-depletion; revert to sol on quota reset** |
| OQ-2 | Review granularity | **SETTLED 2026-12-21: every task T1–T13 gets an adversarial round, measurement tasks included — no exceptions** |
| OQ-3 | Oracle cadence | **SETTLED 2026-12-21: HEAVY — full A+B+C at every lane adoption, not only T13 (+2–3 hr probe budget accepted)** |
| OQ-4 | T3 loader-seam review timing | **SETTLED 2026-12-21: design-first — sol reviews the seam design before implementation; the post-implementation diff audit happens anyway per OQ-2** |
| OQ-5 | KK timebox enforcement | **SETTLED 2026-12-21: at the timebox, adversarial escalation consult (sol: solutions/opinions/angles), outcome + recommendation to owner for the continue/stop call** |
