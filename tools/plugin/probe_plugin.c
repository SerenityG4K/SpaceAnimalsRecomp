// Greffon d'essai du chargeur (recomp/runtime/os/plugin.cpp) : il touche chaque entrée de l'API version 1 et écrit ce
// qu'il voit dans le journal du jeu (recomp_run.log, lignes « [mod] [probe] »). Rien d'autre : il ne change pas le jeu.
//
//   gcc -std=c11 -O2 -Wall -Wextra -Werror -shared -I recomp/runtime -o probe.dll tools/plugin/probe_plugin.c
//   (Linux : -fPIC -o libprobe.so)
// Installé dans mods/probe/plugin/ ; lancé avec « recomp_main --mod probe » ou RECOMP_MODS=probe.
// PROBE_SECOND=1 à la compilation : une deuxième bibliothèque du même mod, qui remplace le même symbole (la chaîne).
// PROBE_REFUSE=1 : une bibliothèque qui refuse de se charger (message montré au joueur).
#include "plugin/sar_plugin.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef PROBE_SECOND
#define PROBE_SECOND 0
#endif
#ifndef PROBE_REFUSE
#define PROBE_REFUSE 0
#endif

static const SarPluginApi *api;
static volatile long g_calls, g_frames, g_pads;
#define TICK "_ZN2nn2os13GetSystemTickEv"

static void on_tick(SarCpu *c) {
    long n = ++g_calls;
    uint64_t r = api->call_original(c);   // the chain: the earlier plugin, then the runtime or the game
    if (n == 1 || n == 1000)
        api->log("%s%s: call %ld, original returned 0x%llx, pc 0x%llx", PROBE_SECOND ? "[second library] " : "", TICK, n, (unsigned long long)r,
                 (unsigned long long)c->pc);
}

static void on_frame(SarCpu *c, uint64_t frame, void *user) {
    (void)user;
    ++g_frames;
    if (frame == 120) {
        uint64_t ticks = 0, ns = 0;
        api->game_clock(&ticks, &ns);
        // a guest call from the frame callback: the game's own GetSystemTick, through the dispatch (and our override)
        uint64_t t = api->call(c, api->guest_symbol(TICK), 0);
        api->log("frame %llu: game_clock %llu ticks, guest GetSystemTick() = 0x%llx, current_cpu %s", (unsigned long long)frame,
                 (unsigned long long)ticks, (unsigned long long)t, api->current_cpu() == c ? "matches" : "DIFFERS");
        api->notice("probe plugin: loaded and running", 5);

        // registres vectoriels : v31 écrit puis relu, et remis comme avant
        uint8_t avant[16], v[16], lu[16];
        for (int i = 0; i < 16; i++) v[i] = (uint8_t)(0xa0 + i);
        int ok = api->vreg_get(c, 31, avant) && api->vreg_set(c, 31, v) && api->vreg_get(c, 31, lu) &&
                 !memcmp(v, lu, 16) && api->vreg_set(c, 31, avant);
        // mémoire invitée : un bloc, libéré, puis repris à la même adresse ; v32 refusé ; le fil n'est dans aucune fibre
        uint64_t b1 = api->guest_alloc(100);
        if (b1) memset(sar_guest_ptr(b1), 0x5a, 100);
        api->guest_free(b1);
        uint64_t b2 = api->guest_alloc(64);
        api->log("vreg round trip %s, vreg_get(32) -> %d; guest_alloc 0x%llx, again after free 0x%llx (%s), "
                 "under 2^39 %s; fiber_to_thread -> %d, other cpu -> %d",
                 ok ? "ok" : "FAILED", api->vreg_get(c, 32, lu), (unsigned long long)b1, (unsigned long long)b2,
                 b1 == b2 ? "reused" : "DIFFERENT", b1 && b1 < (1ull << 39) ? "yes" : "NO", api->fiber_to_thread(c),
                 api->fiber_to_thread((SarCpu *)sar_guest_ptr(b2)));
        api->guest_free(b2);
    }
}

static void pad_filter(SarPad *pad, void *user) {
    (void)user;
    if (++g_pads == 60) api->log("input filter: player %d, buttons 0x%llx, size %u", pad->player,
                                 (unsigned long long)pad->buttons, pad->size);
}

static void count_export(const char *module, const char *name, uint64_t addr, void *user) {
    (void)module, (void)name, (void)addr;
    ++*(long *)user;
}
static void count_fn(const char *module, uint64_t addr, int hooked, void *user) {
    (void)module, (void)addr;
    long *n = (long *)user;
    n[0]++;
    n[1] += hooked;
}

static void game_loaded(void *user) {
    (void)user;
    long ne = 0, nf[2] = {0, 0};
    api->guest_exports("sdk", count_export, &ne);
    api->function_starts("main", count_fn, nf);
    api->log("on_game_loaded: main at 0x%llx, %ld sdk exports, %ld main functions (%ld hooked)",
             (unsigned long long)api->module_base("main"), ne, nf[0], nf[1]);
    // refusals expected: an address where no function starts
    api->log("override_address(main+1) -> %d (expected 0)", api->override_address(api->module_base("main") + 1, on_tick));
}

static void on_exit_cb(void *user) {
    (void)user;
    char v[32] = "";
    api->setting_get("runs", v, sizeof v);
    api->log("on_exit: %ld GetSystemTick calls, %ld frames, %ld pads; runs setting %s", g_calls, g_frames, g_pads, v);
}

SAR_PLUGIN_EXPORT int sar_plugin_init(const SarPluginApi *a, uint32_t version, const char **message) {
    api = a;
    if (PROBE_REFUSE) {
        *message = "probe (refusing build): declined on purpose";
        return 1;
    }
    if (version < 1 || a->size < sizeof(SarPluginApi)) {
        *message = "probe: plugin API 1 needed";
        return 1;
    }
    a->log("init: API %u (table %u bytes), port %s, game %s, id %.12s..., mod %s in %s, %d modules",
           version, a->size, a->port_version, a->game_version, a->game_id, a->mod_name, a->mod_dir, a->guest_modules());
    a->log("override_symbol(%s) -> %d, stock %s", TICK, a->override_symbol(TICK, on_tick),
           a->stock(TICK) ? "present" : "none");
    a->log("override_symbol(no such name) -> %d (expected 0)", a->override_symbol("_ZN_no_such_symbol", on_tick));
    if (!PROBE_SECOND) {
        a->on_game_loaded(game_loaded, NULL);
        a->on_guest_frame(on_frame, NULL);
        a->input_filter(pad_filter, NULL);
        a->on_exit(on_exit_cb, NULL);
        char v[32] = "0";
        a->setting_get("runs", v, sizeof v);
        snprintf(v, sizeof v, "%ld", strtol(v, NULL, 10) + 1);
        a->setting_set("runs", v);
        a->log("session_lock(1) -> %d, (0) -> %d", a->session_lock(1), a->session_lock(0));
        a->log("cfg_get(RECOMP_REFRESH or refresh_rate): %s; extension(ui, 1): %p",
               a->cfg_get("RECOMP_REFRESH_RATE") ? a->cfg_get("RECOMP_REFRESH_RATE") : "(unset)",
               a->extension("ui", 1));
    }
    return 0;
}
