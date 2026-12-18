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

## Implementation status

1. **Settings plumbing — DONE, committed `21520cc4ba` on `port/macos-arm64`:** `Settings::debug_menu` (settings.h, default false), ini parse (settings.cpp), persistence (settings_ecrire.cpp `settings_lignes`), in-game menu row on the Jeu/Game page (menu.cpp: Choix field, bilingual strings — "Menu de débogage"/"Debug menu" + restart-required aide, row decl `choix(V_JEU,...)` with `relance=true`, changed-detection + sync_ecrit + both vers() conversions). Compile-verified: settings.cpp, settings_ecrire.cpp, menu.cpp syntax-clean under production flags (menu.cpp needs `-Iruntime/third_party/imgui`). NOTE: menu.cpp/settings.h are format-on-write hazards — use python insertion, not the edit tool; settings.h got clang-reformatted once (348+/188- collateral) and was reverted+redone via python to a clean 4-line diff.
2. **Gate wiring — PENDING the census** (agy round 27+28, in flight): per-site cvar names + values, or correctifs entries for hardcoded gates.
3. **Build + validation — PENDING:** full rebuild (cpu.h untouched so far — only affected lots recompile if correctifs join; svc_fs.cpp change recompiles host objects only, cheap). Validation: launch with `debug_menu=false` baseline (no debug window reachable), then `=true` (chord opens window). `RECOMP_CVARS` env allows testing candidate cvars at runtime BEFORE committing them to recomp_cvars().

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
