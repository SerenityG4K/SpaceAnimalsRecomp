# Debug menu exposure as a port option — design

Status: **in implementation**. Owner ask (2026-12-16): "I want the debug menus to be somehow available — we can leave them as an option in the port's UI."

## Goal

Expose the guest engine's built-in debug window/tabs as an opt-in port setting, default off, with minimum blast radius. Never flip global shipping behavior (the engine's is_shipping_build has hundreds of consumers — per agy census groundwork, 567 callers).

## Mechanism discoveries (machine-verified, this session)

1. **The guest engine is "Veclipse"** and has a cvar system fed by the romfs file `veclipse_build.cvar`.
2. **The port already injects cvars**: `recomp_cvars()` in `runtime/os/svc_fs.cpp` — when the game reads `veclipse_build.cvar` (romfs virtualization in svc_fs), the runtime appends override lines: `out.desired_frame_time` cadence fix, `render.*` entries (volumetric_fog precedent — the F1 menu fog toggle works exactly this way), then `RECOMP_CVARS="nom=valeur;..."` env entries (dev escape hatch, zero-code runtime testing path).
3. The 5-button debug chord, visibility flag, menu-bar gates, and tab dispatchers all exist in the guest (agy census, in flight). `ImGui::Render()` at `0x710f5b9660`; the debug window logic ticks in the same sequence as the game's own ImGui host code; parts of the render path are ungated even in shipping.

## Design shape

Two exposure classes, classified per gate site by the census (agy round 27/28):

- **A — pure engine cvar** → one line in `recomp_cvars()`, gated on `settings().debug_menu`. Zero instruction surgery.
- **B — hardcoded branch/flag** → a `correctifs.txt` entry (the BUG-004 fence mechanism, already landed and end-to-end verified), runtime-conditional where possible — the patched body can itself keyed-read the engine cvar (`bl 0x710f7373c0` runtime keyed-read helper), so the settings toggle stays the single control point even for hardcoded gates.

Boot-vs-runtime: `veclipse_build.cvar` is consumed when the engine parses it (boot; whether any runtime re-read exists is part of the census). The settings row is declared `relance=true` — "applies at next launch" — conservative semantics correct in either case; relax later if the census proves continuous consumption.

## Implementation status — IMPLEMENTED, verification in flight

**Design decisions (owner-level doctrine, agy round-29 discussion in flight):** boot-scoped semantics (`relance=true`, restart-required copy) + conditional A1 — byte-exact shipping behavior when the option is off. This deliberately deviates from agy's recommended unconditional-A1 + runtime-toggle: byte-exactness when off is the port's fidelity doctrine, and boot-constant enabled makes the needs_close latch hazard impossible by construction rather than managed. Cost accepted: one restart when enabling. agy machine-verified that no hole exists in conditional-A1 (pending their confirmation — the byte's sole writer is ImGui_init, boot-only).

**Ground truth settled:** retail `veclipse_build.cvar` extracted from the nup — exactly 41 bytes, contains ONLY `system.is_shipping_build`. Plain-append injection is provably duplicate-free for the two injected keys.

**Pieces (all in the worktree):**
1. Settings plumbing — committed `21520cc4ba`: `Settings::debug_menu` + ini + persistence + menu row on the Jeu page (`relance=true`).
2. correctifs.txt — 3 new entries (5 total with the BUG-004 fence), all machine-verified against work/main.bin with capstone before writing:
   - A1 `main 0xb3a50b8 remplace` — ImGui_init `eor w8,w8,#1` → `ctx->x[8]=(uint64_t)port_debug_enabled();` — the imgui.* enable byte follows the option.
   - A2a `main 0xaf0acb4 remplace` — debug_ui_window.tick `ldurb` gate → enabled-or-needs-close.
   - A2b `main 0xaf0b3bc remplace` — toggle `eor` → force-close when disabled / chord+pulse when enabled.
3. cpu.h — 3 helper declarations; runtime/os/port_debug.cpp — implementations reading `hos::settings().debug_menu` (boot snapshot); needs_close honest stub-0 (impossible under boot semantics, contract documented); toggle pulse real for future use.
4. svc_fs.cpp `recomp_cvars()` — when the option is on: `input.keyboard_mouse_input_on_nintendo_enabled=true` (real mouse/keyboard in the debug UI through the Joy-Con 2 HID path) + `debug.keep_mouse_cursor_visible=true`. Boot-only consumption — consistent with relance semantics.

**Verification chain:** pytest 11/11 (`verif/test_darwin_correctifs.py` extended — 3 new site emission tests with surgical containment + exactly-5-sites loader census); standalone compile-probe of both patch-target functions GREEN under production clang++ flags; full main rebuild + link in flight; in-game validation (boot with option on, chord opens window, settle the package-presence caveat) pending.

**Deferred/refined-out:** runtime-toggle without restart (needs unconditional A1 + live needs_close — documented, reversible); port-UI direct toggle pulse consumer (chord suffices); A3 correctif — unnecessary, KBM is pure-cvar; the 3 optional sub-tab gates (not visibility gates).

## Hazards / constraints

- 567 is_shipping_build consumers: never flip it globally; per-gate minimum-blast-radius only.
- Debug tabs may expose writes that corrupt saves or gameplay state — the feature is explicitly opt-in with restart; menu copy already says restart required.
- correctifs entries are keyed by absolute pc; keep them runtime-conditional so the shipping behavior bit-exactly survives when the option is off.
- The chord uses gamepad buttons; verify the port's input layer passes the chord combination through (input manager gating `[self+0x6a]==1` spotted in census groundwork).

## Open inputs from the census

- Exact cvar names/values per gate (or hardcoded addresses + patch contracts).
- Boot-only vs continuous consumption.
- The chord combination and its gate chain.
- Any interaction with the BUG-004 fence correctifs (ordering hazards — none expected: disjoint sites).
