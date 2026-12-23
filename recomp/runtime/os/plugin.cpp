// Greffons natifs : les bibliothèques (.dll, .so) que les mods mettent dans mods/<mod>/plugin/, chargées au démarrage
// pour les mods activés (recomp.ini « mods = », RECOMP_MODS, --mod <nom>), et la table de fonctions qu'elles reçoivent
// (plugin/sar_plugin.h, version 1). Conception, règles et différences avec mkw-recomp : docs/PLUGIN-ABI.md.
//
// Ordre (host_main.cpp, plugin_charger) : modules chargés, remplacements du runtime inscrits (HLE) ; ici, relevé des
// remplacements du runtime (stock), tri de la table du dispatch, sar_plugin_init de chaque greffon, puis leurs
// on_game_loaded, puis leurs remplacements inscrits ; host_main trie de nouveau la table et lance le jeu. Après ce
// point, plus aucun remplacement n'est accepté : la table est lue sans verrou par les fils du jeu.
//
// Remplacements en chaîne : chaque adresse remplacée reçoit un tremplin (une fonction hôte par emplacement, tirée d'un
// tableau de modèles : aucun code fabriqué à l'exécution) qui appelle le dernier remplacement inscrit ; call_original
// appelle le précédent, puis ce qui était là avant les greffons (remplacement du runtime ou code du jeu). La position
// dans la chaîne est tenue par état CPU (une fibre = un état), pas par fil : les fibres du moteur changent de pile sur
// un même fil.
#include "plugin.h"

#include "hos.h"
#include "menu.h"
#include "settings.h"
#include "plugin/sar_plugin.h"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include "plat_linux.h"
#include <dlfcn.h>
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

static_assert(offsetof(CPUState, x) == offsetof(SarCpu, x), "SarCpu : préfixe de CPUState");
static_assert(offsetof(CPUState, sp) == offsetof(SarCpu, sp), "SarCpu : préfixe de CPUState");
static_assert(offsetof(CPUState, pc) == offsetof(SarCpu, pc), "SarCpu : préfixe de CPUState");
static_assert(sizeof(SarCpu) <= sizeof(CPUState), "SarCpu : préfixe de CPUState");

namespace hos {
// ui_mods.cpp : l'extension « ui » (déclarées ici : ui_mods.h tire Dear ImGui)
const void* ui_extension(int g, const char* nom, uint32_t version);
void ui_oublier(int g);
void ui_fermer_tout();
namespace {

constexpr int kGreffons = 16;    // bibliothèques chargées au plus (emplacements des fonctions propres à chacune)
constexpr int kPlaces = 1024;    // adresses remplacées au plus (tremplins)
// version du jeu exigée par preparer.py (patch 2.0.0) et empreinte SHA-256 de main dans l'index de la copie
// (preparer.py, EXEFS) : le jeu construit est toujours celui-là
const char* const kVersionJeu = "2.0.0";
const char* const kIdJeu = "37466c29a0ce6261656b98670e6977fd7a6cfffe3ba4b411022313d694802716";

// ---------------------------------------------------------------- chemins
std::string dossier_exe() {
    char exe[MAX_PATH] = {};
    GetModuleFileNameA(nullptr, exe, MAX_PATH);
    std::string d = exe;
    return d.substr(0, d.find_last_of("\\/"));
}
std::string parent(const std::string& d) {
    const size_t i = d.find_last_of("\\/");
    return i == std::string::npos ? d : d.substr(0, i);
}
// racine du jeu : dossier de lanceur.exe et de recomp/ (l'exécutable est dans <racine>/recomp/build/full)
std::string racine() { return parent(parent(parent(dossier_exe()))); }

// Dossier du joueur (save_dir_path : UTF-8, comme data_dir et cfg_get pour les mods). Sous Windows, ses chemins sont
// ouverts en UTF-16 : en page de code ANSI (fopen, CreateDirectoryA), un nom d'utilisateur accentué (« José ») donnait
// un autre dossier, qui n'existe pas, et les réglages des mods n'étaient ni lus ni enregistrés (relevé le 2026-12-18
// avec l'issue GitHub n° 105 ; corrigé dans la 1.3.2). Le launcher les ouvre déjà ainsi (greffons.cpp).
#ifdef _WIN32
std::wstring large_u8(const std::string& s) {
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    std::wstring w(n > 0 ? (size_t)n : 0, L'\0');
    if (n > 0) MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), &w[0], n);
    return w;
}
#endif
void creer_dossier(const std::string& d_u8) {
#ifdef _WIN32
    CreateDirectoryW(large_u8(d_u8).c_str(), nullptr);
#else
    mkdir(d_u8.c_str(), 0755);
#endif
}
FILE* ouvrir_u8(const std::string& chemin_u8, const char* mode) {
#ifdef _WIN32
    return _wfopen(large_u8(chemin_u8).c_str(), large_u8(mode).c_str());
#else
    return fopen(chemin_u8.c_str(), mode);
#endif
}

std::vector<std::string> fichiers(const std::string& dossier, const char* extension) {
    std::vector<std::string> out;
#ifdef _WIN32
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA((dossier + "\\*" + extension).c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return out;
    do {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) out.push_back(fd.cFileName);
    } while (FindNextFileA(h, &fd));
    FindClose(h);
#else
    DIR* d = opendir(dossier.c_str());
    if (!d) return out;
    const size_t ne = strlen(extension);
    while (dirent* e = readdir(d)) {
        const size_t n = strlen(e->d_name);
        if (n > ne && !strcmp(e->d_name + n - ne, extension)) out.push_back(e->d_name);
    }
    closedir(d);
#endif
    std::sort(out.begin(), out.end());   // ordre de chargement stable d'un PC à l'autre
    return out;
}

// ---- ce que le joueur a installé, pour le journal (le rapport de bug, launcher/rapport.py, en dit autant)
std::string trim(const std::string& s);
std::string lire_debut(const std::string& chemin, size_t max = 1 << 16) {
    std::string s;
    if (FILE* f = fopen(chemin.c_str(), "rb")) {
        s.resize(max);
        s.resize(fread(&s[0], 1, max, f));
        fclose(f);
    }
    return s;
}
// valeur d'une chaîne d'un objet JSON simple (mod.json) : « "cle": "valeur" », sans les échappements ; vide sinon
std::string champ_json(const std::string& s, const char* cle) {
    const std::string k = std::string("\"") + cle + "\"";
    size_t i = s.find(k);
    if (i == std::string::npos) return {};
    i = s.find_first_not_of(" \t\r\n", i + k.size());
    if (i == std::string::npos || s[i] != ':') return {};
    i = s.find_first_not_of(" \t\r\n", i + 1);
    if (i == std::string::npos || s[i] != '"') return {};
    const size_t j = s.find('"', i + 1);
    return j == std::string::npos ? std::string() : s.substr(i + 1, std::min<size_t>(j - i - 1, 80));
}
long taille_fichier(const std::string& chemin) {
    FILE* f = fopen(chemin.c_str(), "rb");
    if (!f) return -1;
    fseek(f, 0, SEEK_END);
    const long n = ftell(f);
    fclose(f);
    return n;
}
// « mod x: "Nom" version 1.2; plugin/: a.dll (812 KB), b.dll (40 KB); hooks.txt: 3 line(s) »
void decrire_mod(const std::string& mod, const std::string& dossier, const std::vector<std::string>& libs) {
    const std::string json = lire_debut(dossier + PSEP "mod.json");
    const std::string nom = champ_json(json, "name"), version = champ_json(json, "version");
    std::string l;
    for (const std::string& f : libs) {
        const long n = taille_fichier(dossier + PSEP "plugin" PSEP + f);
        l += (l.empty() ? "" : ", ") + f + " (" + (n < 0 ? std::string("?") : std::to_string((n + 1023) / 1024)) + " KB)";
    }
    int crochets = -1;   // lignes utiles de hooks.txt ; -1 : pas de hooks.txt
    if (FILE* f = fopen((dossier + PSEP "hooks.txt").c_str(), "rb")) {
        crochets = 0;
        char b[512];
        while (fgets(b, sizeof b, f)) {
            const std::string t = trim(std::string(b).substr(0, std::string(b).find('#')));
            crochets += !t.empty();
        }
        fclose(f);
    }
    HLOG("mod", "mod %s: %s%s%s; plugin/: %s; hooks.txt: %s", mod.c_str(), nom.empty() ? "no mod.json name" : ("\"" + nom + "\"").c_str(),
         version.empty() ? "" : " version ", version.c_str(), l.empty() ? "none" : l.c_str(),
         crochets < 0 ? "none" : (std::to_string(crochets) + " line(s)").c_str());
}

std::string trim(const std::string& s) {
    const size_t a = s.find_first_not_of(" \t\r\n");
    if (a == std::string::npos) return "";
    return s.substr(a, s.find_last_not_of(" \t\r\n") - a + 1);
}

// ---------------------------------------------------------------- greffons et inscriptions
struct Greffon {
    std::string mod, fichier, dossier;
    void* lib = nullptr;
    SarPluginApi api{};
    std::mutex reglages_mx;
    std::map<std::string, std::string> reglages;
    bool reglages_lus = false;
};
Greffon g_greffons[kGreffons];
int g_n = 0;
int g_courant = -1;                  // greffon dont le code tourne pendant le chargement (init, on_game_loaded)
std::atomic<bool> g_ouvert{false};   // remplacements et inscriptions acceptés (chargement en cours)

struct Remplacement {
    int greffon;
    std::string nom;   // override_symbol ; vide pour override_address
    uint64_t addr;
    SarGuestFn fn;
};
std::vector<Remplacement> g_remplacements;
template <class F>
struct Rappel {
    int greffon;
    F fn;
    void* user;
};
std::vector<Rappel<void (*)(void*)>> g_charges;                       // on_game_loaded
std::vector<Rappel<SarPadFn>> g_filtres;                               // input_filter
std::vector<Rappel<void (*)(SarCpu*, uint64_t, void*)>> g_images;      // on_guest_frame
std::mutex g_fin_mx;
std::vector<Rappel<void (*)(void*)>> g_fins;                           // on_exit

std::unordered_map<uint64_t, RecompFn> g_stock;   // remplacements du runtime (HLE), relevés avant les greffons
std::set<uint64_t> g_accroches;                   // build/full/<module>/hooks_built.txt (fullbuild.py)
std::atomic<uint64_t> g_image{0};

void refuser_inscriptions(int greffon) {
    auto garde = [greffon](const auto& r) { return r.greffon == greffon; };
    g_remplacements.erase(std::remove_if(g_remplacements.begin(), g_remplacements.end(), garde), g_remplacements.end());
    g_charges.erase(std::remove_if(g_charges.begin(), g_charges.end(), garde), g_charges.end());
    g_filtres.erase(std::remove_if(g_filtres.begin(), g_filtres.end(), garde), g_filtres.end());
    g_images.erase(std::remove_if(g_images.begin(), g_images.end(), garde), g_images.end());
    std::lock_guard<std::mutex> lk(g_fin_mx);
    g_fins.erase(std::remove_if(g_fins.begin(), g_fins.end(), garde), g_fins.end());
}

const char* nom_courant() { return g_courant >= 0 ? g_greffons[g_courant].mod.c_str() : "?"; }

// ---------------------------------------------------------------- chaînes de remplacements
struct Place {
    uint64_t addr = 0;
    RecompFn origine = nullptr;          // ce qui était au dispatch avant les greffons
    std::vector<SarGuestFn> chaine;      // dans l'ordre d'inscription : le dernier tourne en premier
};
Place g_places[kPlaces];
int g_nplaces = 0;

// Position dans les chaînes, par état CPU : seaux sous verrou (le hachage de l'état choisit le seau)
struct Pos {
    CPUState* ctx;
    int place, maillon;
    uint64_t id;
};
struct Seau {
    std::mutex mx;
    std::vector<Pos> v;
};
Seau g_seaux[64];
std::atomic<uint64_t> g_pos_id{1};
Seau& seau(const CPUState* c) { return g_seaux[(((uintptr_t)c) >> 4) * 0x9E3779B97F4A7C15ull >> 58]; }

uint64_t pos_entrer(CPUState* c, int place, int maillon) {
    const uint64_t id = g_pos_id.fetch_add(1, std::memory_order_relaxed);
    Seau& s = seau(c);
    std::lock_guard<std::mutex> lk(s.mx);
    s.v.push_back(Pos{c, place, maillon, id});
    return id;
}
void pos_sortir(CPUState* c, uint64_t id) {
    Seau& s = seau(c);
    std::lock_guard<std::mutex> lk(s.mx);
    for (size_t i = s.v.size(); i-- > 0;)
        if (s.v[i].id == id) {
            s.v.erase(s.v.begin() + (ptrdiff_t)i);
            return;
        }
}
bool pos_actuelle(CPUState* c, Pos* out) {
    Seau& s = seau(c);
    std::lock_guard<std::mutex> lk(s.mx);
    for (size_t i = s.v.size(); i-- > 0;)
        if (s.v[i].ctx == c) {
            *out = s.v[i];
            return true;
        }
    return false;
}

void lancer_maillon(CPUState* c, int place, int maillon) {
    Place& p = g_places[place];
    const uint64_t id = pos_entrer(c, place, maillon);
    c->pc = p.addr;
    p.chaine[(size_t)maillon](reinterpret_cast<SarCpu*>(c));
    pos_sortir(c, id);
}

template <int N>
void tremplin(CPUState* c) {
    lancer_maillon(c, N, (int)g_places[N].chaine.size() - 1);
}
template <size_t... I>
constexpr std::array<RecompFn, sizeof...(I)> faire_tremplins(std::index_sequence<I...>) {
    return {{&tremplin<(int)I>...}};
}
constexpr std::array<RecompFn, kPlaces> kTremplins = faire_tremplins(std::make_index_sequence<kPlaces>{});

// ---------------------------------------------------------------- table de l'API
void journal(int g, const char* fmt, va_list ap) {
    char msg[2048];
    vsnprintf(msg, sizeof msg, fmt, ap);
    size_t n = strlen(msg);
    while (n && (msg[n - 1] == '\n' || msg[n - 1] == '\r')) msg[--n] = 0;
    HLOG("mod", "[%s] %s", g >= 0 && g < g_n ? g_greffons[g].mod.c_str() : "?", msg);
}

// réglages du mod : <dossier des sauvegardes>/../mod-settings/<mod>.ini, « clé=valeur » par ligne
std::string fichier_reglages(const Greffon& g) {
    const std::string d = parent(save_dir_path()) + PSEP "mod-settings";
    creer_dossier(d);
    return d + PSEP + g.mod + ".ini";
}
void reglages_lire_fichier(Greffon& g) {
    if (g.reglages_lus) return;
    g.reglages_lus = true;
    FILE* f = ouvrir_u8(fichier_reglages(g), "rb");
    if (!f) return;
    char b[4096];
    while (fgets(b, sizeof b, f)) {
        const std::string l = b;
        const size_t eq = l.find('=');
        if (eq == std::string::npos) continue;
        const std::string k = trim(l.substr(0, eq));
        if (!k.empty() && k[0] != '#' && k[0] != ';') g.reglages[k] = trim(l.substr(eq + 1));
    }
    fclose(f);
}
// La clé, la valeur et le tampon du greffon sont lus et écrits hors du verrou : appelés pendant un rappel sous garde
// (ui_mods.cpp), une faute sur l'un d'eux ne laisse pas le verrou pris.
int reglage_lire(int i, const char* k_, char* out, size_t cap) {
    if (i < 0 || i >= g_n || !k_) return 0;
    const std::string k = k_;
    std::string v;
    {
        Greffon& g = g_greffons[i];
        std::lock_guard<std::mutex> lk(g.reglages_mx);
        reglages_lire_fichier(g);
        auto it = g.reglages.find(k);
        if (it == g.reglages.end()) return 0;
        v = it->second;
    }
    if (out && cap) snprintf(out, cap, "%s", v.c_str());
    return 1;
}
int reglage_ecrire(int i, const char* k_, const char* v_) {
    if (i < 0 || i >= g_n || !k_ || !*k_ || strpbrk(k_, "=\r\n") || (v_ && strpbrk(v_, "\r\n"))) return 0;
    const std::string k = trim(k_);
    const bool efface = !v_;
    const std::string v = v_ ? trim(v_) : "";
    Greffon& g = g_greffons[i];
    std::lock_guard<std::mutex> lk(g.reglages_mx);
    reglages_lire_fichier(g);
    if (!efface) g.reglages[k] = v;
    else g.reglages.erase(k);
    // écrit à côté puis mis en place d'un seul coup : un arrêt brutal laisse l'ancien fichier ou le nouveau
    const std::string f = fichier_reglages(g), part = f + ".part";
    FILE* w = ouvrir_u8(part, "wb");
    if (!w) return 0;
    bool ok = true;
    for (auto& [cle, val] : g.reglages) ok = ok && fprintf(w, "%s=%s\n", cle.c_str(), val.c_str()) > 0;
    ok = fclose(w) == 0 && ok;
#ifdef _WIN32
    ok = ok && MoveFileExW(large_u8(part).c_str(), large_u8(f).c_str(),
                           MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
    if (!ok) DeleteFileW(large_u8(part).c_str());
#else
    ok = ok && rename(part.c_str(), f.c_str()) == 0;
    if (!ok) remove(part.c_str());
#endif
    return ok ? 1 : 0;
}

template <int I>
void journal_g(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    journal(I, fmt, ap);
    va_end(ap);
}
template <int I>
int lire_g(const char* k, char* out, size_t cap) { return reglage_lire(I, k, out, cap); }
template <int I>
int ecrire_g(const char* k, const char* v) { return reglage_ecrire(I, k, v); }
template <int I>
const void* extension_g(const char* nom, uint32_t version) { return ui_extension(I, nom, version); }   // ui_mods.cpp
struct Propres {
    void (*log)(const char*, ...);
    int (*lire)(const char*, char*, size_t);
    int (*ecrire)(const char*, const char*);
    const void* (*extension)(const char*, uint32_t);
};
template <size_t... I>
constexpr std::array<Propres, sizeof...(I)> faire_propres(std::index_sequence<I...>) {
    return {{Propres{&journal_g<(int)I>, &lire_g<(int)I>, &ecrire_g<(int)I>, &extension_g<(int)I>}...}};
}
constexpr std::array<Propres, kGreffons> kPropres = faire_propres(std::make_index_sequence<kGreffons>{});

// cfg_get : variable d'environnement, sinon la clé de recomp.ini (RECOMP_SHOW_FPS → show_fps) ; chaînes gardées
std::mutex g_cfg_mx;
std::map<std::string, std::unique_ptr<std::string>> g_cfg;
std::string g_journal;   // chemin absolu de recomp_run.log (plugin_chemin_journal)
const char* api_cfg_get(const char* name) {
    if (!name) return nullptr;
    // valeurs du runtime, sans clé dans recomp.ini : journal du jeu, dossier des sauvegardes (rapport de bug d'un mod)
    if (!strcmp(name, "RECOMP_LOG_PATH")) return g_journal.empty() ? nullptr : g_journal.c_str();
    if (!strcmp(name, "RECOMP_SAVE_DIR")) {
        static const std::string d = save_dir_path();
        return d.c_str();
    }
    if (const char* e = getenv(name)) return e;
    std::string cle = name;
    if (cle.rfind("RECOMP_", 0) == 0) cle = cle.substr(7);
    for (char& ch : cle) ch = (char)tolower((unsigned char)ch);
    std::lock_guard<std::mutex> lk(g_cfg_mx);
    if (auto it = g_cfg.find(cle); it != g_cfg.end()) return it->second ? it->second->c_str() : nullptr;
    std::unique_ptr<std::string> val;
    if (FILE* f = fopen(settings().file.c_str(), "rb")) {
        char b[4096];
        while (fgets(b, sizeof b, f)) {
            const std::string l = b;
            const size_t eq = l.find('=');
            if (eq == std::string::npos) continue;
            std::string k = trim(l.substr(0, eq));
            for (char& ch : k) ch = (char)tolower((unsigned char)ch);
            if (k == cle) val = std::make_unique<std::string>(trim(l.substr(eq + 1)));
        }
        fclose(f);
    }
    const char* r = val ? val->c_str() : nullptr;
    g_cfg[cle] = std::move(val);
    return r;
}

int api_guest_modules() { return (int)g_modules.size(); }
uint64_t api_guest_symbol(const char* name) { return name ? find_export(name) : 0; }
uint64_t api_module_base(const char* name) {
    for (auto& m : g_modules)
        if (name && m.name == name) return m.base;
    return 0;
}

bool dans_un_module(uint64_t a) { return module_at(a) != nullptr; }

int api_override_symbol(const char* name, SarGuestFn fn) {
    if (!g_ouvert || !name || !fn) {
        HLOG("mod", "[%s] override_symbol(%s) refused: %s", nom_courant(), name ? name : "NULL",
             !g_ouvert ? "only from sar_plugin_init or on_game_loaded" : "no function");
        return 0;
    }
    bool vu = false;
    for (auto& m : g_modules)
        for (auto& [n, a] : m.exports)
            if (n == name && rt_lookup(a)) {
                g_remplacements.push_back(Remplacement{g_courant, name, a, fn});
                vu = true;
            }
    if (!vu) HLOG("mod", "[%s] override_symbol(%s) refused: no module defines it", nom_courant(), name);
    return vu ? 1 : 0;
}
SarGuestFn api_stock(const char* name) {
    if (!name) return nullptr;
    const uint64_t a = find_export(name);
    auto it = g_stock.find(a);
    return it == g_stock.end() ? nullptr : reinterpret_cast<SarGuestFn>(it->second);
}
void api_on_game_loaded(void (*cb)(void*), void* user) {
    if (g_ouvert && cb) g_charges.push_back({g_courant, cb, user});
    else HLOG("mod", "[%s] on_game_loaded refused: only from sar_plugin_init", nom_courant());
}
int api_override_address(uint64_t addr, SarGuestFn fn) {
    const char* pourquoi = !g_ouvert ? "only from sar_plugin_init or on_game_loaded"
                           : !fn ? "no function"
                           : !dans_un_module(addr) || !rt_lookup(addr) ? "no recompiled function starts there"
                                                                     : nullptr;
    if (pourquoi) {
        HLOG("mod", "[%s] override_address(0x%llx) refused: %s", nom_courant(), (unsigned long long)addr, pourquoi);
        return 0;
    }
    g_remplacements.push_back(Remplacement{g_courant, "", addr, fn});
    return 1;
}

uint64_t api_call(SarCpu* c, uint64_t fn, int n, ...) {
    CPUState* ctx = reinterpret_cast<CPUState*>(c);
    if (!ctx || !rt_lookup(fn)) {
        HLOG("mod", "call(0x%llx) refused: %s", (unsigned long long)fn, ctx ? "no function there" : "no CPU state");
        return 0;
    }
    va_list ap;
    va_start(ap, n);
    for (int i = 0; i < std::min(n, 8); i++) ctx->x[i] = va_arg(ap, uint64_t);
    va_end(ap);
    call_guest(ctx, fn);
    return ctx->x[0];
}
uint64_t api_call_original(SarCpu* c) {
    CPUState* ctx = reinterpret_cast<CPUState*>(c);
    Pos p;
    if (!ctx || !pos_actuelle(ctx, &p)) {
        static std::atomic<bool> dit{false};
        if (!dit.exchange(true)) HLOG("mod", "call_original outside an override: ignored");
        return c ? c->x[0] : 0;
    }
    if (p.maillon > 0) {
        lancer_maillon(ctx, p.place, p.maillon - 1);
    } else {
        // bas de la chaîne : le remplacement du runtime ou le code du jeu ; ni l'un ni l'autre n'appelle call_original,
        // et un appel à une autre adresse remplacée passe par son propre tremplin
        const uint64_t id = pos_entrer(ctx, p.place, -1);
        ctx->pc = g_places[p.place].addr;
        g_places[p.place].origine(ctx);
        pos_sortir(ctx, id);
    }
    return ctx->x[0];
}
SarCpu* api_current_cpu() { return reinterpret_cast<SarCpu*>(current_ctx()); }
int api_core_away() { return 0; }   // pas de cœur virtuel : les fils du jeu sont des fils de l'hôte
void api_core_back(int*) {}

void api_notice(const char* texte, int secondes) {
    if (texte) menu::avis(texte, secondes);
}

int api_on_exit(void (*cb)(void*), void* user) {
    if (!cb) return 0;
    std::lock_guard<std::mutex> lk(g_fin_mx);
    g_fins.push_back({g_ouvert ? g_courant : -1, cb, user});
    return 1;
}
void api_quit() { menu::hote::quitter(); }
void api_game_clock(uint64_t* ticks, uint64_t* mono_ns) {
    if (ticks) *ticks = g_image.load(std::memory_order_relaxed);
    if (mono_ns)
        *mono_ns = (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(
                       std::chrono::steady_clock::now().time_since_epoch()).count();
}

int api_is_hooked(uint64_t addr) { return g_accroches.count(addr) ? 1 : 0; }
int api_guest_exports(const char* module, SarExportFn cb, void* user) {
    if (!cb) return 0;
    int n = 0;
    for (auto& m : g_modules) {
        if (module && m.name != module) continue;
        for (auto& [nom, a] : m.exports) {
            cb(m.name.c_str(), nom.c_str(), a, user);
            n++;
        }
    }
    return n;
}
int api_function_starts(const char* module, SarFunctionFn cb, void* user) {
    if (!cb) return 0;
    int n = 0;
    for (auto& [a, fn] : rt_dispatch_table()) {
        (void)fn;
        const Module* m = module_at(a);
        if (!m || (module && m->name != module)) continue;
        cb(m->name.c_str(), a, g_accroches.count(a) ? 1 : 0, user);
        n++;
    }
    return n;
}
int api_input_filter(SarPadFn f, void* user) {
    if (!g_ouvert || !f) return 0;
    g_filtres.push_back({g_courant, f, user});
    return 1;
}
int api_on_guest_frame(void (*cb)(SarCpu*, uint64_t, void*), void* user) {
    if (!g_ouvert || !cb) return 0;
    g_images.push_back({g_courant, cb, user});
    return 1;
}
std::atomic<bool> g_session{false};
int api_session_lock(int locked) {
    const bool avant = g_session.exchange(locked != 0);
    if (avant != (locked != 0)) {
        HLOG("mod", "session lock %s", locked ? "held: key script, input record and autopress off" : "released");
        if (locked && settings().refresh_rate != 60)
            HLOG("mod", "warning: the virtual screen runs at %d Hz, not 60: online peers may step at another rate",
                 settings().refresh_rate);
    }
    return avant ? 1 : 0;
}

// ---------------------------------------------------------------- registres vectoriels, fibres
int api_vreg_get(const SarCpu* c, int n, void* out16) {
    if (!c || !out16 || n < 0 || n > 31) return 0;
    memcpy(out16, &reinterpret_cast<const CPUState*>(c)->v[n], 16);
    return 1;
}
int api_vreg_set(SarCpu* c, int n, const void* in16) {
    if (!c || !in16 || n < 0 || n > 31) return 0;
    memcpy(&reinterpret_cast<CPUState*>(c)->v[n], in16, 16);
    return 1;
}
int api_fiber_to_thread(SarCpu* c) {
    CPUState* ctx = reinterpret_cast<CPUState*>(c);
    if (!ctx || ctx != current_ctx()) {
        static std::atomic<int> dits{0};
        if (dits++ < 5) HLOG("mod", "fiber_to_thread refused: not the calling guest thread's SarCpu");
        return 0;
    }
    fibre_vers_contexte_du_fil(ctx);
    return 1;
}

// ---------------------------------------------------------------- mémoire invitée des greffons
// 64 Mo dans la zone noyau (adresses sur 39 bits, comme toute la mémoire du jeu), engagés à la demande ; premier bloc
// libre qui convient, blocs voisins fusionnés à la libération. Rien n'y est jamais rendu au jeu.
constexpr uint64_t kTasTaille = 64ull << 20;
std::mutex g_tas_lk;
uint64_t g_tas = 0;                            // 0 : pas encore réservé, ~0 : réservation impossible
std::map<uint64_t, uint64_t> g_tas_libres;     // adresse → taille
std::unordered_map<uint64_t, uint64_t> g_tas_pris;
uint64_t api_guest_alloc(size_t taille) {
    if (!taille || taille > kTasTaille) return 0;
    const uint64_t t = (taille + 15) & ~15ull;
    std::lock_guard<std::mutex> lk(g_tas_lk);
    if (!g_tas) {
        const uint64_t a = mem_find_free(KMISC_BASE + KMISC_SIZE / 2, USER_EXC_CTX, kTasTaille, 0x10000);
        if (a && mem_commit_lazy(a, kTasTaille)) {
            mem_set(a, kTasTaille, MS_NORMAL, MP_RW);
            g_tas = a;
            g_tas_libres[a] = kTasTaille;
            HLOG("mod", "guest memory for plugins: 0x%llx (%llu MiB)", (unsigned long long)a,
                 (unsigned long long)(kTasTaille >> 20));
        } else {
            g_tas = ~0ull;
            HLOG("mod", "guest_alloc: no room for the plugins' guest memory");
        }
    }
    for (auto it = g_tas_libres.begin(); it != g_tas_libres.end(); ++it) {
        if (it->second < t) continue;
        const uint64_t a = it->first, reste = it->second - t;
        g_tas_libres.erase(it);
        if (reste) g_tas_libres[a + t] = reste;
        g_tas_pris[a] = t;
        memset((void*)a, 0, t);
        return a;
    }
    static std::atomic<int> dits{0};
    if (dits++ < 5) HLOG("mod", "guest_alloc(%llu): out of plugin guest memory", (unsigned long long)taille);
    return 0;
}
void api_guest_free(uint64_t a) {
    if (!a) return;
    std::lock_guard<std::mutex> lk(g_tas_lk);
    auto p = g_tas_pris.find(a);
    if (p == g_tas_pris.end()) {
        static std::atomic<int> dits{0};
        if (dits++ < 5) HLOG("mod", "guest_free(0x%llx): not a guest_alloc block, ignored", (unsigned long long)a);
        return;
    }
    uint64_t debut = a, taille = p->second;
    g_tas_pris.erase(p);
    auto suiv = g_tas_libres.lower_bound(debut);
    if (suiv != g_tas_libres.end() && suiv->first == debut + taille) {
        taille += suiv->second;
        suiv = g_tas_libres.erase(suiv);
    }
    if (suiv != g_tas_libres.begin()) {
        auto prec = std::prev(suiv);
        if (prec->first + prec->second == debut) {
            prec->second += taille;
            return;
        }
    }
    g_tas_libres[debut] = taille;
}

// ---------------------------------------------------------------- chargement
std::vector<std::string> mods_actives(int argc, char** argv) {
    std::string liste = settings().mods;
    if (const char* e = getenv("RECOMP_MODS")) liste += std::string(",") + e;
    for (int i = 1; i + 1 < argc; i++)
        if (!strcmp(argv[i], "--mod")) liste += std::string(",") + argv[++i];
    std::vector<std::string> out;
    size_t i = 0;
    while (i <= liste.size()) {
        size_t j = liste.find(',', i);
        if (j == std::string::npos) j = liste.size();
        const std::string m = trim(liste.substr(i, j - i));
        i = j + 1;
        if (m.empty()) continue;
        if (m == "." || m == ".." || m.find_first_of("\\/:") != std::string::npos) {
            HLOG("mod", "mod name '%s' refused (a folder name of mods/ is expected)", m.c_str());
            continue;
        }
        if (std::find(out.begin(), out.end(), m) == out.end()) out.push_back(m);
    }
    return out;
}

void* ouvrir_lib(const std::string& chemin, std::string* erreur) {
#ifdef _WIN32
    // les DLL dont dépend le greffon sont cherchées aussi dans son propre dossier
    HMODULE h = LoadLibraryExA(chemin.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
    if (!h) *erreur = "Windows error " + std::to_string(GetLastError());
    return (void*)h;
#else
    void* h = dlopen(chemin.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!h) *erreur = dlerror() ? dlerror() : "dlopen failed";
    return h;
#endif
}
void* symbole_lib(void* lib, const char* nom) {
#ifdef _WIN32
    return (void*)GetProcAddress((HMODULE)lib, nom);
#else
    return dlsym(lib, nom);
#endif
}
void fermer_lib(void* lib) {
#ifdef _WIN32
    FreeLibrary((HMODULE)lib);
#else
    dlclose(lib);
#endif
}

std::string lire_version() {
    std::string v = "?";
    if (FILE* f = fopen((parent(parent(dossier_exe())) + PSEP "VERSION").c_str(), "rb")) {
        char b[32] = {};
        if (fgets(b, sizeof b, f)) v = trim(b);
        fclose(f);
    }
    return v;
}

void lire_accroches() {
    const std::string full = dossier_exe();
    for (auto& m : g_modules) {
        FILE* f = fopen((full + PSEP + m.name + PSEP "hooks_built.txt").c_str(), "rb");
        if (!f) continue;
        char b[128];
        while (fgets(b, sizeof b, f)) {
            const std::string l = trim(b);
            if (l.empty() || l[0] == '#') continue;
            g_accroches.insert(strtoull(l.c_str(), nullptr, 16));
        }
        fclose(f);
    }
}

// RECOMP_DUMP_SYMBOLS=fichier : exports et débuts de fonctions (pour un désassembleur), une ligne chacun
void ecrire_symboles(const char* chemin) {
    FILE* f = fopen(chemin, "w");
    if (!f) {
        HLOG("mod", "RECOMP_DUMP_SYMBOLS: cannot write %s", chemin);
        return;
    }
    fprintf(f, "# export <module> <address> <name>; func <module> <address> <hooked 0/1>\n");
    for (auto& m : g_modules)
        for (auto& [n, a] : m.exports) fprintf(f, "export %s 0x%llx %s\n", m.name.c_str(), (unsigned long long)a, n.c_str());
    for (auto& [a, fn] : rt_dispatch_table()) {
        (void)fn;
        if (const Module* m = module_at(a))
            fprintf(f, "func %s 0x%llx %d\n", m->name.c_str(), (unsigned long long)a, g_accroches.count(a) ? 1 : 0);
    }
    fclose(f);
    HLOG("mod", "symbols written to %s (RECOMP_DUMP_SYMBOLS)", chemin);
}

void remplir_api(int i, const std::string& version) {
    static std::string s_version;
    s_version = version;
    Greffon& g = g_greffons[i];
    SarPluginApi& a = g.api;
    a.size = sizeof(SarPluginApi);
    a.version = SAR_PLUGIN_API_VERSION;
    a.port_version = s_version.c_str();
    a.game_version = kVersionJeu;
    a.game_id = kIdJeu;
    a.mod_dir = g.dossier.c_str();
    a.mod_name = g.mod.c_str();
    a.log = kPropres[(size_t)i].log;
    a.cfg_get = api_cfg_get;
    a.guest_modules = api_guest_modules;
    a.guest_symbol = api_guest_symbol;
    a.module_base = api_module_base;
    a.override_symbol = api_override_symbol;
    a.stock = api_stock;
    a.on_game_loaded = api_on_game_loaded;
    a.override_address = api_override_address;
    a.call = api_call;
    a.call_original = api_call_original;
    a.current_cpu = api_current_cpu;
    a.core_away = api_core_away;
    a.core_back = api_core_back;
    a.notice = api_notice;
    a.setting_get = kPropres[(size_t)i].lire;
    a.setting_set = kPropres[(size_t)i].ecrire;
    a.on_exit = api_on_exit;
    a.quit = api_quit;
    a.game_clock = api_game_clock;
    a.is_hooked = api_is_hooked;
    a.guest_exports = api_guest_exports;
    a.function_starts = api_function_starts;
    a.input_filter = api_input_filter;
    a.on_guest_frame = api_on_guest_frame;
    a.session_lock = api_session_lock;
    a.extension = kPropres[(size_t)i].extension;   // « ui » (ui_mods.cpp)
    a.vreg_get = api_vreg_get;
    a.vreg_set = api_vreg_set;
    a.fiber_to_thread = api_fiber_to_thread;
    a.guest_alloc = api_guest_alloc;
    a.guest_free = api_guest_free;
}

// Un greffon : chargé, puis sar_plugin_init ; faux s'il refuse ou ne se charge pas (message pour le joueur dans `msg`)
bool charger_greffon(const std::string& mod, const std::string& dossier, const std::string& fichier,
                     const std::string& version, std::string* msg) {
    if (g_n >= kGreffons) {
        *msg = mod + ": too many plugin libraries (" + std::to_string(kGreffons) + " at most)";
        return false;
    }
    const std::string chemin = dossier + PSEP "plugin" PSEP + fichier;
    std::string err;
    void* lib = ouvrir_lib(chemin, &err);
    if (!lib) {
        *msg = mod + ": " + fichier + " cannot be loaded (" + err + ")";
        return false;
    }
    auto init = reinterpret_cast<SarPluginInit>(symbole_lib(lib, "sar_plugin_init"));
    if (!init) {   // une bibliothèque du mod sans point d'entrée (dépendance d'un greffon) : laissée chargée, sans bruit
        HLOG("mod", "%s: %s has no sar_plugin_init (a library of the mod, not a plugin)", mod.c_str(), fichier.c_str());
        return true;
    }
    const int i = g_n++;
    Greffon& g = g_greffons[i];
    g.mod = mod;
    g.fichier = fichier;
    g.dossier = dossier;
    g.lib = lib;
    remplir_api(i, version);
    g_courant = i;
    const char* message = nullptr;
    const int r = init(&g.api, SAR_PLUGIN_API_VERSION, &message);
    g_courant = -1;
    if (r != 0) {
        refuser_inscriptions(i);
        ui_oublier(i);
        *msg = mod + ": " + (message && *message ? message : "the plugin declined to load (code " + std::to_string(r) + ")");
        // la bibliothèque reste chargée : un fil qu'elle aurait lancé avant de refuser ne doit pas perdre son code
        g.lib = nullptr;
        return false;
    }
    HLOG("mod", "%s: %s loaded (plugin API %d)", mod.c_str(), fichier.c_str(), SAR_PLUGIN_API_VERSION);
    // l'export facultatif sar_ui_init (plugin/sar_ui.h) : la table « ui » ; un refus laisse l'interface du greffon de côté
    using SarUiInitFn = int (*)(const void*, uint32_t, const char**);
    if (auto ui_init = reinterpret_cast<SarUiInitFn>(symbole_lib(lib, "sar_ui_init"))) {
        if (const void* ui = ui_extension(i, "ui", 1)) {
            const char* m = nullptr;
            g_courant = i;
            const int ru = ui_init(ui, 1, &m);
            g_courant = -1;
            if (ru != 0) {
                HLOG("mod", "%s: sar_ui_init declined (%s): the plugin goes on without its UI", mod.c_str(), m && *m ? m : "no message");
                ui_oublier(i);
            }
        }
    }
    return true;
}

// Inscrit les remplacements : un tremplin par adresse, la chaîne dans l'ordre d'inscription
int inscrire_remplacements() {
    std::unordered_map<uint64_t, int> place_de;
    for (const Remplacement& r : g_remplacements) {
        auto it = place_de.find(r.addr);
        int n;
        if (it != place_de.end()) {
            n = it->second;
        } else {
            if (g_nplaces >= kPlaces) {
                HLOG("mod", "[%s] override of %s refused: %d addresses replaced at most", g_greffons[r.greffon].mod.c_str(),
                     symbolize(r.addr).c_str(), kPlaces);
                continue;
            }
            RecompFn orig = rt_lookup(r.addr);
            if (!orig) continue;   // vérifié à l'inscription
            n = g_nplaces++;
            g_places[n].addr = r.addr;
            g_places[n].origine = orig;
            place_de[r.addr] = n;
        }
        g_places[n].chaine.push_back(r.fn);
        HINFO("mod", "[%s] %s replaced", g_greffons[r.greffon].mod.c_str(), symbolize(r.addr).c_str());
    }
    for (int n = 0; n < g_nplaces; n++) {
        RecompFn t = kTremplins[(size_t)n];
        uint64_t a = g_places[n].addr;
        rt_register_functions(&a, &t, 1);   // inscrit après tout le reste : l'emporte au tri de rt_dispatch_finalize
        if (!g_accroches.count(a)) {
            static int dits = 0;
            if (dits++ < 20)
                HLOG("mod", "%s is not hooked at build time: only its indirect calls reach the plugin",
                     symbolize(a).c_str());
        }
    }
    return g_nplaces;
}

}  // namespace

// ---------------------------------------------------------------- interface (plugin.h)
void plugin_chemin_journal(const char* chemin) {
    if (!chemin) return;
#ifdef _WIN32
    char abs[MAX_PATH];
    g_journal = _fullpath(abs, chemin, sizeof abs) ? abs : chemin;
#else
    char* abs = realpath(chemin, nullptr);
    g_journal = abs ? abs : chemin;
    free(abs);
#endif
}

void plugin_charger(int argc, char** argv) {
    const char* dump = getenv("RECOMP_DUMP_SYMBOLS");
    std::vector<std::string> mods = mods_actives(argc, argv);
    // relevé des shaders pendant la construction (preparer.py, fenêtre cachée) et RECOMP_NO_MODS : aucun greffon
    if (!mods.empty() && (getenv("RECOMP_WINDOW_HIDDEN") || getenv("RECOMP_NO_MODS"))) {
        HLOG("mod", "%zu mod(s) enabled but not loaded (%s)", mods.size(),
             getenv("RECOMP_NO_MODS") ? "RECOMP_NO_MODS" : "hidden window: shader survey of the build");
        mods.clear();
    }
    if (mods.empty() && !getenv("RECOMP_NO_MODS") && !getenv("RECOMP_WINDOW_HIDDEN"))
        HLOG("mod", "no mod enabled");   // (chaque journal dit ainsi si la partie avait des mods)
    if (mods.empty() && !dump) return;   // sans mod : rien ne change dans la table du dispatch

    // remplacements du runtime : une adresse inscrite deux fois (module, puis HLE) ; la dernière inscription est celle
    // du runtime (la table n'a pas encore été triée : ordre d'inscription intact)
    {
        std::unordered_map<uint64_t, RecompFn> vus;
        for (auto& [a, fn] : rt_dispatch_table()) {
            if (vus.count(a)) g_stock[a] = fn;
            vus[a] = fn;
        }
    }
    rt_dispatch_finalize();   // tri : rt_lookup répond (le runtime l'emporte sur le module)
    lire_accroches();
    if (dump) ecrire_symboles(dump);
    if (mods.empty()) return;

    const std::string version = lire_version();
    const std::string dossier_mods =
        getenv("RECOMP_MODS_DIR") ? std::string(getenv("RECOMP_MODS_DIR")) : racine() + PSEP "mods";
#ifdef _WIN32
    const char* ext = ".dll";
#else
    const char* ext = ".so";
#endif
    std::vector<std::string> refus;
    g_ouvert = true;
    for (const std::string& mod : mods) {
        const std::string dossier = dossier_mods + PSEP + mod;
        const std::vector<std::string> libs = fichiers(dossier + PSEP "plugin", ext);
        decrire_mod(mod, dossier, libs);
        if (libs.empty()) {
            HLOG("mod", "%s: no plugin library in %s" PSEP "plugin", mod.c_str(), dossier.c_str());
            continue;
        }
        for (const std::string& f : libs) {
            std::string msg;
            if (!charger_greffon(mod, dossier, f, version, &msg)) {
                HLOG("mod", "plugin not loaded: %s", msg.c_str());
                refus.push_back(msg);
            }
        }
    }
    // on_game_loaded, dans l'ordre d'inscription ; un rappel peut encore remplacer
    for (size_t k = 0; k < g_charges.size(); k++) {
        g_courant = g_charges[k].greffon;
        g_charges[k].fn(g_charges[k].user);
    }
    g_courant = -1;
    g_ouvert = false;
    const int n = inscrire_remplacements();
    // g_n compte aussi les greffons qui ont refusé (lib remise à nul) : seuls ceux qui ont accepté sont comptés
    int charges = 0;
    for (int k = 0; k < g_n; k++) charges += g_greffons[k].lib != nullptr;
    HLOG("mod", "%d plugin(s) loaded, %zu not loaded, %zu override(s) at %d address(es), %zu hooked function(s) in the build",
         charges, refus.size(), g_remplacements.size(), n, g_accroches.size());
    if (!refus.empty()) {
        std::string t = refus[0];
        if (refus.size() > 1) t += " (and " + std::to_string(refus.size() - 1) + " more: see recomp_run.log)";
        menu::avis(t, 15);
    }
}

void plugin_filtrer_pad(int joueur, uint64_t* boutons, int32_t* lx, int32_t* ly, int32_t* rx, int32_t* ry) {
    if (g_filtres.empty()) return;
    SarPad p{};
    p.size = sizeof p;
    p.player = joueur;
    p.buttons = *boutons;
    p.lx = *lx, p.ly = *ly, p.rx = *rx, p.ry = *ry;
    for (auto& f : g_filtres) f.fn(&p, f.user);
    *boutons = p.buttons;
    *lx = p.lx, *ly = p.ly, *rx = p.rx, *ry = p.ry;
}

void plugin_image(CPUState* ctx, uint64_t image) {
    g_image.store(image, std::memory_order_relaxed);
    if (g_images.empty() || !ctx) return;
    // l'appel en cours (nvnQueuePresentTexture) relit ses arguments après : état CPU rendu tel quel
    CPUState sauve = *ctx;
    for (auto& f : g_images) f.fn(reinterpret_cast<SarCpu*>(ctx), image, f.user);
    *ctx = sauve;
}

// ---- pour l'interface des mods (ui_mods.cpp)
int plugin_nombre() { return g_n; }
bool plugin_actif(int g) { return g >= 0 && g < g_n && g_greffons[g].lib != nullptr; }
const char* plugin_mod(int g) { return g >= 0 && g < g_n ? g_greffons[g].mod.c_str() : ""; }
const char* plugin_dossier(int g) { return g >= 0 && g < g_n ? g_greffons[g].dossier.c_str() : ""; }
void plugin_journal_v(int g, const char* fmt, va_list ap) { journal(g, fmt, ap); }
int plugin_reglage_lire(int g, const char* k, char* out, size_t cap) { return reglage_lire(g, k, out, cap); }
int plugin_reglage_ecrire(int g, const char* k, const char* v) { return reglage_ecrire(g, k, v); }
std::string plugin_dossier_donnees(int g) {
    if (g < 0 || g >= g_n) return "";
    std::string d = parent(save_dir_path()) + PSEP "mod-data";
    creer_dossier(d);
    d += PSEP + g_greffons[g].mod;
    creer_dossier(d);
    for (char& c : d)
        if (c == '\\') c = '/';   // sar_ui.h : « / » entre les parties
    return d;
}
const char* plugin_version_port() { return g_n ? g_greffons[0].api.port_version : ""; }

bool plugin_session_verrouillee() { return g_session.load(std::memory_order_relaxed); }

void plugin_fin() {
    static std::atomic<bool> fait{false};
    if (fait.exchange(true)) return;
    std::vector<Rappel<void (*)(void*)>> fins;
    {
        std::lock_guard<std::mutex> lk(g_fin_mx);
        fins = g_fins;
    }
    if (fins.empty() && !g_n) return;
    // sur un fil à part, 2 s au plus : un greffon qui ne rend pas la main ne retient pas la fermeture du jeu.
    // on_close de l'interface (ui_mods.cpp) d'abord, puis on_exit
    auto etat = std::make_shared<std::pair<std::mutex, std::condition_variable>>();
    auto fini = std::make_shared<bool>(false);
    std::thread([fins, etat, fini] {
        ui_fermer_tout();
        for (auto& f : fins) f.fn(f.user);
        std::lock_guard<std::mutex> lk(etat->first);
        *fini = true;
        etat->second.notify_all();
    }).detach();
    std::unique_lock<std::mutex> lk(etat->first);
    if (!etat->second.wait_for(lk, std::chrono::seconds(2), [&] { return *fini; }))
        HLOG("mod", "on_exit: a plugin did not return within 2 s, the game closes anyway");
}

}  // namespace hos
