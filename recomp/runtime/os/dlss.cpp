// DLSS de NVIDIA (2026-11-12) : DLAA et super résolution par NGX, la couche du pilote NVIDIA qui charge le DLSS
// (nvngx_dlss.dll) et l'exécute dans nos tampons de commandes Vulkan.
//
//  * cœur NGX : _nvngx.dll du dossier du pilote (registre : NGXCore), chargé dynamiquement ; ses fonctions
//    NVSDK_NGX_VULKAN_* sont appelées directement (pas de bibliothèque statique : le SDK n'en fournit que pour MSVC) ;
//  * nvngx_dlss.dll : cherché par NGX dans les dossiers donnés ici (RECOMP_DLSS_DIR, dossier de l'exécutable, son
//    sous-dossier dlss, puis les outils du paquet, <racine>\outils\dlss, et des sources, <racine>\recomp\outils\dlss),
//    avant son propre cache ; fourni dans le paquet depuis la 1.1.0 (launcher/outils.py), sous la licence de NVIDIA ;
//  * modèle : préréglage NGX J ou K (DLSS 4, transformeur) ou L ou M (DLSS 4.5, transformeur de 2e génération),
//    recomp.ini dlss_model (J et L choisis par le joueur depuis le 2026-12-05) ;
//    RECOMP_DLSS_PRESET=<lettre> (essais) en impose un autre ;
//  * branchement : vk_render.cpp (dlss_taa) remplace la passe taa_resolve du moteur par une évaluation du DLSS.
// Le DLSS ne sert que sur une carte NVIDIA RTX (GeForce 20 et suivantes) ; partout ailleurs, ou si quelque chose
// manque, le jeu garde son propre anticrénelage temporel et le journal dit pourquoi (« dlss »).
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include "hos.h"   // avant <windows.h>, comme settings.cpp (GPTR)
#include "settings.h"

#ifdef _WIN32
#include <windows.h>
#include <bcrypt.h>
#else
#include "plat_linux.h"
#include <dirent.h>
#include <dlfcn.h>
#include <sys/stat.h>
#endif
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

#include "dlss.h"
#include "fsr.h"

#include <array>
#include <atomic>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

namespace hos {
namespace vkr {
bool carte_prevue(std::string* nom, uint32_t* fabricant);   // vk_render.cpp (vk_render.h tire les en-têtes NVN)
}
namespace dlss {
namespace {

// ---------------------------------------------------------------- interface C de NGX
// Disposition des structures et valeurs de l'interface NGX (SDK DLSS 310.9), redéclarées ici : le recomp n'inclut
// aucun fichier du SDK.
typedef unsigned Res;
bool reussi(Res r) { return (r & 0xFFF00000u) != 0xBAD00000u; }
constexpr int VERSION_API = 0x15;
constexpr int FONCTION_SUPER_RESOLUTION = 1;
constexpr int QUALITE_PERF = 0, QUALITE_EQUILIBRE = 1, QUALITE_QUALITE = 2, QUALITE_ULTRA_PERF = 3, QUALITE_DLAA = 5;
constexpr int DRAPEAU_MV_BASSE_RES = 1 << 1, DRAPEAU_PROFONDEUR_INVERSEE = 1 << 3;
struct ListeChemins {
    const wchar_t* const* chemins;
    unsigned n;
};
typedef void (*RappelJournal)(const char* message, int niveau, int fonction);
struct InfoJournal {
    RappelJournal rappel;
    int niveau;   // 0 coupé, 1 activé, 2 détaillé
    bool seul;    // rien d'autre que le rappel
};
struct InfoCommune {
    ListeChemins chemins;
    void* interne;
    InfoJournal journal;
};
struct Projet {
    const char* id;
    int moteur;   // 0 : moteur maison
    const char* version;
};
struct Identite {
    int type;   // 1 : identifiant de projet
    union {
        Projet projet;
        unsigned long long app;
    } v;
};
struct Decouverte {
    int version_api;
    int fonction;
    Identite ident;
    const wchar_t* donnees;
    const InfoCommune* info;
};
struct RessourceVk {
    union {
        struct {
            VkImageView vue;
            VkImage image;
            VkImageSubresourceRange plage;
            VkFormat format;
            unsigned w, h;
        } img;
        struct {
            VkBuffer tampon;
            unsigned taille;
        } tampon;
    } r;
    int type;   // 0 : vue d'image
    bool lecture_ecriture;
};
RessourceVk ressource(const Image& im, bool ecriture) {
    RessourceVk r{};
    r.r.img = {im.vue, im.image, {im.aspect, 0, 1, 0, 1}, im.format, im.w, im.h};
    r.lecture_ecriture = ecriture;
    return r;
}
static_assert(sizeof(Identite) == 32 && sizeof(Decouverte) == 56 && sizeof(InfoCommune) == 40 &&
                  sizeof(RessourceVk) == 56,
              "disposition des structures NGX");
// Table de paramètres de NGX : objet C++ du pilote, appelé par sa table virtuelle (convention x64 de Windows, `this`
// en premier). Emplacements : Set(void*) 0, Set(int) 3, Set(unsigned) 4, Set(float) 6, Get(void**) 8, Get(int*) 11,
// Get(unsigned*) 12.
// Linux : pilote compilé par GCC (ABI Itanium) : les fonctions virtuelles sont dans l'ordre de leur déclaration
// (nvsdk_ngx_params.h : Set ull, float, double, unsigned, int, D3D11, D3D12, void* ; puis les Get), alors que MSVC
// range chaque groupe de surcharges à l'envers ; `this` reste en premier (convention System V).
#ifdef _WIN32
enum { V_SET_PTR = 0, V_SET_I = 3, V_SET_UI = 4, V_SET_F = 6, V_GET_I = 11, V_GET_UI = 12 };
#else
enum { V_SET_PTR = 7, V_SET_I = 4, V_SET_UI = 3, V_SET_F = 1, V_GET_I = 12, V_GET_UI = 11 };
#endif
struct Parametres;
void** vt(Parametres* p) { return *(void***)p; }
void p_ptr(Parametres* p, const char* n, void* v) { ((void (*)(Parametres*, const char*, void*))vt(p)[V_SET_PTR])(p, n, v); }
void p_i(Parametres* p, const char* n, int v) { ((void (*)(Parametres*, const char*, int))vt(p)[V_SET_I])(p, n, v); }
void p_ui(Parametres* p, const char* n, unsigned v) { ((void (*)(Parametres*, const char*, unsigned))vt(p)[V_SET_UI])(p, n, v); }
void p_f(Parametres* p, const char* n, float v) { ((void (*)(Parametres*, const char*, float))vt(p)[V_SET_F])(p, n, v); }
Res g_i(Parametres* p, const char* n, int* v) { return ((Res(*)(Parametres*, const char*, int*))vt(p)[V_GET_I])(p, n, v); }
Res g_ui(Parametres* p, const char* n, unsigned* v) {
    return ((Res(*)(Parametres*, const char*, unsigned*))vt(p)[V_GET_UI])(p, n, v);
}

typedef Res (*F_Init)(const char*, int, const char*, const wchar_t*, VkInstance, VkPhysicalDevice, VkDevice,
                      PFN_vkGetInstanceProcAddr, PFN_vkGetDeviceProcAddr, int, const InfoCommune*);
typedef Res (*F_Params)(Parametres**);
typedef Res (*F_Creer)(VkDevice, VkCommandBuffer, int, Parametres*, void**);
typedef Res (*F_Evaluer)(VkCommandBuffer, void*, Parametres*, void*);
typedef Res (*F_Liberer)(void*);
typedef Res (*F_ExtInst)(const Decouverte*, uint32_t*, VkExtensionProperties**);
typedef Res (*F_ExtPer)(VkInstance, VkPhysicalDevice, const Decouverte*, uint32_t*, VkExtensionProperties**);
// NVSDK_NGX_VULKAN_RequiredExtensions, la question d'avant (sans fonction ni carte) : nombres et noms des extensions
// d'instance, puis de périphérique ; les noms restent à NGX
typedef Res (*F_ExtAvant)(unsigned*, const char***, unsigned*, const char***);
constexpr Res PAS_FAIT = 0xBAD00012u;   // « not implemented » (NVSDK_NGX_Result_FAIL_NotImplemented)

struct Etat {
    bool tente = false;      // cœur NGX cherché
    HMODULE coeur = nullptr;
    F_Init init = nullptr;
    F_Params capacites = nullptr, allouer = nullptr;
    F_Creer creer = nullptr;
    F_Evaluer evaluer = nullptr;
    F_Liberer liberer = nullptr;
    F_ExtInst ext_inst = nullptr;
    F_ExtPer ext_per = nullptr;
    F_ExtAvant ext_avant = nullptr;   // facultative (extensions_peripherique)
    bool extensions_ok = false;   // extensions de périphérique demandées par NGX toutes ajoutées
    bool pret = false;
    bool actif = true;              // activation NVIDIA pour la session, sur le fil du rendu
    VkDevice dev = VK_NULL_HANDLE;
    Parametres* params = nullptr;   // table des évaluations (allouée une fois)
    void* fonction = nullptr;       // fonction DLSS créée
    // fonctions remplacées, à libérer quand le GPU a fini la soumission indiquée (voir menage) : jamais pendant que
    // des commandes déjà enregistrées s'en servent encore (Area 6, 2026-11-12 : deux vues de tailles différentes,
    // fonction recréée deux fois par image et libérée sous une évaluation pas encore exécutée → GPU perdu)
    std::vector<std::pair<uint64_t, void*>> a_liberer;
    uint32_t rw = 0, rh = 0, ow = 0, oh = 0, cree_rw = 0, cree_rh = 0;
    int qualite = -1;
    bool echec_creation = false;    // création refusée pour ces tailles (nouvel essai si elles changent)
    std::wstring dossier_exe, donnees;
    std::wstring chemins_s[6];
    const wchar_t* chemins[6] = {};
    unsigned nchemins = 0;
    InfoCommune info{};
    Decouverte decouverte{};
    char desc[128] = "off";
};
Etat g;
const char* const PROJET = "4959de5f-0d41-49b2-ac9d-49c3c65aa74f";   // identifiant de projet de SpaceAnimalsRecomp

bool nr_demande_au_demarrage() { return settings().dlss != 0 && settings().dlss_modele == 5; }

#ifdef _WIN32
constexpr int FONCTION_RENDU_NEURONAL = 18;
constexpr wchar_t NR_RELAIS[] = L"sar_nvngx.dll_nr.dll";
enum class EtatNr { indisponible, absent, refuse, pret, actif, echec };
struct RenduNeuronal {
    using Init = Res (*)(FARPROC, uint64_t, const wchar_t*, VkInstance, VkPhysicalDevice, VkDevice, const void*, int);
    using Creer = Res (*)(FARPROC, VkCommandBuffer, int, Parametres*, void**);
    using Evaluer = Res (*)(FARPROC, VkCommandBuffer, void*, Parametres*, void*);
    using Liberer = Res (*)(FARPROC, void*);
    using DetruireParams = Res (*)(Parametres*);
    std::wstring signe, fp16;
    HMODULE module = nullptr, relais = nullptr;
    HANDLE fichier = INVALID_HANDLE_VALUE;
    FARPROC init_dll = nullptr, creer_dll = nullptr, evaluer_dll = nullptr, liberer_dll = nullptr;
    Init init = nullptr;
    Creer creer = nullptr;
    Evaluer evaluer = nullptr;
    Liberer liberer = nullptr;
    DetruireParams detruire_params = nullptr;
    PFN_vkCmdPipelineBarrier2 barriere = nullptr;
    bool direct = false, extensions = false;
    bool activee = false, reset = false;   // fil du rendu, comme la création et l'évaluation de la fonction
    Parametres* params = nullptr;
    void* fonction = nullptr;
    uint32_t largeur = 0, hauteur = 0;
    uint64_t serie = 0, fini = 0;
    std::atomic<EtatNr> etat{EtatNr::indisponible};
} nr;
#endif

void journal_ngx(const char* message, int niveau, int fonction) {
    std::string s = message ? message : "";
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r')) s.pop_back();
    HLOG("dlss", "NGX [%d/%d] %s", niveau, fonction, s.c_str());
}

#ifndef _WIN32
// Linux : le cœur NGX est libnvidia-ngx.so.1, installé avec le pilote NVIDIA (mêmes fonctions NVSDK_NGX_VULKAN_* que
// _nvngx.dll : c'est ce que charge libnvsdk_ngx.a, la bibliothèque Linux du SDK) ; le DLSS, libnvidia-ngx-dlss.so.<version>
// (SDK DLSS, lib/Linux_x86_64/rel), cherché dans les mêmes dossiers que nvngx_dlss.dll sous Windows.
std::string utf8(const std::wstring& w) {
    std::string s;
    for (wchar_t c : w) {
        const uint32_t u = (uint32_t)c;
        if (u < 0x80) s += (char)u;
        else if (u < 0x800) s += (char)(0xC0 | u >> 6), s += (char)(0x80 | (u & 63));
        else if (u < 0x10000) s += (char)(0xE0 | u >> 12), s += (char)(0x80 | ((u >> 6) & 63)), s += (char)(0x80 | (u & 63));
        else s += (char)(0xF0 | u >> 18), s += (char)(0x80 | ((u >> 12) & 63)), s += (char)(0x80 | ((u >> 6) & 63)), s += (char)(0x80 | (u & 63));
    }
    return s;
}
std::wstring large(const std::string& s) {   // (chemins : UTF-8 → wchar_t de Linux, 32 bits, comme l'attend NGX)
    std::wstring w;
    for (size_t i = 0; i < s.size();) {
        const unsigned char c = (unsigned char)s[i];
        uint32_t v = c;
        int k = c < 0x80 ? 0 : (c & 0xE0) == 0xC0 ? 1 : (c & 0xF0) == 0xE0 ? 2 : 3;
        if (k) v = c & (0x3F >> k);
        i++;
        for (int j = 0; j < k && i < s.size(); j++, i++) v = v << 6 | ((unsigned char)s[i] & 63);
        w += (wchar_t)v;
    }
    return w;
}
bool a_le_dlss(const std::string& d) {   // libnvidia-ngx-dlss.so.<version> dans ce dossier ?
    DIR* r = opendir(d.c_str());
    if (!r) return false;
    bool ok = false;
    while (dirent* e = readdir(r))
        if (!strncmp(e->d_name, "libnvidia-ngx-dlss.so.", 22)) ok = true;
    closedir(r);
    return ok;
}
bool charger_coeur() {
    if (g.tente) return g.coeur != nullptr;
    g.tente = true;
    char exe[4096] = {};
    const ssize_t k = readlink("/proc/self/exe", exe, sizeof exe - 1);
    std::string dossier = k > 0 ? std::string(exe, (size_t)k) : std::string(".");
    dossier = dossier.substr(0, dossier.find_last_of('/'));
    std::string racine = dossier;   // <racine>/recomp/build/full
    for (int i = 0; i < 3 && racine.find_last_of('/') != std::string::npos; i++) racine = racine.substr(0, racine.find_last_of('/'));
    std::string candidats[5];
    int nc = 0;
    if (const char* e = getenv("RECOMP_DLSS_DIR")) candidats[nc++] = e;
    candidats[nc++] = dossier;
    candidats[nc++] = dossier + "/dlss";
    candidats[nc++] = racine + "/outils/dlss";
    candidats[nc++] = racine + "/recomp/outils/dlss";
    for (int i = 0; i < nc; i++)
        if (a_le_dlss(candidats[i])) g.chemins_s[g.nchemins++] = large(candidats[i]);
    if (!g.nchemins) {
        HLOG("dlss", "libnvidia-ngx-dlss.so not found (next to recomp_main, in its dlss folder, in outils/dlss, or "
                     "RECOMP_DLSS_DIR): DLSS off, the game's anti-aliasing stays");
        return false;
    }
    for (unsigned i = 0; i < g.nchemins; i++) g.chemins[i] = g.chemins_s[i].c_str();
    g.coeur = dlopen("libnvidia-ngx.so.1", RTLD_NOW | RTLD_LOCAL);
    if (!g.coeur) {
        HLOG("dlss", "NVIDIA NGX not installed (libnvidia-ngx.so.1: %s): DLSS off; it comes with the NVIDIA driver",
             dlerror());
        return false;
    }
#define NGXF(champ, T, nom) g.champ = (T)dlsym(g.coeur, "NVSDK_NGX_VULKAN_" nom)
    NGXF(init, F_Init, "Init_ProjectID_Ext");
    NGXF(capacites, F_Params, "GetCapabilityParameters");
    NGXF(allouer, F_Params, "AllocateParameters");
    NGXF(creer, F_Creer, "CreateFeature1");
    NGXF(evaluer, F_Evaluer, "EvaluateFeature");
    NGXF(liberer, F_Liberer, "ReleaseFeature");
    NGXF(ext_inst, F_ExtInst, "GetFeatureInstanceExtensionRequirements");
    NGXF(ext_per, F_ExtPer, "GetFeatureDeviceExtensionRequirements");
    NGXF(ext_avant, F_ExtAvant, "RequiredExtensions");
#undef NGXF
    if (!g.init || !g.capacites || !g.allouer || !g.creer || !g.evaluer || !g.liberer || !g.ext_inst || !g.ext_per) {
        HLOG("dlss", "NVIDIA NGX core too old (missing Vulkan functions): DLSS off; update the NVIDIA driver");
        dlclose(g.coeur);
        g.coeur = nullptr;
        return false;
    }
    g.dossier_exe = large(dossier);
    g.donnees = g.dossier_exe + L"/ngx";
    mkdir((dossier + "/ngx").c_str(), 0755);
    static const bool journal = getenv("RECOMP_DLSS_LOG") != nullptr;   // journal détaillé de NGX
    g.info.chemins = {g.chemins, g.nchemins};
    g.info.journal = {journal ? journal_ngx : nullptr, journal ? 1 : 0, false};
    g.decouverte.version_api = VERSION_API;
    g.decouverte.fonction = FONCTION_SUPER_RESOLUTION;
    g.decouverte.ident.type = 1;
    g.decouverte.ident.v.projet = {PROJET, 0, "1.0"};
    g.decouverte.donnees = g.donnees.c_str();
    g.decouverte.info = &g.info;
    Dl_info di{};
    const char* ou = dladdr((void*)g.init, &di) && di.dli_fname ? di.dli_fname : "libnvidia-ngx.so.1";
    HLOG("dlss", "NVIDIA NGX core: %s; libnvidia-ngx-dlss.so in %s", ou, utf8(g.chemins_s[0]).c_str());
    return true;
}
#else
std::wstring registre(const wchar_t* cle, const wchar_t* valeur) {
    wchar_t b[1024];
    DWORD t = sizeof b;
    if (RegGetValueW(HKEY_LOCAL_MACHINE, cle, valeur, RRF_RT_REG_SZ | RRF_RT_REG_EXPAND_SZ, nullptr, b, &t) !=
        ERROR_SUCCESS)
        return L"";
    return b;
}
bool existe(const std::wstring& f) {
    const DWORD a = GetFileAttributesW(f.c_str());
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}
std::string utf8(const std::wstring& w) {
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), &s[0], n, nullptr, nullptr);
    return s;
}

void nr_fichiers() {
    if (modele_demande() != 'M') return;
    std::wstring chemins[2];
    wchar_t dossier[32768];
    const DWORD n = GetEnvironmentVariableW(L"RECOMP_DLSS_NR_DIR", dossier, 32768);
    if (n && n < 32768) {
        wchar_t absolu[32768];
        const DWORD taille = GetFullPathNameW(dossier, 32768, absolu, nullptr);
        if (taille && taille < 32768) chemins[0] = absolu;
    }
    chemins[1] = g.dossier_exe + L"\\dlss\\nr";
    for (const auto& racine : chemins) {
        if (racine.empty()) continue;
        if (nr.signe.empty() && existe(racine + L"\\nvngx_dlssnr.dll")) nr.signe = racine;
        const std::wstring fp16 = racine + L"\\fp16\\nvngx_dlssnr.dll";
        if (nr.fp16.empty() && existe(fp16)) nr.fp16 = fp16;
    }
}

bool nr_fp16_connu(HANDLE fichier) {
    constexpr std::array<unsigned char, 32> attendu = {
        0xcd, 0xfa, 0x6c, 0x1e, 0xc7, 0x84, 0x86, 0x71, 0x82, 0x16, 0x4c, 0x78, 0x36, 0xf3, 0x24, 0xf0,
        0x87, 0xb5, 0xc9, 0xf3, 0x74, 0xd0, 0xc9, 0xfe, 0x46, 0xf5, 0x49, 0x99, 0xfe, 0xab, 0xf3, 0xed};
    LARGE_INTEGER taille;
    if (!GetFileSizeEx(fichier, &taille) || taille.QuadPart != 276162560) return false;
    BCRYPT_ALG_HANDLE algo = nullptr;
    if (BCryptOpenAlgorithmProvider(&algo, BCRYPT_SHA256_ALGORITHM, nullptr, 0) < 0) return false;
    BCRYPT_HASH_HANDLE hash = nullptr;
    bool ok = BCryptCreateHash(algo, &hash, nullptr, 0, nullptr, 0, 0) >= 0;
    std::vector<unsigned char> bloc(1 << 20);
    while (ok) {
        DWORD lu = 0;
        ok = ReadFile(fichier, bloc.data(), (DWORD)bloc.size(), &lu, nullptr) != FALSE;
        if (!ok || !lu) break;
        ok = BCryptHashData(hash, bloc.data(), lu, 0) >= 0;
    }
    std::array<unsigned char, 32> empreinte{};
    ok = ok && BCryptFinishHash(hash, empreinte.data(), (ULONG)empreinte.size(), 0) >= 0;
    if (hash) BCryptDestroyHash(hash);
    BCryptCloseAlgorithmProvider(algo, 0);
    return ok && empreinte == attendu;
}

bool nr_meme_fichier(HMODULE module, HANDLE fichier) {
    wchar_t chemin[32768];
    const DWORD n = GetModuleFileNameW(module, chemin, 32768);
    if (!n || n >= 32768) return false;
    HANDLE charge = CreateFileW(chemin, FILE_READ_ATTRIBUTES, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (charge == INVALID_HANDLE_VALUE) return false;
    BY_HANDLE_FILE_INFORMATION a{}, b{};
    const bool pareil = GetFileInformationByHandle(fichier, &a) && GetFileInformationByHandle(charge, &b) &&
        a.dwVolumeSerialNumber == b.dwVolumeSerialNumber && a.nFileIndexHigh == b.nFileIndexHigh &&
        a.nFileIndexLow == b.nFileIndexLow;
    CloseHandle(charge);
    return pareil;
}

// Compatibilité FP16 de Longshot #2513 : modèle connu, appels Vulkan via le relais local.
bool nr_charger_fp16(VkInstance inst, VkPhysicalDevice pd, VkDevice dev) {
    HANDLE f = CreateFileW(nr.fp16.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                           FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    HMODULE module = nullptr, relais = nullptr;
    auto refus = [&] {
        if (module) FreeLibrary(module);
        if (relais) FreeLibrary(relais);
        CloseHandle(f);
        return false;
    };
    if (!nr_fp16_connu(f)) return refus();
    wchar_t chemin[32768];
    const DWORD n = GetFinalPathNameByHandleW(f, chemin, 32768, FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    if (!n || n >= 32768) return refus();
    const wchar_t* absolu = chemin;
    if (n > 6 && !wcsncmp(chemin, L"\\\\?\\", 4) && chemin[5] == L':') absolu += 4;
    constexpr DWORD recherche = LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32;
    relais = LoadLibraryExW((g.dossier_exe + L"\\" + NR_RELAIS).c_str(), nullptr, recherche);
    if (!relais) return refus();
    nr.init = reinterpret_cast<RenduNeuronal::Init>(GetProcAddress(relais, "sar_nr_init"));
    nr.creer = reinterpret_cast<RenduNeuronal::Creer>(GetProcAddress(relais, "sar_nr_create"));
    nr.evaluer = reinterpret_cast<RenduNeuronal::Evaluer>(GetProcAddress(relais, "sar_nr_evaluate"));
    nr.liberer = reinterpret_cast<RenduNeuronal::Liberer>(GetProcAddress(relais, "sar_nr_release"));
    if (!nr.init || !nr.creer || !nr.evaluer || !nr.liberer) return refus();
    module = LoadLibraryExW(absolu, nullptr, recherche);
    if (!module || !nr_meme_fichier(module, f)) return refus();
    nr.init_dll = GetProcAddress(module, "NVSDK_NGX_VULKAN_Init_Ext");
    nr.creer_dll = GetProcAddress(module, "NVSDK_NGX_VULKAN_CreateFeature");
    nr.evaluer_dll = GetProcAddress(module, "NVSDK_NGX_VULKAN_EvaluateFeature");
    nr.liberer_dll = GetProcAddress(module, "NVSDK_NGX_VULKAN_ReleaseFeature");
    if (!nr.init_dll || !nr.creer_dll || !nr.evaluer_dll || !nr.liberer_dll) return refus();
    nr.module = module;
    nr.relais = relais;
    nr.fichier = f;
    const Res r = nr.init(nr.init_dll, 0, g.donnees.c_str(), inst, pd, dev, nullptr, VERSION_API);
    // Une initialisation même partielle peut garder du travail dans la DLL jusqu'à la fin du processus.
    if (r == 1) return true;
    HLOG("dlss", "DLSS 5 FP16 initialization failed (0x%08x)", r);
    return false;
}

void nr_init(VkInstance inst, VkPhysicalDevice pd, VkDevice dev, PFN_vkGetDeviceProcAddr gdpa, Parametres* cap) {
    const bool demarrage = nr_demande_au_demarrage();
    if (modele_demande() != 'M' || (!demarrage && nr.signe.empty() && nr.fp16.empty())) return;
    const auto annoncer = [](EtatNr etat, const char* raison) {
        nr.etat = etat;
        HLOG("dlss", "DLSS 5: %s", raison);
    };
    nr.detruire_params = reinterpret_cast<RenduNeuronal::DetruireParams>(
        GetProcAddress(g.coeur, "NVSDK_NGX_VULKAN_DestroyParameters"));
    nr.barriere = reinterpret_cast<PFN_vkCmdPipelineBarrier2>(gdpa(dev, "vkCmdPipelineBarrier2"));
    if (!nr.detruire_params || !nr.barriere) {
        annoncer(EtatNr::indisponible, "required NGX or Vulkan entry point missing; DLSS 4.5 remains active");
        return;
    }
    int disponible = 0;
    if (!nr.signe.empty() && nr.extensions && reussi(g_i(cap, "DLSSNR.Available", &disponible)) && disponible) {
        annoncer(EtatNr::pret, "signed NGX runtime ready");
    } else if (!nr.fp16.empty()) {
        nr.direct = nr_charger_fp16(inst, pd, dev);
        if (nr.direct) annoncer(EtatNr::pret, "community FP16 runtime ready");
        else annoncer(EtatNr::refuse, "FP16 runtime rejected or unable to load; DLSS 4.5 remains active");
    } else if (nr.signe.empty()) {
        annoncer(EtatNr::absent, "nvngx_dlssnr.dll missing; DLSS 4.5 remains active");
    } else {
        annoncer(EtatNr::indisponible, "signed runtime unsupported by this GPU or driver; DLSS 4.5 remains active");
    }
    nr.activee = demarrage && nr.etat == EtatNr::pret;
}

void nr_relacher() {
    if (nr.fonction) {
        if (nr.direct) nr.liberer(nr.liberer_dll, nr.fonction);
        else g.liberer(nr.fonction);
        nr.fonction = nullptr;
    }
    if (nr.params) {
        nr.detruire_params(nr.params);
        nr.params = nullptr;
    }
}

// Cœur NGX du pilote et dossiers de nvngx_dlss.dll. Faux (et journal) si le DLSS ne peut pas servir.
bool charger_coeur() {
    if (g.tente) return g.coeur != nullptr;
    g.tente = true;
    std::wstring d = registre(L"SYSTEM\\CurrentControlSet\\Services\\nvlddmkm\\NGXCore", L"NGXPath");
    if (d.empty()) d = registre(L"SYSTEM\\CurrentControlSet\\Services\\nvlddmkm\\Parameters\\NGXCore", L"NGXPath");
    if (d.empty()) d = registre(L"SOFTWARE\\NVIDIA Corporation\\Global\\NGXCore", L"FullPath");
    if (d.empty()) {
        HLOG("dlss", "NVIDIA NGX not installed (no NVIDIA driver with DLSS support): DLSS off, the game's anti-aliasing stays");
        return false;
    }
    // nvngx_dlss.dll : RECOMP_DLSS_DIR, dossier de l'exécutable, sous-dossier dlss, puis outils du paquet et des sources
    // (l'exécutable est dans <racine>\recomp\build\full, ou <racine>\build\full dans les sources)
    wchar_t exe[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    g.dossier_exe = exe;
    g.dossier_exe = g.dossier_exe.substr(0, g.dossier_exe.find_last_of(L"\\/"));
    std::wstring racine = g.dossier_exe;
    for (int i = 0; i < 3 && racine.find_last_of(L"\\/") != std::wstring::npos; i++)
        racine = racine.substr(0, racine.find_last_of(L"\\/"));
    std::wstring candidats[5];
    int nc = 0;
    if (const char* e = getenv("RECOMP_DLSS_DIR")) {
        wchar_t w[MAX_PATH] = {};
        MultiByteToWideChar(CP_UTF8, 0, e, -1, w, MAX_PATH);
        candidats[nc++] = w;
    }
    candidats[nc++] = g.dossier_exe;
    candidats[nc++] = g.dossier_exe + L"\\dlss";
    candidats[nc++] = racine + L"\\outils\\dlss";
    candidats[nc++] = racine + L"\\recomp\\outils\\dlss";
    for (int i = 0; i < nc; i++)
        if (existe(candidats[i] + L"\\nvngx_dlss.dll")) g.chemins_s[g.nchemins++] = candidats[i];
    if (!g.nchemins) {
        HLOG("dlss", "nvngx_dlss.dll not found (next to recomp_main.exe, in its dlss folder, in outils\\dlss, or "
                     "RECOMP_DLSS_DIR): DLSS off, the game's anti-aliasing stays");
        return false;
    }
    nr_fichiers();
    if (!nr.signe.empty()) g.chemins_s[g.nchemins++] = nr.signe;
    for (unsigned i = 0; i < g.nchemins; i++) g.chemins[i] = g.chemins_s[i].c_str();
    const std::wstring dll = d + L"\\_nvngx.dll";
    g.coeur = LoadLibraryExW(dll.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!g.coeur) {
        HLOG("dlss", "NVIDIA NGX core not loaded (%s, error %lu): DLSS off", utf8(dll).c_str(), GetLastError());
        return false;
    }
#define NGXF(champ, T, nom) g.champ = (T)(void*)GetProcAddress(g.coeur, "NVSDK_NGX_VULKAN_" nom)
    NGXF(init, F_Init, "Init_ProjectID_Ext");
    NGXF(capacites, F_Params, "GetCapabilityParameters");
    NGXF(allouer, F_Params, "AllocateParameters");
    NGXF(creer, F_Creer, "CreateFeature1");
    NGXF(evaluer, F_Evaluer, "EvaluateFeature");
    NGXF(liberer, F_Liberer, "ReleaseFeature");
    NGXF(ext_inst, F_ExtInst, "GetFeatureInstanceExtensionRequirements");
    NGXF(ext_per, F_ExtPer, "GetFeatureDeviceExtensionRequirements");
    NGXF(ext_avant, F_ExtAvant, "RequiredExtensions");
#undef NGXF
    if (!g.init || !g.capacites || !g.allouer || !g.creer || !g.evaluer || !g.liberer || !g.ext_inst || !g.ext_per) {
        HLOG("dlss", "NVIDIA NGX core too old (missing Vulkan functions): DLSS off; update the NVIDIA driver");
        FreeLibrary(g.coeur);
        g.coeur = nullptr;
        return false;
    }
    g.donnees = g.dossier_exe + L"\\ngx";
    CreateDirectoryW(g.donnees.c_str(), nullptr);
    static const bool journal = getenv("RECOMP_DLSS_LOG") != nullptr;   // journal détaillé de NGX
    g.info.chemins = {g.chemins, g.nchemins};
    g.info.journal = {journal ? journal_ngx : nullptr, journal ? 1 : 0, false};
    g.decouverte.version_api = VERSION_API;
    g.decouverte.fonction = FONCTION_SUPER_RESOLUTION;
    g.decouverte.ident.type = 1;
    g.decouverte.ident.v.projet = {PROJET, 0, "1.0"};
    g.decouverte.donnees = g.donnees.c_str();
    g.decouverte.info = &g.info;
    HLOG("dlss", "NVIDIA NGX core: %s; nvngx_dlss.dll in %s", utf8(dll).c_str(), utf8(g.chemins_s[0]).c_str());
    return true;
}
#endif

const char* nom_modele(char m) {
    switch (m) {
    case 'K': return "DLSS 4 (transformer, model K)";
    case 'M': return "DLSS 4.5 (2nd-gen transformer, model M)";
    case 'L': return "DLSS 4.5 (2nd-gen transformer, model L)";
    case 'J': return "DLSS 4 (transformer, model J)";
    default: return "DLSS";
    }
}

// La carte que le jeu prendra (vk_render.cpp, carte_prevue) peut-elle faire le DLSS ? Une carte NVIDIA RTX : même règle
// que la page Graphismes du launcher, qui grise le DLSS sinon. Le launcher garde le mode DLSS de recomp.ini quand le
// joueur choisit une carte AMD ou Intel (réglage gpu), pour le retrouver s'il revient à sa carte NVIDIA : le mode est
// alors sans effet, et la 3D garde render_scale. Sans réponse de Vulkan : oui, l'initialisation tranchera
// (extensions_peripherique, puis NGX).
bool carte_dlss() {
    static const bool ok = [] {
        // (Linux : en service depuis le 2026-11-21. Il était coupé parce que le cœur NGX y répond « pas fait » à la
        // question des extensions de périphérique : voir extensions_peripherique.)
        std::string nom;
        uint32_t fabricant = 0;
        if (!vkr::carte_prevue(&nom, &fabricant)) return true;
        std::string m = nom;
        for (char& c : m) c = (char)tolower((unsigned char)c);
        if (fabricant == 0x10de && m.find("rtx") != std::string::npos) return true;
        HLOG("dlss", "DLSS needs an NVIDIA RTX graphics card (the game will use %s): DLSS off, the game keeps its "
                     "anti-aliasing and its 3D rendering scale", nom.c_str());
        return false;
    }();
    return ok;
}

}  // namespace

char modele_demande() {
    static const char m = [] {
        if (!settings().dlss || !carte_dlss()) return (char)0;
        if (const char* e = getenv("RECOMP_DLSS_PRESET")) {   // essais : J à O
            const char c = (char)toupper((unsigned char)e[0]);
            if (c >= 'J' && c <= 'O') return c;
        }
        switch (settings().dlss_modele) {
        case 2:
        case 5: return 'M';
        case 3: return 'J';
        case 4: return 'L';
        default: return 'K';
        }
    }();
    return m;
}

bool dlss_prevu() {
    static const bool p = settings().dlss >= 1 && settings().dlss <= 5 && carte_dlss() && charger_coeur();
    return p;
}

const char* technique() { return !g.pret && fsr::pret() ? "FSR" : "DLSS"; }

double echelle_dlss() {
    static const double e = [] {
        static const double echelles[] = {0, 0, 2.0 / 3.0, 0.58, 0.5, 1.0 / 3.0};
        const int mode = settings().dlss;
        // une carte NVIDIA RTX (carte_dlss), le cœur NGX et nvngx_dlss.dll doivent être là : sinon le jeu garde
        // render_scale avec son anticrénelage (une carte RTX dont le pilote refuse le DLSS ne se voit qu'à
        // l'initialisation de NGX : rendu à cette échelle avec l'anticrénelage du jeu, que le journal signale)
        if (dlss_prevu()) return mode >= 2 && mode <= 5 ? echelles[mode] : 0.0;   // DLAA : rendu natif
        return fsr::echelle();   // FSR d'AMD s'il est demandé (fsr.cpp), sinon 0 : render_scale
    }();
    return e;
}

void extensions_instance(std::vector<const char*>& ext, const std::vector<VkExtensionProperties>& dispo) {
    if (!modele_demande() || !charger_coeur()) return;
    uint32_t n = 0;
    VkExtensionProperties* e = nullptr;
    const Res r = g.ext_inst(&g.decouverte, &n, &e);
    for (uint32_t i = 0; reussi(r) && e && i < n; i++) {
        const char* offerte = nullptr;
        bool deja = false;
        for (const auto& x : dispo)
            if (!strcmp(x.extensionName, e[i].extensionName)) offerte = x.extensionName;
        for (const char* x : ext) deja |= !strcmp(x, e[i].extensionName);
        if (offerte && !deja) ext.push_back(offerte);
        if (!offerte) HLOG("dlss", "instance extension %s requested by NGX not available", e[i].extensionName);
    }
#ifdef _WIN32
    if (nr.signe.empty()) return;
    auto decouverte = g.decouverte;
    decouverte.fonction = FONCTION_RENDU_NEURONAL;
    n = 0;
    e = nullptr;
    const Res resultat = g.ext_inst(&decouverte, &n, &e);
    nr.extensions = reussi(resultat) || resultat == PAS_FAIT;
    std::vector<const char*> ajout;
    for (uint32_t i = 0; nr.extensions && e && i < n; i++) {
        const char* offerte = nullptr;
        bool deja = false;
        for (const auto& x : dispo)
            if (!strcmp(x.extensionName, e[i].extensionName)) offerte = x.extensionName;
        for (const char* x : ext) deja |= !strcmp(x, e[i].extensionName);
        for (const char* x : ajout) deja |= !strcmp(x, e[i].extensionName);
        if (offerte && !deja) ajout.push_back(offerte);
        nr.extensions = offerte != nullptr;
    }
    if (nr.extensions) ext.insert(ext.end(), ajout.begin(), ajout.end());
#endif
}

void extensions_peripherique(VkInstance inst, VkPhysicalDevice pd, const VkPhysicalDeviceProperties& pr,
                             const std::vector<VkExtensionProperties>& dispo, std::vector<const char*>& ext) {
    if (!modele_demande()) return;
    if (pr.vendorID != 0x10de) {
        HLOG("dlss", "DLSS needs an NVIDIA RTX graphics card (this one: %s): DLSS off, the game's anti-aliasing stays",
             pr.deviceName);
        return;
    }
    if (!charger_coeur()) return;
    uint32_t n = 0;
    VkExtensionProperties* e = nullptr;
    const Res r = g.ext_per(inst, pd, &g.decouverte, &n, &e);
    std::vector<const char*> demandees;   // noms gardés par NGX
    if (reussi(r)) {
        for (uint32_t i = 0; i < n && e; i++) demandees.push_back(e[i].extensionName);
    } else if (r == PAS_FAIT && g.ext_avant) {
        // Linux (pilote 595, DLSS 310.9) : libnvidia-ngx-dlss.so n'a pas cette question, le cœur NGX répond « pas
        // fait ». La question d'avant, elle, donne la liste (VK_NVX_binary_import, VK_NVX_image_view_handle…).
        unsigned ni = 0, np = 0;
        const char** li = nullptr;
        const char** lp = nullptr;
        const Res r2 = g.ext_avant(&ni, &li, &np, &lp);
        if (!reussi(r2)) {
            HLOG("dlss", "NGX device extension queries failed (0x%08x, then 0x%08x): DLSS off", r, r2);
            return;
        }
        std::string noms;
        for (unsigned i = 0; i < np && lp; i++)
            if (lp[i]) demandees.push_back(lp[i]), noms += std::string(noms.empty() ? "" : ", ") + lp[i];
        HLOG("dlss", "device extensions from NGX's older query (the newer one is not implemented here): %s",
             noms.empty() ? "none" : noms.c_str());
    } else {
        HLOG("dlss", "NGX device extension query failed (0x%08x): DLSS off", r);
        return;
    }
    std::vector<const char*> ajout;
    for (const char* nom : demandees) {
        const char* offerte = nullptr;
        bool deja = false;
        for (const auto& x : dispo)
            if (!strcmp(x.extensionName, nom)) offerte = x.extensionName;
        for (const char* x : ext) deja |= !strcmp(x, nom);
        for (const char* x : ajout) deja |= !strcmp(x, nom);
        if (!offerte) {
            HLOG("dlss", "device extension %s requested by NGX not available: DLSS off", nom);
            return;
        }
        if (!deja) ajout.push_back(offerte);
    }
    ext.insert(ext.end(), ajout.begin(), ajout.end());
    g.extensions_ok = true;
#ifdef _WIN32
    if (!nr.extensions) return;
    auto decouverte = g.decouverte;
    decouverte.fonction = FONCTION_RENDU_NEURONAL;
    n = 0;
    e = nullptr;
    const Res resultat = g.ext_per(inst, pd, &decouverte, &n, &e);
    nr.extensions = reussi(resultat) || resultat == PAS_FAIT;
    ajout.clear();
    for (uint32_t i = 0; nr.extensions && e && i < n; i++) {
        const char* nom = e[i].extensionName;
        const char* offerte = nullptr;
        bool deja = false;
        for (const auto& x : dispo)
            if (!strcmp(x.extensionName, nom)) offerte = x.extensionName;
        for (const char* x : ext) deja |= !strcmp(x, nom);
        for (const char* x : ajout) deja |= !strcmp(x, nom);
        if (offerte && !deja) ajout.push_back(offerte);
        nr.extensions = offerte != nullptr;
    }
    if (nr.extensions) ext.insert(ext.end(), ajout.begin(), ajout.end());
#endif
}

bool init(VkInstance inst, VkPhysicalDevice pd, VkDevice dev, PFN_vkGetInstanceProcAddr gipa,
          PFN_vkGetDeviceProcAddr gdpa) {
    if (!modele_demande() || !g.extensions_ok) return false;
    const Res r = g.init(PROJET, 0, "1.0", g.donnees.c_str(), inst, pd, dev, gipa, gdpa, VERSION_API, &g.info);
    if (!reussi(r)) {
        HLOG("dlss", "NGX initialization failed (0x%08x): DLSS off", r);
        return false;
    }
    Parametres* cap = nullptr;
    if (!reussi(g.capacites(&cap)) || !cap) {
        HLOG("dlss", "NGX capabilities not available: DLSS off");
        return false;
    }
    int dispo = 0, maj = 0, resultat = 0;
    unsigned vmaj = 0, vmin = 0;
    g_i(cap, "SuperSampling.Available", &dispo);
    g_i(cap, "SuperSampling.NeedsUpdatedDriver", &maj);
    g_ui(cap, "SuperSampling.MinDriverVersionMajor", &vmaj);
    g_ui(cap, "SuperSampling.MinDriverVersionMinor", &vmin);
    g_i(cap, "SuperSampling.FeatureInitResult", &resultat);
    // table des capacités gardée (petite) : sa destruction pendant l'arrêt de NGX a fait planter un essai isolé
    if (!dispo) {
        if (maj) HLOG("dlss", "DLSS needs a newer NVIDIA driver (%u.%u at least): DLSS off", vmaj, vmin);
        else HLOG("dlss", "DLSS not available on this graphics card (result 0x%08x): DLSS off", (unsigned)resultat);
        return false;
    }
    if (!reussi(g.allouer(&g.params)) || !g.params) {
        HLOG("dlss", "NGX parameters not allocated: DLSS off");
        return false;
    }
    g.dev = dev;
    g.pret = true;
    snprintf(g.desc, sizeof g.desc, "%s", nom_modele(modele_demande()));
    HLOG("dlss", "%s ready: it replaces the game's temporal anti-aliasing (taa_resolve)", g.desc);
#ifdef _WIN32
    nr_init(inst, pd, dev, gdpa, cap);
#endif
    return true;
}

bool pret() { return g.pret || fsr::pret(); }

bool nvidia_disponible() { return g.pret; }
bool nvidia_active() { return g.pret && g.actif; }
bool rendu_actif() { return g.pret ? g.actif : fsr::pret(); }

bool nr_disponible() {
#ifdef _WIN32
    const EtatNr etat = nr.etat;
    return g.pret && (etat == EtatNr::pret || etat == EtatNr::actif);
#else
    return false;
#endif
}

bool nr_activee() {
#ifdef _WIN32
    return nr.activee && nr_disponible();
#else
    return false;
#endif
}

bool nr_activer(bool activee) {
#ifdef _WIN32
    if (activee && !nr_disponible()) return false;
    if (nr.activee != activee) {
        nr.activee = activee;
        nr.reset = activee;
        if (!activee && nr.etat == EtatNr::actif) nr.etat = EtatNr::pret;
    }
    return nr.activee;
#else
    (void)activee;
    return false;
#endif
}

bool activer_nvidia(bool active) {
    if (!nvidia_disponible()) return false;
    if (g.actif != active) {
        g.actif = active;
        nr_activer(active && nr_demande_au_demarrage());
    }
    return g.actif;
}

bool nr_pret() { return nr_activee(); }

bool nr_actif() {
#ifdef _WIN32
    return nr_activee() && nr.etat == EtatNr::actif;
#else
    return false;
#endif
}

const char* nr_raison() {
#ifdef _WIN32
    if (g.pret) {
        switch (nr.etat.load()) {
        case EtatNr::absent: return "nr_missing";
        case EtatNr::refuse: return "nr_rejected";
        case EtatNr::pret: return nr.activee ? "nr_ready" : "nr_off";
        case EtatNr::actif: return "nr_active";
        case EtatNr::echec: return "nr_failed";
        case EtatNr::indisponible: break;
        }
    }
#endif
    return nr_demande_au_demarrage() || settings().dlss_modele == 2 ? "nr_unsupported" : "nr_not_requested";
}

void nr_echec_rendu(const char* raison) {
#ifdef _WIN32
    nr.activee = false;
    nr.etat = EtatNr::echec;
    HLOG("dlss", "DLSS 5: %s; DLSS 4.5 remains active", raison);
#else
    (void)raison;
#endif
}

void couper(const char* raison) {
    if (!g.pret) return fsr::couper(raison);
    g.pret = false;
    HLOG("dlss", "DLSS stopped for this session (%s): the game's anti-aliasing is back", raison);
}

const char* description() { return !g.pret && fsr::pret() ? fsr::description() : g.desc; }

bool fonction_prete(uint32_t rw, uint32_t rh, uint32_t ow, uint32_t oh) {
    if (!g.pret && fsr::pret()) return fsr::fonction_prete(rw, rh, ow, oh);
    return g.fonction && g.cree_rw == rw && g.cree_rh == rh && g.ow == ow && g.oh == oh;
}

void menage(uint64_t fini) {
#ifdef _WIN32
    nr.fini = fini;
    if (nr.params && !nr_pret() && nr.serie <= fini) nr_relacher();
#endif
    fsr::menage(fini);
    for (size_t i = 0; i < g.a_liberer.size();) {
        if (g.a_liberer[i].first > fini) {
            i++;
            continue;
        }
        g.liberer(g.a_liberer[i].second);
        g.a_liberer.erase(g.a_liberer.begin() + (std::ptrdiff_t)i);
    }
}

bool evaluer(VkCommandBuffer cb, const Evaluation& e, uint64_t serie) {
    if (!g.pret) return fsr::evaluer(cb, e, serie);   // FSR d'AMD, s'il sert (sinon faux)
    const uint32_t ow = e.sortie.w, oh = e.sortie.h;
    if (e.rw < 32 || e.rh < 32 || ow < 32 || oh < 32) return false;   // taille minimale de NGX
    // qualité d'après le rapport des tailles : DLAA si elles sont égales
    const float rapport = (float)e.rw / (float)ow;
    const int qualite = e.rw == ow && e.rh == oh ? QUALITE_DLAA
                        : rapport >= 0.6f        ? QUALITE_QUALITE
                        : rapport >= 0.55f       ? QUALITE_EQUILIBRE
                        : rapport >= 0.45f       ? QUALITE_PERF
                                                 : QUALITE_ULTRA_PERF;
    // fonction DLSS : créée pour la taille rendue et la taille de sortie ; recréée si elles changent
    if (!g.fonction || g.cree_rw != e.rw || g.cree_rh != e.rh || g.ow != ow || g.oh != oh || g.qualite != qualite) {
        const bool memes = g.cree_rw == e.rw && g.cree_rh == e.rh && g.ow == ow && g.oh == oh && g.qualite == qualite;
        if (g.echec_creation && memes) return false;
        if (g.fonction) {   // peut encore servir dans des commandes pas encore exécutées : libérée plus tard
            g.a_liberer.emplace_back(serie, g.fonction);
            g.fonction = nullptr;
        }
        g.cree_rw = e.rw, g.cree_rh = e.rh, g.ow = ow, g.oh = oh, g.qualite = qualite;
        Parametres* p = g.params;
        p_ui(p, "CreationNodeMask", 1);
        p_ui(p, "VisibilityNodeMask", 1);
        p_ui(p, "Width", e.rw);
        p_ui(p, "Height", e.rh);
        p_ui(p, "OutWidth", ow);
        p_ui(p, "OutHeight", oh);
        p_i(p, "PerfQualityValue", qualite);
        p_i(p, "DLSS.Feature.Create.Flags", DRAPEAU_MV_BASSE_RES | DRAPEAU_PROFONDEUR_INVERSEE);
        p_i(p, "DLSS.Enable.Output.Subrects", 0);
        const unsigned preset = 10u + (unsigned)(modele_demande() - 'J');   // J = 10, K = 11, L = 12, M = 13
        for (const char* m : {"DLAA", "Quality", "Balanced", "Performance", "UltraPerformance", "UltraQuality"}) {
            const std::string k = std::string("DLSS.Hint.Render.Preset.") + m;
            p_ui(p, k.c_str(), preset);
        }
        p_i(p, "FreeMemOnReleaseFeature", 1);
        const Res r = g.creer(g.dev, cb, FONCTION_SUPER_RESOLUTION, p, &g.fonction);
        static const char* const noms_q[] = {"Performance", "Balanced", "Quality", "Ultra Performance", "Ultra Quality",
                                             "DLAA"};
        if (!reussi(r) || !g.fonction) {
            g.fonction = nullptr;
            g.echec_creation = true;
            HLOG("dlss", "DLSS creation refused for %ux%u -> %ux%u, %s (0x%08x): the game's anti-aliasing stays", e.rw,
                 e.rh, ow, oh, noms_q[qualite], r);
            return false;
        }
        g.echec_creation = false;
        snprintf(g.desc, sizeof g.desc, "%s, %s %ux%u -> %ux%u", nom_modele(modele_demande()), noms_q[qualite], e.rw,
                 e.rh, ow, oh);
        HLOG("dlss", "created: %s", g.desc);
    }
    // ressources : structures gardées le temps de l'appel (NGX les lit pendant l'évaluation)
    RessourceVk couleur = ressource(e.couleur, false), profondeur = ressource(e.profondeur, false),
                vecteurs = ressource(e.vecteurs, false), sortie = ressource(e.sortie, true);
    Parametres* p = g.params;
    p_ptr(p, "Color", &couleur);
    p_ptr(p, "Output", &sortie);
    p_ptr(p, "Depth", &profondeur);
    p_ptr(p, "MotionVectors", &vecteurs);
    p_ptr(p, "TransparencyMask", nullptr);
    p_ptr(p, "ExposureTexture", nullptr);
    p_f(p, "Jitter.Offset.X", e.gigue[0]);
    p_f(p, "Jitter.Offset.Y", e.gigue[1]);
    p_f(p, "Sharpness", 0.0f);
    p_i(p, "Reset", e.reset ? 1 : 0);
    p_f(p, "MV.Scale.X", e.echelle_mv[0]);
    p_f(p, "MV.Scale.Y", e.echelle_mv[1]);
    p_ui(p, "DLSS.Render.Subrect.Dimensions.Width", e.rw);
    p_ui(p, "DLSS.Render.Subrect.Dimensions.Height", e.rh);
    p_ui(p, "DLSS.Input.Color.Subrect.Base.X", 0);
    p_ui(p, "DLSS.Input.Color.Subrect.Base.Y", 0);
    p_ui(p, "DLSS.Input.Depth.Subrect.Base.X", 0);
    p_ui(p, "DLSS.Input.Depth.Subrect.Base.Y", 0);
    p_ui(p, "DLSS.Input.MV.Subrect.Base.X", 0);
    p_ui(p, "DLSS.Input.MV.Subrect.Base.Y", 0);
    p_ui(p, "DLSS.Output.Subrect.Base.X", 0);
    p_ui(p, "DLSS.Output.Subrect.Base.Y", 0);
    p_f(p, "DLSS.Pre.Exposure", 1.0f);
    p_f(p, "DLSS.Exposure.Scale", 1.0f);
    const Res r = g.evaluer(cb, g.fonction, p, nullptr);
    if (!reussi(r)) {
        static int nlog = 0;
        if (nlog++ < 8) HLOG("dlss", "DLSS evaluation failed (0x%08x)", r);
        return false;
    }
    return true;
}

bool evaluer_nr(VkCommandBuffer cb, const Evaluation& e, uint64_t serie) {
#ifdef _WIN32
    if (!nr_pret() || e.rw < 32 || e.rh < 32) return false;
    if (nr.fonction && (nr.largeur != e.rw || nr.hauteur != e.rh)) {
        nr.etat = EtatNr::pret;
        if (nr.serie > nr.fini) return false;
        nr_relacher();
    }
    const bool nouveau = !nr.fonction;
    const auto entier = [](const char* cle, unsigned valeur) {
        if (nr.direct) p_i(nr.params, cle, (int)valeur);
        else p_ui(nr.params, cle, valeur);
    };
    const auto refus = [](const char* operation, Res code) {
        HLOG("dlss", "DLSS 5: %s failed (0x%08x); DLSS 4.5 remains active", operation, code);
        nr.activee = false;
        nr.etat = EtatNr::echec;
        return false;
    };
    if (nouveau) {
        const Res parametres = nr.direct ? g.allouer(&nr.params) : g.capacites(&nr.params);
        if (!reussi(parametres) || !nr.params) return refus("parameter allocation", parametres);
        entier("DLSSNR.Enabled", 1);
        entier("DLSSNR.Width", e.rw);
        entier("DLSSNR.Height", e.rh);
        entier("CreationNodeMask", 1);
        entier("VisibilityNodeMask", 1);
        entier("DLSSNR.Hint.Render.Preset", 0);
        entier("DLSSNR.Style", 0);
        entier("DLSSNR.UseAutoMask", 1);
        entier("DLSSNR.UICorrection", 0);
        nr.serie = serie;
        const Res r = nr.direct ? nr.creer(nr.creer_dll, cb, FONCTION_RENDU_NEURONAL, nr.params, &nr.fonction)
                                : g.creer(g.dev, cb, FONCTION_RENDU_NEURONAL, nr.params, &nr.fonction);
        if (r != 1 || !nr.fonction) return refus("feature creation", r);
        nr.largeur = e.rw;
        nr.hauteur = e.rh;
        // La création enregistre elle aussi du travail Vulkan dans ce tampon.
        VkMemoryBarrier2 memoire{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
        memoire.srcStageMask = memoire.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        memoire.srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT;
        memoire.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
        VkDependencyInfo dependance{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        dependance.memoryBarrierCount = 1;
        dependance.pMemoryBarriers = &memoire;
        nr.barriere(cb, &dependance);
        HLOG("dlss", "DLSS 5: feature created (%ux%u, %s)", e.rw, e.rh, nr.direct ? "FP16" : "signed NGX");
    }
    RessourceVk couleur = ressource(e.couleur, false), prof = ressource(e.profondeur, false),
                mvec = ressource(e.vecteurs, false), sortie = ressource(e.sortie, true);
    p_ptr(nr.params, "DLSSNR.Color", &couleur);
    p_ptr(nr.params, "DLSSNR.Depth", &prof);
    p_ptr(nr.params, "DLSSNR.MVec", &mvec);
    p_ptr(nr.params, "DLSSNR.Output", &sortie);
    entier("DLSSNR.DepthInverted", 0);
    entier("DLSSNR.Reset", nouveau || e.reset || nr.reset);
    for (const char* image : {"Color", "Depth", "MVec", "Output"}) {
        char cle[64];
        for (const char* axe : {"BaseX", "BaseY", "Width", "Height"}) {
            snprintf(cle, sizeof cle, "DLSSNR.%sSubrect%s", image, axe);
            entier(cle, *axe == 'W' ? e.rw : *axe == 'H' ? e.rh : 0);
        }
    }
    p_f(nr.params, "DLSSNR.MVecScaleX", 1.0f);
    p_f(nr.params, "DLSSNR.MVecScaleY", 1.0f);
    nr.serie = serie;
    const Res r = nr.direct ? nr.evaluer(nr.evaluer_dll, cb, nr.fonction, nr.params, nullptr)
                            : g.evaluer(cb, nr.fonction, nr.params, nullptr);
    if (r != 1) return refus("evaluation", r);
    nr.reset = false;
    if (nr.etat != EtatNr::actif) HLOG("dlss", "DLSS 5: first successful evaluation (%s)", nr.direct ? "FP16" : "signed NGX");
    nr.etat = EtatNr::actif;
    return true;
#else
    (void)cb;
    (void)e;
    (void)serie;
    return false;
#endif
}

}  // namespace dlss
}  // namespace hos
