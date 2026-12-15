// macOS : assertion d'activité NSProcessInfo pour toute la vie du processus.
// Ce que ça apporte (NE corrige PAS le halving fps d'un lancement non-LaunchServices — ça, c'est le mode de lancement,
// voir tools/lancer_macos.py) :
//  * NSActivityUserInitiated : pas d'App Nap — le processus n'est pas ralenti/napé quand sa fenêtre est occultée, en
//    arrière-plan, ou sans fenêtre (--precompile, chargements, envois de textures asynchrones) ;
//  * NSActivityIdleSystemSleepDisabled (inclus dans UserInitiated) + IdleDisplaySleepDisabled : pas de veille système /
//    écran pendant les longues périodes sans entrée (cinématiques, précompilation des shaders, gros chargements) ;
//  * NSActivityLatencyCritical : minuteries à faible tolérance (regroupement minimal) pour le pacing et les attentes.
// Gardée pour toute la vie du processus (static). RECOMP_NO_ACTIVITY=1 : ne pas l'assertion.
#import <Foundation/Foundation.h>

extern "C" void darwin_begin_low_latency_activity() {
    static id activity = nil;
    if (activity) return;
    if (getenv("RECOMP_NO_ACTIVITY")) return;
    activity = [[NSProcessInfo processInfo] beginActivityWithOptions:
                   (NSActivityUserInitiated | NSActivityLatencyCritical | NSActivityIdleDisplaySleepDisabled)
                                                               reason:@"recomp: no App Nap, no idle sleep, precise timers"];
}