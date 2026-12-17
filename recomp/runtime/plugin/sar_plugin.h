// SpaceAnimalsRecomp native plugin API, version 1. The one header a plugin includes; it links against nothing of
// SpaceAnimalsRecomp. Design and rationale: docs/PLUGIN-ABI.md.
//
// Modeled on mkw-recomp's runtime/plugin/mkw_plugin.h (version 7, https://github.com/adriadam10/mkw-recomp, MIT
// license, Copyright (c) 2026 Adrià: recomp/licences/mkw-recomp-LICENSE.txt): the entries a plugin ported from
// mkw-recomp uses keep the same names, shapes and rules, so its code mostly compiles unchanged against this header with
// a few #defines (MkwCpu -> SarCpu, ...). Differences from mkw-recomp are marked "SAR:".
//
// A plugin is a shared library (.dll on Windows, .so on Linux) in mods/<mod>/plugin/ of the game folder (the folder
// with lanceur.exe and recomp/). The runtime loads it at start when the player has the mod enabled (recomp.ini
// `mods = a, b`, `--mod <name>`, RECOMP_MODS=a,b), and calls its exported sar_plugin_init. Everything the plugin may use
// of the runtime is in the table it gets there; the table only grows, so a plugin built against version N keeps
// loading on later runtimes.
//
// SAR: when. The guest modules are already loaded and the runtime's own replacements (HLE) registered when
// sar_plugin_init runs, and no guest code has run yet (mkw-recomp calls its init before the game code loads): so
// guest_modules() is non-zero there, and module_base, guest_symbol, stock and override_symbol all work in it. Then
// every plugin's on_game_loaded callbacks run, then the overrides take effect, then the game starts. A refused plugin
// has its overrides and callbacks dropped; its library stays loaded until the game exits (a thread it started must
// not lose its code). Every library in mods/<mod>/plugin/ of an enabled mod is loaded, so its own initialisation code
// (DllMain, constructors) runs even if it exports no sar_plugin_init.
//
// Threads: guest code runs on guest threads, which are plain host threads (SAR: there is no virtual-core lock, so a
// plugin may block inside an override; core_away / core_back exist for mkw-recomp sources and cost nothing). A
// function a plugin installs (override_symbol, override_address) runs on the guest thread that called it, with that
// thread's SarCpu; call(), call_original() and current_cpu() are for such a thread only. A plugin thread of its own does
// not call guest code: it hands the work to an override the game calls often, or to on_guest_frame. Guest memory can
// be read and written from any thread.
//
// SAR: how a hook reaches the game. The game is recompiled ahead of time: a call from one game function to another is
// compiled as a direct host call and never looks at the dispatch table. An override only sees
//   - indirect calls (virtual functions, function pointers, calls through the PLT: every call from main to an nn::
//     function of the sdk module is one), always;
//   - direct calls (bl / b) too, when the target was listed in a hooks file at build time: recomp/hooks.txt, or the
//     hooks.txt of a mod installed in mods/ when the game was built (docs/PLUGIN-ABI.md, "Build-time hooks").
// is_hooked(addr) tells which. A mod whose hooks.txt changed asks the player to rebuild (the launcher only rebuilds the
// batches whose text changed). A hooked function costs one table lookup per call whether or not a plugin overrides it,
// so a mod lists only what it needs; enabling or disabling a mod never requires a rebuild.
//
// The API is generic: it names no game service. What a plugin replaces is its own business. The runtime has no
// network of its own (sockets stay inside the game, nifm reports no connection): a mod that goes online replaces the
// SDK's nn::socket / nn::nifm functions with its own, on the host's sockets.
#ifndef SAR_PLUGIN_H
#define SAR_PLUGIN_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SAR_PLUGIN_API_VERSION 1

// The start of the runtime's guest CPU state (runtime/cpu.h CPUState); ABI-stable for every API version (the runtime
// checks it at build time). Arguments in x[0..7], the result in x[0], the return address in x[30].
// SAR: x has 31 entries (mkw-recomp's MkwCpu has 32 with x[31] unused), so sp is at byte 248, not 256. Code that names
// the fields (c->x[0], c->sp, c->pc) compiles unchanged; code that hard-codes offsets does not. The vector registers
// are not part of SarCpu: vreg_get / vreg_set read and write them.
typedef struct SarCpu {
    uint64_t x[31];   // x0-x30
    uint64_t sp;
    uint64_t pc;      // the guest address being called (an override's target); diagnostic otherwise
} SarCpu;

typedef void (*SarGuestFn)(SarCpu *c);

// Guest addresses are host addresses: the game's memory is mapped 1:1 into the process, and each module sits at the
// fixed base of the build's manifest. A guarantee of the ABI, so reading a guest structure costs nothing.
static inline void *sar_guest_ptr(uint64_t guest) { return (void *)(uintptr_t)guest; }

// A player's pad as the game is about to read it (input_filter): the Switch's buttons after the keyboard, the
// controllers and the player's remapping are merged. Same layout and bit order as mkw-recomp's MkwPad.
enum {   // SarPad.buttons bits
    SAR_PAD_A, SAR_PAD_B, SAR_PAD_X, SAR_PAD_Y, SAR_PAD_STICK_L, SAR_PAD_STICK_R, SAR_PAD_L, SAR_PAD_R, SAR_PAD_ZL,
    SAR_PAD_ZR, SAR_PAD_PLUS, SAR_PAD_MINUS, SAR_PAD_LEFT, SAR_PAD_UP, SAR_PAD_RIGHT, SAR_PAD_DOWN,
};
typedef struct SarPad {
    uint32_t size;           // sizeof(SarPad) of the runtime
    int player;              // 0: player 1 (with the keyboard), 1-7: the others
    uint64_t buttons;        // 1 << SAR_PAD_*; the bits above SAR_PAD_DOWN are the Npad's own (stick directions...)
    int32_t lx, ly, rx, ry;  // the sticks, -32767..32767, up and right positive
    int guide;               // reserved: always 0 in this version (the Guide button opens the runtime's menu)
} SarPad;
typedef void (*SarPadFn)(SarPad *pad, void *user);

// One exported definition of a guest module (guest_exports).
typedef void (*SarExportFn)(const char *module, const char *name, uint64_t addr, void *user);
// One function start the recompiler emitted (function_starts): every address override_address accepts.
typedef void (*SarFunctionFn)(const char *module, uint64_t addr, int hooked, void *user);

typedef struct SarPluginApi {
    uint32_t size;      // sizeof(SarPluginApi) of the runtime: a field is there when its offset is below size
    uint32_t version;   // SAR_PLUGIN_API_VERSION of the runtime

    // ---- who and where
    const char *port_version;   // SpaceAnimalsRecomp's version (recomp/VERSION), "1.2.0"
    const char *game_version;   // the game's display version, "2.0.0": pick your address table by it
    const char *game_id;        // SHA-256 of main as the copy's index gives it (hex): another build may move addresses
    const char *mod_dir;        // this plugin's mod folder (mods/<mod>), for its own files and libraries
    const char *mod_name;

    // ---- any time
    void (*log)(const char *fmt, ...);            // a line in recomp_run.log, tagged with the mod
    // a RECOMP_* setting (environment, then recomp.ini: RECOMP_SHOW_FPS reads show_fps); NULL if unset. Also
    // "RECOMP_LOG_PATH" (absolute path of this run's recomp_run.log) and "RECOMP_SAVE_DIR" (the save folder), for a
    // mod's bug report
    const char *(*cfg_get)(const char *name);
    int (*guest_modules)(void);                   // guest modules loaded (SAR: already non-zero in sar_plugin_init)
    uint64_t (*guest_symbol)(const char *name);   // a guest module's exported definition (global scope), 0 if none
    uint64_t (*module_base)(const char *name);    // "main", "subsdk0".."subsdk3", "sdk": load address, 0 if none

    // ---- from sar_plugin_init or on_game_loaded's callback (before any guest code runs); 1 done, 0 refused (logged)
    // Every reference to name (an nn:: SDK function or any other export of any module) runs fn instead: the PLT
    // calls from other modules always, direct calls inside the defining module when name is hooked (see the top).
    // No limit on how many. Two plugins on one name chain: the one loaded later runs first, and its call_original
    // reaches the earlier one, then the runtime's own replacement, then the game's code.
    int (*override_symbol)(const char *name, SarGuestFn fn);
    // The runtime's own replacement of name (its HLE), NULL if it has none: a plugin chains to it by calling it with
    // the same SarCpu (call_original reaches it too, through the chain).
    SarGuestFn (*stock)(const char *name);
    // cb(user) runs after every plugin's sar_plugin_init and before any guest code runs; override_symbol and
    // override_address are still allowed there (a plugin written for mkw-recomp installs its address overrides here).
    void (*on_game_loaded)(void (*cb)(void *user), void *user);

    // Calls that reach guest address addr run fn instead, with c->pc == addr and the caller in c->x[30]: indirect
    // calls always, direct calls when addr is hooked (is_hooked). addr must be a function start the recompiler emitted
    // (function_starts); any other address is refused. Chains as override_symbol does.
    int (*override_address)(uint64_t addr, SarGuestFn fn);

    // ---- on a guest thread (inside an override, or on_guest_frame's callback)
    // Calls guest code at fn with n (at most 8) integer arguments; returns x0. c is the SarCpu the callback got.
    uint64_t (*call)(SarCpu *c, uint64_t fn, int n, ...);
    // Inside an override: what the call would have run without this override (the next override in the chain, the
    // runtime's replacement, or the game's code). Arguments as they are in c; returns x0.
    uint64_t (*call_original)(SarCpu *c);
    SarCpu *(*current_cpu)(void);    // the calling guest thread's SarCpu, NULL on other threads
    int (*core_away)(void);          // mkw-recomp compatibility: no virtual core here, returns 0
    void (*core_back)(int *away);    // mkw-recomp compatibility: does nothing

    // ---- the screen, any thread
    // A line at the top middle of the picture for that many seconds, menu open or not; a newer notice replaces it.
    void (*notice)(const char *utf8, int seconds);

    // ---- the mod's settings, any thread: %APPDATA%\SpaceAnimalsRecomp\mod-settings\<mod>.ini (Linux:
    // ~/.local/share/SpaceAnimalsRecomp/mod-settings/<mod>.ini), key=value, written atomically.
    // Outside the mod's folder, so updating the mod keeps them. setting_get: 1 found (value in out), 0 not set.
    int (*setting_get)(const char *key, char *out, size_t cap);
    int (*setting_set)(const char *key, const char *value);

    // ---- life cycle, any thread
    // cb(user) runs once when the game ends normally (window closed, Quit, the game's own exit), on a host thread,
    // before the process ends; it should return within about two seconds. 1 done.
    int (*on_exit)(void (*cb)(void *user), void *user);
    void (*quit)(void);   // ends the game as the window's close button does (caches written, on_exit callbacks)
    // The frames the game has presented so far (nvnQueuePresentTexture; at the virtual screen's rate, recomp.ini
    // refresh_rate, 60 Hz by default) and the host's monotonic clock in nanoseconds, read together.
    void (*game_clock)(uint64_t *game_ticks, uint64_t *mono_ns);

    // ---- SAR: hooks, symbols and functions (from sar_plugin_init on)
    // 1 when direct calls to addr go through the dispatch (recomp/hooks.txt or a mod's hooks.txt at build time), so an
    // override sees every call; 0 when only indirect calls reach an override.
    int (*is_hooked)(uint64_t addr);
    // Every export of module ("main", "sdk"...; NULL: all modules), in module order. For a disassembler's symbol import.
    int (*guest_exports)(const char *module, SarExportFn cb, void *user);
    // Every function start the recompiler emitted for module (NULL: all), ascending; hooked as is_hooked says.
    int (*function_starts)(const char *module, SarFunctionFn cb, void *user);

    // ---- SAR: input, from sar_plugin_init; 1 done
    // filter(pad, user) runs on the input thread (60 Hz) for each pad just before the game's shared memory gets it:
    // read it, change it, or replace it (a remote player's or a replay's input). Filters chain in load order.
    int (*input_filter)(SarPadFn filter, void *user);

    // ---- SAR: a guest thread each frame, from sar_plugin_init; 1 done
    // cb(c, frame, user) runs on the game's guest thread that presents a frame (nvnQueuePresentTexture), before the
    // present: the place where a plugin's own threads hand over work that calls guest code (call is allowed there).
    // Keep it short: the frame waits for it.
    int (*on_guest_frame)(void (*cb)(SarCpu *c, uint64_t frame, void *user), void *user);

    // ---- SAR: the session lock, any time; returns the previous state
    // While locked (an online match, where every peer must step at the console's rate): RECOMP_KEY_SCRIPT and
    // RECOMP_INPUT_RECORD stop feeding and recording the pad. The virtual screen's rate (refresh_rate) is read at start
    // only: locking with a rate other than 60 Hz logs a warning, and the plugin should ask the player to restart at 60.
    int (*session_lock)(int locked);

    // ---- named extensions, any time: the table of extension name at version, NULL if this runtime has none.
    // Planned: "ui" 1 (the overlay drawn with the plugin's triangles and textures, its input, a settings tab and the
    // mod's page; the shapes of mkw-recomp's MkwOverlay / MkwDrawList / MkwPage). See docs/PLUGIN-ABI.md.
    const void *(*extension)(const char *name, uint32_t version);

    // ---- SAR: vector registers, on a guest thread (SarCpu holds only x, sp and pc)
    // v<n> (0-31) of c as 16 bytes, low lane first (q<n>; d<n> and s<n> are its first 8 and 4 bytes). 1 done, 0 if n
    // is out of range. An override that takes or returns floating-point or vector values reads and writes them here.
    int (*vreg_get)(const SarCpu *c, int n, void *out16);
    int (*vreg_set)(SarCpu *c, int n, const void *in16);

    // ---- SAR: fibers, on a guest thread
    // Suspends the calling guest thread's current nn::os fiber and resumes the thread's own context, the one
    // nn::os::GetCurrentFiber reports as 0: what SwitchToFiber(0) means. Returns when the fiber is switched to again
    // (1), at once if the thread already runs its own context (1), or 0 if c is not the calling thread's SarCpu.
    int (*fiber_to_thread)(SarCpu *c);

    // ---- SAR: guest memory, any thread
    // A block the game and system services can address (an IPC buffer descriptor holds 39 bits: a plugin's own host
    // memory does not qualify). Zeroed, 16-byte aligned; 0 when out of memory (64 MiB for all plugins together).
    // Never pass it to the game's free(), nor one of the game's own blocks to guest_free.
    uint64_t (*guest_alloc)(size_t size);
    void (*guest_free)(uint64_t addr);
} SarPluginApi;

#ifdef __cplusplus
#define SAR_PLUGIN_EXTERN_C extern "C"
#else
#define SAR_PLUGIN_EXTERN_C
#endif
#ifdef _WIN32
#define SAR_PLUGIN_EXPORT SAR_PLUGIN_EXTERN_C __declspec(dllexport)
#else
#define SAR_PLUGIN_EXPORT SAR_PLUGIN_EXTERN_C __attribute__((visibility("default")))
#endif

// The one export a plugin must have:
//   SAR_PLUGIN_EXPORT int sar_plugin_init(const SarPluginApi *api, uint32_t api_version, const char **message);
// Returns 0 to load. Non-zero declines: nothing it installed stays (its library stays loaded), and *message (UTF-8, the
// plugin's static storage, may be left NULL) is shown to the player in a box and written to the log ("This game
// build is not supported by StarFoxMP 1.0: ..."). api is valid for the whole process; keep the pointer.
// A plugin checks api->size before using an entry added after the version it needs.
typedef int (*SarPluginInit)(const SarPluginApi *api, uint32_t api_version, const char **message);

#ifdef __cplusplus
}
#endif

#endif
