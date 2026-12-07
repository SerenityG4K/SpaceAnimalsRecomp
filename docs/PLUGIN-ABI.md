# Native plugins (mods with code): design

Status: **design, API version 1 drafted** (`recomp/runtime/plugin/sar_plugin.h`). Nothing loads plugins yet; the
implementation plan is at the end. First user: StarFoxMP (online play), the way MKWMP plugs into mkw-recomp.

## Why this shape

Star Fox's online modes run the same client stack as Mario Kart World's: Nintendo's NPLN services over gRPC (auth,
matchmaking, gamesync, friends, appconfig) plus the game engine's own `vonline` layer, with grpc-core and OpenSSL
built into `main`. MKWMP already brings MKW online with a lobby server that speaks this protocol, and on mkw-recomp it
does that from a native plugin that **replaces SDK functions by name** (nn::socket, nn::nifm, nn::account, nn::ssl,
nn::nsd, nn::time, nn::friends, nn::err...) and a few game functions by address. So this API is mkw-recomp's plugin
API (`runtime/plugin/mkw_plugin.h`, version 7) cut down to what a networking mod needs, with the same names and
rules, plus what is specific to an ahead-of-time recompilation. A plugin ported from mkw-recomp keeps most of its code.

It stays generic: the runtime names no game service and ships nothing of any mod.

## Mods on disk

```
<game folder>/mods/<mod>/
    mod.json            {"id": "starfoxmp", "name": "StarFoxMP", "version": "1.0.0", "api": 1,
                         "game": ["2.0.0"], "has_plugin": true, "hooks": "hooks.txt"}
    hooks.txt           optional: functions whose direct calls must reach an override (below)
    plugin/*.dll|*.so   every library here exporting sar_plugin_init is loaded
    ...                 the mod's own files (api->mod_dir)
```

A mod is enabled by recomp.ini `mods=starfoxmp,...`, `--mod starfoxmp` (repeatable), `RECOMP_MODS`, or the
launcher's Mods page, which writes recomp.ini. Settings per mod: `%APPDATA%\SpaceAnimalsRecomp\mod-settings\<mod>.ini`
(`~/.local/share/SpaceAnimalsRecomp/mod-settings/` on Linux), outside `mods/` so an update keeps them.

## Build-time hooks (what differs from mkw-recomp)

mkw-recomp loads the game code from a library and redirects calls at the dispatch table; a direct call between two
game functions never sees an override there either (its README says so). Here every guest function is a C++ function
`f_<addr>` and the recompiler (`a64/codegen.py`) emits a call to a known function as a direct host call:

```
bl target   ->  f_target(ctx);              target not hooked
            ->  rt_call(ctx, target);       target hooked: dispatch table, where an override sits
b  target   ->  MUSTTAIL return f_target(ctx);  /  rt_tailcall(ctx, target)
```

`recomp/hooks.txt` already holds the runtime's own hooked functions (fibers, the engine's coroutine switch). The
plugin design extends it:

1. **What is always seen.** Indirect calls: virtual calls, function pointers, and every call from one module to
   another, since those go through a PLT stub ending in `br x17`. Every nn:: function `main` calls is one of these, so
   the whole MKWMP override list works with **no hooks file** as long as the callers are in `main`.
2. **What needs a hooks file.** A direct call inside one module: an sdk function calling another sdk function
   (nn::ssl calling nn::socket inside the sdk), or a `main` function calling another `main` function (the game's frame
   tick, its error dialog). The mod lists them in `mods/<mod>/hooks.txt`, same format as recomp/hooks.txt:
   `<module> <exported symbol>` or `<module> 0x<offset>`.
3. **Build.** `fullbuild.py hooked_addrs(m)` reads recomp/hooks.txt **and the hooks.txt of every mod installed in
   mods/** (installed, not enabled: enabling or disabling a mod never needs a rebuild). It writes the final set to
   `build/full/hooks_built.txt`, which the runtime reads for `is_hooked`. Only the batches containing a caller of a
   new hooked function change text, so the launcher's incremental rebuild redoes only those (lots.txt keeps the batch
   boundaries fixed).
4. **Launcher.** When a mod's hooks.txt differs from what `hooks_built.txt` was built with, the Mods page says "this
   mod needs a rebuild" and offers REBUILD NOW (the update flow's prompt). The runtime still starts: the plugin sees
   `is_hooked(addr) == 0` and can tell the player.
5. **Cost.** A hooked function costs one dispatch lookup per call (the 16 384-entry cache answers first), mod enabled
   or not. Hooks files should stay short; a per-frame function is fine, an inner-loop helper is not.

## Overrides and chaining

- `override_symbol(name, fn)` resolves name in the global scope (main, subsdk*, sdk: the loader's `g_global`) or,
  for a name defined in several modules, every definition. It is recorded during `sar_plugin_init` and applied after
  the runtime's own HLE replacements (`gfx_init`, `hle_os_init`, ...), so `stock(name)` returns the runtime's.
- `override_address(addr, fn)` takes any function start the recompiler emitted (`rt_lookup(addr)` non-null before
  overrides; `function_starts` lists them). Anything else is refused, never fatal.
- **Chain.** Per overridden address the runtime keeps `[game's f_addr or HLE] <- plugin A <- plugin B`. The dispatch
  entry is a runtime trampoline for that address; it sets a thread-local "chain position" and calls the top link.
  `call_original(c)` calls the next link down with the same `SarCpu`. Trampolines are a fixed array of
  `template<int N> void tramp(CPUState*)` (4096 slots), each knowing its address by index: no code generation at run
  time, no W^X issue.
- All overrides go into the dispatch table **before** `rt_dispatch_finalize()` (host_main.cpp). After it, the table is
  read lock-free by guest threads, so later overrides are refused. This is why `override_address` is allowed only in
  `sar_plugin_init` and `on_game_loaded`, as in mkw-recomp.

## Threads, memory, CPU state

- Guest memory is mapped 1:1 (`loader.cpp` reads each module at its manifest base, `mem_commit` maps guest pages at
  their own address): `sar_guest_ptr(a)` is a cast.
- `SarCpu` is the prefix of `CPUState` (`runtime/cpu.h`): `x[31]`, `sp` at 248, `pc` at 256. mkw-recomp's `MkwCpu` has
  `x[32]`; code that uses the field names compiles unchanged, code with offsets does not. The runtime
  `static_assert`s the prefix.
- Guest threads are host threads with no virtual-core lock (`kernel.cpp`): an override may block on a socket or HTTP.
  `core_away`/`core_back` are no-ops for mkw-recomp sources.
- A plugin's own threads never call guest code. They queue work for `on_guest_frame`, which runs on the guest thread
  inside `nvnQueuePresentTexture` (hle_gfx.cpp) once per frame, or for an override the game calls often.

## Network

Today `svc_bsd.cpp` is offline by design: sockets exist, loopback TCP works, any other destination is unreachable,
and nifm reports no network. A networking mod can live with that by overriding nn::socket::* entirely (MKWMP's way on
mkw-recomp), but the cleaner path is in the runtime:

- `net_enable(SAR_NET_OUTBOUND, 1)`: bsd:u / bsd:s forward socket, connect, send/recv, sendto/recvfrom, poll,
  getaddrinfo to the host's sockets (Winsock / POSIX), keeping the eventfd and loopback behavior. Errno mapping to
  the FreeBSD values already used there.
- `net_enable(SAR_NET_NIFM_UP, 1)`: nifm reports a connected network with the host's IPv4 configuration.
- recomp.ini `network = off` (player's choice) overrides any mod.

nn::account, nn::friends, nn::nsd, nn::ssl stay offline in the runtime: the mod decides what they answer through
overrides (a signed-in account, its lobby's address, its CA), exactly as MKWMP does.

## Input and the session lock

`input_filter` runs in `svc_hid.cpp input_thread` between `host_poll_input()` and `push_npad()`: a filter can read,
change or replace each pad (replays, a remote player as a local controller in a future co-op mode). Only player 1 is
pushed today; players 2-8 follow "several controllers at once" on the roadmap and get the same filter.

`session_lock(1)` pins the virtual screen at 60 Hz, greys the refresh setting in the menu and stops
RECOMP_KEY_SCRIPT / RECOMP_INPUT_RECORD (mkw-recomp's `hacks_lock`): online peers must step at the console's rate.

## UI (extension "ui", after version 1)

Version 1 has `notice` only. The overlay comes as the named extension `"ui"` with mkw-recomp's version 5 shapes
(`MkwOverlay`, `MkwDrawList` of ImGui-layout triangles, `texture_create/update/destroy`, `overlay_capture`,
`key_state`) and version 2's `MkwPage` for a settings tab in the in-game menu (menu.cpp, F1) and an options page in the
launcher. Drawing goes into `menu_vk.cpp`'s frame, under the menu. As an extension it never bumps the API version.

## What MKWMP needs, and where it is

| MKWMP on mkw-recomp | Here |
|---|---|
| `override_symbol` nn::socket / nifm / account / ssl / nsd / time / friends / err / swkbd / fs / os | `override_symbol` (PLT calls from main always seen; sdk-internal callers via the mod's hooks.txt) |
| `stock(name)` to chain to the runtime | `stock`, plus real chaining with `call_original` |
| `override_address` + `call_original` on game functions | same; direct callers need the address in hooks.txt |
| `on_game_loaded`, `module_base`, `guest_symbol`, `game_version`, `game_id` | same |
| `call`, `current_cpu`, `core_away/back` | same (core_* no-ops) |
| `log`, `cfg_get`, `notice`, `setting_get/set`, `on_exit`, `quit`, `game_clock` | same |
| `hacks_lock` | `session_lock` |
| `input_filter` | same |
| overlay, settings tab, mod page | extension "ui" (next) |
| sockets reaching the internet | `net_enable` (runtime), or override nn::socket |
| symbol import for Ghidra | `guest_exports`, `function_starts`; `recomp_main --dump-symbols <file>` writes both as text |

## Implementation plan

Phase 1, the loader and the blockers (version 1 without UI):

1. `runtime/plugin/plugin.cpp` (+ `plugin.h`): parse mods/ and mod.json, `LoadLibraryW` / `dlopen(RTLD_LOCAL)`,
   `sar_plugin_init` guarded (a fault declines the plugin), refusal box through the existing panic/message path,
   the API table, override records, the chain trampolines, `hooks_built.txt` reading.
2. `host_main.cpp`: `plugin_load_all()` after `settings_init`, before `load_modules`; after the HLE inits and before
   `rt_dispatch_finalize()`: `plugin_game_loaded()` (callbacks, then overrides applied). `on_exit` from the window
   close / quit path.
3. `fullbuild.py hooked_addrs`: read mods/*/hooks.txt; write `build/full/hooks_built.txt`. `preparer.py` adds those
   files to the recompiler's inputs so a change triggers the rebuild.
4. `settings.cpp`: `mods=`, `--mod`, `RECOMP_MODS`, `network=`.
5. `svc_hid.cpp`: the input filter. `hle_gfx.cpp nvnQueuePresentTexture`: `on_guest_frame`.
6. `--dump-symbols`, `--probe-plugin` (loads a test plugin, checks override/chain/call on a known sdk export).
7. Test plugin `tools/plugin/probe_plugin.c` and a CI build against the header alone (`-Werror`, no runtime symbols).

Phase 2: `svc_bsd.cpp` outbound mode and nifm (net_enable), session_lock. Phase 3: extension "ui", the launcher's
Mods page (enable, options, rebuild prompt). The game-specific work (NPLN redirection, which addresses to hook) is the
mod's, in its own repository.
