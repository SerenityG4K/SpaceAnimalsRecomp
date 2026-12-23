// SPDX-FileCopyrightText: Copyright 2026 bbport contributors (PMWork fork); after Dagherbou's OptiScaler DLSS-NR fork
// SPDX-License-Identifier: GPL-3.0-or-later
// Adapté du relais Vulkan de Longshot #2513, pour le modèle FP16 fourni par le joueur.
#include <stddef.h>
#include <stdint.h>

typedef unsigned (*Init)(uint64_t, const wchar_t*, void*, void*, void*, const void*, int);
typedef unsigned (*Create)(void*, int, void*, void**);
typedef unsigned (*Evaluate)(void*, void*, void*, void*);
typedef unsigned (*Release)(void*);

// Le modèle examine le module appelant. Le résultat volatile interdit l'appel terminal.
__declspec(dllexport) unsigned sar_nr_init(Init fn, uint64_t app, const wchar_t* data, void* instance, void* physical,
                                           void* device, const void* info, int sdk) {
    volatile unsigned result = fn(app, data, instance, physical, device, info, sdk);
    return result;
}

__declspec(dllexport) unsigned sar_nr_create(Create fn, void* command, int feature, void* params, void** handle) {
    volatile unsigned result = fn(command, feature, params, handle);
    return result;
}

__declspec(dllexport) unsigned sar_nr_evaluate(Evaluate fn, void* command, void* handle, void* params, void* callback) {
    volatile unsigned result = fn(command, handle, params, callback);
    return result;
}

__declspec(dllexport) unsigned sar_nr_release(Release fn, void* handle) {
    volatile unsigned result = fn(handle);
    return result;
}
