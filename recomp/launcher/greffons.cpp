// Les greffons dans le launcher : l'hôte de l'extension « ui » sur l'écran de démarrage (voir greffons.h).
//
// Cinq parties :
//   1. la garde des rappels (garde.h) : un gestionnaire de fautes à lui, le launcher n'a pas celui du jeu ;
//   2. l'hôte (ui_hote.h) : les greffons chargés, leurs réglages et leur dossier de données (les mêmes fichiers que
//      dans le jeu, à côté du dossier des sauvegardes), le journal (lanceur.log), les textures, les avis ;
//   3. le chargement : les mods activés dont la bibliothèque exporte sar_ui_init ;
//   4. les surfaces à l'écran : pages, tiroir, fenêtre surgissante, étapes de bienvenue, demandes des greffons ;
//   5. les zones cliquables et les entrées (souris, manette, clavier).
#include "greffons.h"

#include "lanceur.h"

#ifdef _WIN32
#include <shellapi.h>
#else
#include <SDL3/SDL.h>
#include <dlfcn.h>
#include <signal.h>
#include <ucontext.h>
#endif

#include <cstdarg>
#include <cstring>
#include <filesystem>

namespace fs = std::filesystem;
namespace uic = hos::uic;

// ======================================================================== 1. garde (garde.h)
// Comme dans le jeu (runtime/os/host_main.cpp) : le gestionnaire de fautes ne déroule rien, il pose l'instruction de
// garde_saut et une pile alignée sous celle de la faute, puis reprend ; garde_saut revient au point de garde_executer
// par __builtin_longjmp. Hors garde, la faute suit son cours (le launcher s'arrête comme avant).
namespace {
struct Garde {
    void* tampon[5];
    hos::FauteGardee faute;
};
thread_local Garde* t_garde = nullptr;
[[noreturn]] __attribute__((noinline)) void garde_saut() { __builtin_longjmp(t_garde->tampon, 1); }
uint64_t pile_de_saut(uint64_t sp) { return ((sp - 512) & ~15ull) - 8; }

#ifdef _WIN32
LONG CALLBACK veh_garde(EXCEPTION_POINTERS* ep) {
    const DWORD code = ep->ExceptionRecord->ExceptionCode;
    const bool gardee = code == EXCEPTION_ACCESS_VIOLATION || code == EXCEPTION_ILLEGAL_INSTRUCTION ||
                        code == EXCEPTION_PRIV_INSTRUCTION || code == EXCEPTION_INT_DIVIDE_BY_ZERO;
    if (!t_garde || !gardee) return EXCEPTION_CONTINUE_SEARCH;
    t_garde->faute.code = (uint32_t)code;
    t_garde->faute.adresse = (uint64_t)ep->ExceptionRecord->ExceptionAddress;
    ep->ContextRecord->Rsp = pile_de_saut(ep->ContextRecord->Rsp);
    ep->ContextRecord->Rip = (DWORD64)(uintptr_t)&garde_saut;
    return EXCEPTION_CONTINUE_EXECUTION;
}
void garde_installer() {
    static const bool fait = AddVectoredExceptionHandler(1, veh_garde) != nullptr;
    (void)fait;
}
#else
struct sigaction g_avant[32];
void sig_garde(int sig, siginfo_t* si, void* uc) {
    ucontext_t* u = (ucontext_t*)uc;
    if (t_garde) {
        t_garde->faute.code = (uint32_t)sig;
        t_garde->faute.adresse = (uint64_t)u->uc_mcontext.gregs[REG_RIP];
        u->uc_mcontext.gregs[REG_RSP] = (greg_t)pile_de_saut((uint64_t)u->uc_mcontext.gregs[REG_RSP]);
        u->uc_mcontext.gregs[REG_RIP] = (greg_t)(uintptr_t)&garde_saut;
        return;
    }
    // hors garde : le gestionnaire d'avant, ou l'arrêt par défaut
    const struct sigaction& a = g_avant[sig];
    if (a.sa_flags & SA_SIGINFO) {
        if (a.sa_sigaction) return a.sa_sigaction(sig, si, uc);
    } else if (a.sa_handler != SIG_DFL && a.sa_handler != SIG_IGN) {
        return a.sa_handler(sig);
    }
    signal(sig, SIG_DFL);
    raise(sig);
}
void garde_installer() {
    static const bool fait = [] {
        struct sigaction sa {};
        sa.sa_sigaction = sig_garde;
        sa.sa_flags = SA_SIGINFO | SA_NODEFER;
        sigemptyset(&sa.sa_mask);
        for (int s : {SIGSEGV, SIGBUS, SIGILL, SIGFPE}) sigaction(s, &sa, &g_avant[s]);
        return true;
    }();
    (void)fait;
}
#endif
}  // namespace

namespace hos {
bool garde_executer(void (*fn)(void*), void* arg, FauteGardee* faute) {
    garde_installer();
    Garde g{};
    Garde* volatile avant = t_garde;   // (relu après le saut : volatile)
    if (__builtin_setjmp(g.tampon)) {
        t_garde = avant;
        if (faute) *faute = g.faute;
        return false;
    }
    t_garde = &g;
    fn(arg);
    t_garde = avant;
    return true;
}
std::string lieu_hote(uint64_t adresse) {
    char b[600];
#ifdef _WIN32
    HMODULE m = nullptr;
    wchar_t nom[MAX_PATH] = L"?";
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           (LPCWSTR)(uintptr_t)adresse, &m) && m)
        GetModuleFileNameW(m, nom, MAX_PATH);
    const std::wstring n = nom;
    const size_t k = n.find_last_of(L"\\/");
    snprintf(b, sizeof b, "0x%llx (%s+0x%llx)", (unsigned long long)adresse,
             lz::utf8(k == std::wstring::npos ? n : n.substr(k + 1)).c_str(), (unsigned long long)(adresse - (uint64_t)(uintptr_t)m));
#else
    Dl_info di{};
    if (dladdr((void*)(uintptr_t)adresse, &di) && di.dli_fname) {
        const char* n = strrchr(di.dli_fname, '/');
        snprintf(b, sizeof b, "0x%llx (%s+0x%llx)", (unsigned long long)adresse, n ? n + 1 : di.dli_fname,
                 (unsigned long long)(adresse - (uint64_t)(uintptr_t)di.dli_fbase));
    } else {
        snprintf(b, sizeof b, "0x%llx", (unsigned long long)adresse);
    }
#endif
    return b;
}
const char* nom_faute(uint32_t code) {
#ifdef _WIN32
    switch (code) {
    case EXCEPTION_ACCESS_VIOLATION: return "access violation";
    case EXCEPTION_ILLEGAL_INSTRUCTION: return "illegal instruction";
    case EXCEPTION_PRIV_INSTRUCTION: return "privileged instruction";
    case EXCEPTION_INT_DIVIDE_BY_ZERO: return "division by zero";
    default: return "exception";
    }
#else
    switch (code) {
    case SIGSEGV:
    case SIGBUS: return "access violation";
    case SIGILL: return "illegal instruction";
    case SIGFPE: return "division by zero";
    default: return "signal";
    }
#endif
}
}  // namespace hos

// ======================================================================== 2. l'hôte (ui_hote.h)
namespace {

// Un greffon : une bibliothèque d'un mod. Sa place (son numéro g) est gardée tant que le launcher tourne : le mod
// désactivé puis réactivé, ou la partie finie, la rouvre (ui_liberer, puis une table neuve).
struct Greffon {
    std::string mod, dossier, fichier;
    HMODULE lib = nullptr;
    SarUiInit init = nullptr;
    bool ouvert = false;   // sar_ui_init a accepté ; on_close pas encore appelé
    std::mutex mx;         // ses réglages
    bool reglages_lus = false;
    std::map<std::string, std::string> reglages;
};
std::vector<std::unique_ptr<Greffon>> g_gref;   // au plus hos::uic::kMax

// Le dossier du joueur, comme le jeu (runtime/os/svc_fs.cpp, save_root) : RECOMP_SAVE_DIR, sinon
// %APPDATA%\SpaceAnimalsRecomp\save (Linux : $XDG_DATA_HOME ou ~/.local/share). Réglages et données des mods sont à
// côté du dossier des sauvegardes (plugin.cpp : <sauvegardes>/../mod-settings, mod-data).
fs::path dossier_joueur() {
    std::error_code ec;
    if (const wchar_t* e = _wgetenv(L"RECOMP_SAVE_DIR"); e && *e) return fs::absolute(fs::path(e), ec).parent_path();
#ifdef _WIN32
    if (const wchar_t* a = _wgetenv(L"APPDATA"); a && *a) return fs::path(a) / L"SpaceAnimalsRecomp";
    return fs::path(lz::g.jeu);   // sans profil : les sauvegardes à côté du jeu (build/full/save)
#else
    std::string d;
    if (const char* x = getenv("XDG_DATA_HOME"); x && *x) d = x;
    else if (const char* h = getenv("HOME"); h && *h) d = std::string(h) + "/.local/share";
    if (d.empty()) return fs::path(lz::utf8(lz::g.jeu));
    return fs::path(d) / "SpaceAnimalsRecomp";
#endif
}
std::string chemin_utf8(const fs::path& p) {
#ifdef _WIN32
    return lz::utf8(p.wstring());
#else
    return p.string();
#endif
}

fs::path fichier_reglages(const Greffon& gr) {
    std::error_code ec;
    const fs::path d = dossier_joueur() / "mod-settings";
    fs::create_directories(d, ec);
    return d / fs::path(lz::wide(gr.mod + ".ini"));
}
void reglages_lire(Greffon& gr) {   // sous gr.mx
    if (gr.reglages_lus) return;
    gr.reglages_lus = true;
    FILE* f = _wfopen(fichier_reglages(gr).wstring().c_str(), L"rb");
    if (!f) return;
    auto trim = [](std::string s) {
        while (!s.empty() && strchr(" \t\r\n", s.back())) s.pop_back();
        size_t i = 0;
        while (i < s.size() && strchr(" \t", s[i])) i++;
        return s.substr(i);
    };
    char b[4096];
    while (fgets(b, sizeof b, f)) {
        const std::string l = b;
        const size_t eq = l.find('=');
        if (eq == std::string::npos) continue;
        const std::string k = trim(l.substr(0, eq));
        if (!k.empty() && k[0] != '#' && k[0] != ';') gr.reglages[k] = trim(l.substr(eq + 1));
    }
    fclose(f);
}

std::mutex g_avis_mx;
std::wstring g_avis;
ULONGLONG g_avis_fin = 0;

// textures des greffons : les pixels ici, les images Direct2D dans dessin.cpp (faites à l'image suivante)
struct Tex {
    int w = 0, h = 0;
    uint64_t version = 1;
    std::vector<uint8_t> px;
};
std::mutex g_tx_mx;
std::map<uint32_t, Tex> g_tex;
uint32_t g_tex_suiv = 1;
size_t g_tex_octets = 0;
constexpr size_t kTexOctetsMax = (size_t)256 << 20;

bool copier_pixels(Tex& t, const uint8_t* rgba, int octets_ligne) {   // sous g_tx_mx
    if (!rgba || octets_ligne < t.w * 4) return false;
    t.px.resize((size_t)t.w * t.h * 4);
    for (int y = 0; y < t.h; y++) memcpy(t.px.data() + (size_t)y * t.w * 4, rgba + (size_t)y * octets_ligne, (size_t)t.w * 4);
    return true;
}

}  // namespace

namespace hos {
int plugin_nombre() { return (int)g_gref.size(); }
bool plugin_actif(int g) { return g >= 0 && g < (int)g_gref.size() && g_gref[g]->ouvert; }
const char* plugin_mod(int g) { return g >= 0 && g < (int)g_gref.size() ? g_gref[g]->mod.c_str() : ""; }
const char* plugin_dossier(int g) { return g >= 0 && g < (int)g_gref.size() ? g_gref[g]->dossier.c_str() : ""; }
void plugin_journal_v(int g, const char* fmt, va_list ap) {
    char msg[2048];
    vsnprintf(msg, sizeof msg, fmt, ap);
    size_t n = strlen(msg);
    while (n && (msg[n - 1] == '\n' || msg[n - 1] == '\r')) msg[--n] = 0;
    lz::jlog(L"mod [%ls] %ls", lz::wide(plugin_mod(g)).c_str(), lz::wide(msg).c_str());
}
int plugin_reglage_lire(int g, const char* k_, char* out, size_t cap) {
    if (g < 0 || g >= (int)g_gref.size() || !k_) return 0;
    const std::string k = k_;   // hors du verrou : une faute en lisant k ne le laisse pas pris
    std::string v;
    {
        Greffon& gr = *g_gref[g];
        std::lock_guard<std::mutex> lk(gr.mx);
        reglages_lire(gr);
        auto it = gr.reglages.find(k);
        if (it == gr.reglages.end()) return 0;
        v = it->second;
    }
    if (out && cap) snprintf(out, cap, "%s", v.c_str());
    return 1;
}
int plugin_reglage_ecrire(int g, const char* k_, const char* v_) {
    if (g < 0 || g >= (int)g_gref.size() || !k_ || !*k_ || strpbrk(k_, "=\r\n") || (v_ && strpbrk(v_, "\r\n"))) return 0;
    const std::string k = k_;
    const bool efface = !v_;
    const std::string v = v_ ? v_ : "";
    Greffon& gr = *g_gref[g];
    std::lock_guard<std::mutex> lk(gr.mx);
    reglages_lire(gr);
    if (efface) gr.reglages.erase(k);
    else gr.reglages[k] = v;
    // écrit à côté puis mis en place d'un seul coup, comme le jeu (plugin.cpp)
    const fs::path f = fichier_reglages(gr), part = fs::path(f.wstring() + L".part");
    FILE* w = _wfopen(part.wstring().c_str(), L"wb");
    if (!w) return 0;
    bool ok = true;
    for (auto& [cle, val] : gr.reglages) ok = ok && fprintf(w, "%s=%s\n", cle.c_str(), val.c_str()) > 0;
    ok = fclose(w) == 0 && ok;
    std::error_code ec;
    if (ok) fs::rename(part, f, ec), ok = !ec;
    if (!ok) fs::remove(part, ec);
    return ok ? 1 : 0;
}
std::string plugin_dossier_donnees(int g) {
    if (g < 0 || g >= (int)g_gref.size()) return "";
    std::error_code ec;
    const fs::path d = dossier_joueur() / "mod-data" / fs::path(lz::wide(g_gref[g]->mod));
    fs::create_directories(d, ec);
    if (ec) return "";
    std::string s = chemin_utf8(d);
    for (char& c : s)
        if (c == '\\') c = '/';   // sar_ui.h : « / » entre les parties
    return s;
}
const char* plugin_version_port() {
    static std::string v;
    v = lz::utf8(lz::g.version);
    return v.c_str();
}

namespace uih {
uint32_t hote() { return SAR_UI_HOST_LAUNCHER; }
std::string langue() { return lz::g.langue; }   // la langue choisie en haut du launcher (LANGUES_UI)
std::string profil() { return ""; }   // le launcher n'a pas de profils de joueurs
const char* journal_nom() { return "lanceur.log"; }
void avis(const std::string& texte, int secondes) {
    std::lock_guard<std::mutex> lk(g_avis_mx);
    g_avis = lz::wide(texte);
    g_avis_fin = GetTickCount64() + (ULONGLONG)std::max(1, secondes) * 1000;
}
bool ouvrir_url(const char* url) {
    return (intptr_t)ShellExecuteW(lz::g.hwnd, L"open", lz::wide(url).c_str(), nullptr, nullptr, SW_SHOWNORMAL) > 32;
}
bool presse_papiers(const std::string& t) {
#ifdef _WIN32
    const std::wstring w = lz::wide(t);
    if (!OpenClipboard(lz::g.hwnd)) return false;
    EmptyClipboard();
    bool ok = false;
    if (HGLOBAL m = GlobalAlloc(GMEM_MOVEABLE, (w.size() + 1) * sizeof(wchar_t))) {
        memcpy(GlobalLock(m), w.c_str(), (w.size() + 1) * sizeof(wchar_t));
        GlobalUnlock(m);
        ok = SetClipboardData(CF_UNICODETEXT, m) != nullptr;
        if (!ok) GlobalFree(m);
    }
    CloseClipboard();
    return ok;
#else
    return SDL_SetClipboardText(t.c_str());
#endif
}
uint32_t texture_creer(int w, int h, const uint8_t* rgba, int octets_ligne) {
    if (w < 1 || h < 1 || w > 4096 || h > 4096 || !rgba) return 0;
    std::lock_guard<std::mutex> lk(g_tx_mx);
    if (g_tex_octets + (size_t)w * h * 4 > kTexOctetsMax) return 0;
    Tex t;
    t.w = w, t.h = h;
    if (!copier_pixels(t, rgba, octets_ligne)) return 0;
    const uint32_t id = g_tex_suiv++;
    g_tex_octets += t.px.size();
    g_tex[id] = std::move(t);
    return id;
}
bool texture_maj(uint32_t id, const uint8_t* rgba, int octets_ligne) {
    std::lock_guard<std::mutex> lk(g_tx_mx);
    auto it = g_tex.find(id);
    if (it == g_tex.end() || !copier_pixels(it->second, rgba, octets_ligne)) return false;
    it->second.version++;
    return true;
}
void texture_detruire(uint32_t id) {
    std::lock_guard<std::mutex> lk(g_tx_mx);
    auto it = g_tex.find(id);
    if (it == g_tex.end()) return;
    g_tex_octets -= it->second.px.size();
    g_tex.erase(it);
}
}  // namespace uih
}  // namespace hos

// ======================================================================== 3. chargement
namespace lz {
namespace greffons {
namespace {

#ifdef _WIN32
const wchar_t* const EXT = L".dll";
#else
const wchar_t* const EXT = L".so";
#endif

std::vector<std::wstring> bibliotheques(const std::wstring& dossier) {
    std::vector<std::wstring> v;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((dossier + ch(L"/*") + EXT).c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return v;
    do {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) v.push_back(dossier + SEP + fd.cFileName);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    std::sort(v.begin(), v.end());
    return v;
}

// ouvre l'interface du greffon g : une table neuve, sar_ui_init sous garde
void ouvrir(int g) {
    Greffon& gr = *g_gref[g];
    hos::ui_liberer(g);   // une place déjà servie (mod réactivé, partie finie) : un registre vide
    gr.ouvert = true;
    const SarUiApi* ui = (const SarUiApi*)hos::ui_extension(g, SAR_UI_EXT_NAME, SAR_UI_VERSION);
    if (!ui) {
        gr.ouvert = false;
        return;
    }
    int r = 0;
    const char* msg = nullptr;
    std::string message;
    const bool ok = uic::sous_garde(g, "sar_ui_init", [&] {
        r = gr.init(ui, SAR_UI_VERSION, &msg);
        if (r && msg) message = uic::couper(msg, 511);   // lu sous garde
    });
    if (!ok) return;   // en_panne l'a dit (journal, avis) ; ce qu'il a inscrit est parti
    if (r) {
        jlog(L"mod [%ls] ui: sar_ui_init declined (%d)%ls%ls", wide(gr.mod).c_str(), r, message.empty() ? L"" : L": ",
             wide(message).c_str());
        hos::ui_oublier(g);
        gr.ouvert = false;
        return;
    }
    jlog(L"mod [%ls] ui: %ls opened in the launcher", wide(gr.mod).c_str(), wide(gr.fichier).c_str());
}

}  // namespace

namespace {
// la bibliothèque f, si elle exporte sar_ui_init (le launcher ne garde pas une bibliothèque sans interface)
bool charger_lib(Greffon& gr, const std::wstring& f) {
#ifdef _WIN32
    HMODULE h = LoadLibraryExW(f.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
#else
    HMODULE h = LoadLibraryW(f.c_str());
#endif
    if (!h) {
        jlog(L"mod [%ls] ui: %ls could not be loaded", wide(gr.mod).c_str(), f.c_str());
        return false;
    }
    SarUiInit init = (SarUiInit)(void*)GetProcAddress(h, "sar_ui_init");
    if (!init) {
        FreeLibrary(h);
        return false;
    }
    gr.lib = h;
    gr.init = init;
    return true;
}
}  // namespace

void charger() {
    int ouverts = 0, nouveaux = 0;
    for (const Mod& m : g.mods) {
        if (!m.actif || !m.greffon) continue;
        const std::wstring dossier = mods_dossier() + SEP + wide(m.id);
        for (const std::wstring& f : bibliotheques(dossier + ch(L"/plugin"))) {
            int g_ = -1;
            for (int k = 0; k < (int)g_gref.size(); k++)
                if (g_gref[k]->fichier == utf8(f)) g_ = k;
            if (g_ >= 0 && g_gref[g_]->ouvert) continue;   // déjà ouvert
            if (g_ < 0) {
                if ((int)g_gref.size() >= uic::kMax) {
                    jlog(L"mod [%ls] ui: %ls not loaded: %d plugins at most", wide(m.id).c_str(), f.c_str(), uic::kMax);
                    continue;
                }
                auto gr = std::make_unique<Greffon>();
                gr->mod = m.id;
                gr->dossier = utf8(dossier);
                gr->fichier = utf8(f);
                if (!charger_lib(*gr, f)) continue;
                g_gref.push_back(std::move(gr));
                g_ = (int)g_gref.size() - 1;
                nouveaux++;
            } else if (!g_gref[g_]->lib) {   // déchargée (mod retiré ou mis à jour) : chargée de nouveau, à la même place
                if (!charger_lib(*g_gref[g_], f)) continue;
                nouveaux++;
            }
            ouvrir(g_);
            ouverts += g_gref[g_]->ouvert;
        }
    }
    if (ouverts || nouveaux) jlog(L"mods: %d plugin UI(s) opened in the launcher (%d library(ies) loaded now)", ouverts, nouveaux);
}

void decharger(const std::string& mod) {
    for (int k = 0; k < (int)g_gref.size(); k++) {
        Greffon& gr = *g_gref[k];
        if (!mod.empty() && gr.mod != mod) continue;
        if (gr.ouvert) hos::ui_fermer(k), gr.ouvert = false;
        if (!gr.lib) continue;
#ifdef _WIN32
        // on_close a rendu la main : le greffon a arrêté ses fils (sar_ui.h) ; son fichier peut être remplacé ou retiré
        FreeLibrary(gr.lib);
        gr.lib = nullptr;
        gr.init = nullptr;
#endif
    }
}
void fermer() {
    for (int k = 0; k < (int)g_gref.size(); k++)
        if (g_gref[k]->ouvert) {
            hos::ui_fermer(k);
            g_gref[k]->ouvert = false;
        }
}

int nombre() {
    int n = 0;
    for (auto& gr : g_gref) n += gr->ouvert;
    return n;
}

void suivre_mods() {
    for (int k = 0; k < (int)g_gref.size(); k++) {
        if (!g_gref[k]->ouvert) continue;
        bool actif = false;
        for (const Mod& m : g.mods) actif = actif || (m.actif && m.id == g_gref[k]->mod);
        if (!actif) {
            hos::ui_fermer(k);
            g_gref[k]->ouvert = false;
            jlog(L"mod [%ls] ui: closed (the mod was disabled)", wide(g_gref[k]->mod).c_str());
        }
    }
    charger();
}

// ======================================================================== 4. surfaces
namespace {
std::vector<uic::Surface> g_pile;           // pages PAGE ouvertes, la dernière à l'écran (page Page::Greffon)
std::unique_ptr<uic::Surface> g_dessus;     // tiroir ou fenêtre surgissante

bool page_existe(int g_, const std::string& page) {
    std::lock_guard<std::mutex> lk(uic::g_mx);
    return g_ >= 0 && g_ < uic::kMax && uic::g_gr[g_].pages.count(page);
}

void ouvrir_page(int g_, const std::string& page, bool surgissante) {
    uint32_t present = SAR_UI_PRESENT_PAGE;
    {
        std::lock_guard<std::mutex> lk(uic::g_mx);
        auto it = uic::g_gr[g_].pages.find(page);
        if (it == uic::g_gr[g_].pages.end()) return;
        present = surgissante ? SAR_UI_PRESENT_POPUP : it->second.present;
    }
    uic::g_saisie = false;
    if (present == SAR_UI_PRESENT_PAGE) {
        g_dessus.reset();
        g_pile.push_back(uic::surface_page(g_, page));
        g.page = Page::Greffon;
    } else {
        g_dessus = std::make_unique<uic::Surface>(uic::surface_page(g_, page));
        g_dessus->present = present;
    }
}

// « core:… » (SarUiApi.open) : les pages du launcher qui en tiennent lieu ; les autres sont dites au journal
void ouvrir_core(int g_, const std::string& p) {
    g_dessus.reset();
    g_pile.clear();
    if (p == "core:mods") g.page = Page::Mods;
    else if (p == "core:settings" || p == "core:settings/game") g.page = Page::Reglages;
    else if (p == "core:settings/graphics") g.page = Page::Graphismes;
    else if (p == "core:settings/controls") g.page = Page::Controles;
    else if (p == "core:setup") g.page = Page::Construction;
    else jlog(L"mod [%ls] ui: open('%ls'): no such page in the launcher", wide(hos::plugin_mod(g_)).c_str(), wide(p).c_str());
}

void fermer_page() {
    if (!g_pile.empty()) g_pile.pop_back();
    if (g_pile.empty() && g.page == Page::Greffon) g.page = Page::Aucune;
    uic::g_saisie = false;
}

void traiter_demandes() {
    uic::ecartees_traiter();   // les rappels dismissed des notifications parties
    std::vector<std::pair<int, std::string>> ouv, surg;
    std::vector<int> pannes;
    {
        std::lock_guard<std::mutex> lk(uic::g_mx);
        ouv.swap(uic::g_ouvertures);
        surg.swap(uic::g_surgissantes);
        pannes.swap(uic::g_pannes);
    }
    for (int g_ : pannes) {   // un greffon en panne : ses surfaces s'en vont
        if (g_dessus && g_dessus->g == g_) g_dessus.reset();
        g_pile.erase(std::remove_if(g_pile.begin(), g_pile.end(), [g_](const uic::Surface& s) { return s.g == g_; }), g_pile.end());
        if (g_pile.empty() && g.page == Page::Greffon) g.page = Page::Aucune;
        uic::g_saisie = false;
    }
    for (auto& [g_, page] : surg) {
        if (page.empty()) {
            if (g_dessus && g_dessus->g == g_) g_dessus.reset(), uic::g_saisie = false;
        } else {
            ouvrir_page(g_, page, true);
        }
    }
    for (auto& [g_, page] : ouv) {
        if (page.empty()) {   // retour : le tiroir (ou la fenêtre) ouvert, sinon la page du dessus
            if (g_dessus) g_dessus.reset(), uic::g_saisie = false;
            else fermer_page();
        } else if (page.compare(0, 5, "core:") == 0) {
            ouvrir_core(g_, page);
        } else {
            ouvrir_page(g_, page, false);
        }
    }
}

// ---- étapes de bienvenue (sar_ui.h, SarUiWelcome) : une à la fois, dans l'ordre de tous les mods
std::set<std::pair<std::string, std::string>> g_bv_montrees;   // (mod, étape) ouvertes depuis le démarrage
std::pair<int, std::string> g_bv_page{-1, ""};                 // la page d'étape à l'écran

struct Etape {
    int g;
    std::string id, page;
    uint32_t drapeaux;
    int ordre;
    uint64_t seq;
};
std::vector<Etape> etapes() {
    std::vector<Etape> v;
    {
        std::lock_guard<std::mutex> lk(uic::g_mx);
        for (auto& [k, b] : uic::g_bienvenues)
            if (!(b.drapeaux & SAR_UI_WELCOME_DONE) && hos::plugin_actif(b.g) && !uic::g_gr[b.g].panne)
                v.push_back({b.g, b.id, b.page, b.drapeaux, b.ordre, b.seq});
    }
    std::stable_sort(v.begin(), v.end(), [](const Etape& a, const Etape& b) { return a.ordre != b.ordre ? a.ordre < b.ordre : a.seq < b.seq; });
    return v;
}
bool surface_de(int g_, const std::string& page) {
    if (g_dessus && g_dessus->g == g_ && g_dessus->page == page) return true;
    for (auto& s : g_pile)
        if (s.g == g_ && s.page == page) return true;
    return false;
}
void montrer_etape(const Etape& e) {
    if (!page_existe(e.g, e.page)) return;   // la page peut venir après l'étape : réessayé à l'image suivante
    g_bv_montrees.insert({hos::plugin_mod(e.g), e.id});
    if (!(e.drapeaux & SAR_UI_WELCOME_REQUIRED)) hos::plugin_reglage_ecrire(e.g, ("sar.welcome." + e.id).c_str(), "1");
    jlog(L"mod [%ls] ui: welcome step '%ls' shown%ls", wide(hos::plugin_mod(e.g)).c_str(), wide(e.id).c_str(),
         e.drapeaux & SAR_UI_WELCOME_REQUIRED ? L" (required before Play)" : L"");
    g_bv_page = {e.g, e.page};
    if (!surface_de(e.g, e.page)) ouvrir_page(e.g, e.page, false);
}
void bienvenue() {
    if (!g.copie_ok || g.jeu_lance || g.cons.active || g.question.active) return;   // « une fois les fichiers du jeu en place »
    if (g_bv_page.first >= 0) {
        if (surface_de(g_bv_page.first, g_bv_page.second)) return;   // l'étape à l'écran : une à la fois
        g_bv_page = {-1, ""};
    }
    if (g_dessus || !g_pile.empty() || g.page != Page::Aucune) return;   // le joueur est ailleurs : plus tard
    for (const Etape& e : etapes()) {
        if (g_bv_montrees.count({hos::plugin_mod(e.g), e.id})) continue;
        if (!(e.drapeaux & SAR_UI_WELCOME_REQUIRED)) {
            char v[8] = {};
            if (hos::plugin_reglage_lire(e.g, ("sar.welcome." + e.id).c_str(), v, sizeof v) && !strcmp(v, "1")) continue;
        }
        montrer_etape(e);
        return;
    }
}

}  // namespace

bool jouer_retenu() {
    for (const Etape& e : etapes())
        if ((e.drapeaux & SAR_UI_WELCOME_REQUIRED) && page_existe(e.g, e.page)) {
            jlog(L"mod [%ls] ui: Play waits for the welcome step '%ls'", wide(hos::plugin_mod(e.g)).c_str(), wide(e.id).c_str());
            g.page = Page::Aucune;
            g_dessus.reset();
            g_pile.clear();
            montrer_etape(e);
            return true;
        }
    return false;
}

hos::uic::Surface* page() { return g.page == Page::Greffon && !g_pile.empty() ? &g_pile.back() : nullptr; }
hos::uic::Surface* dessus() { return g_dessus.get(); }

void image() {
    // unités de sar_ui.h (une image de 1080 lignes) → pixels de la fenêtre (SarUiBuilder.scale)
    uic::g_echelle = HAUTEUR / 1080.f * g.dpi / 96.f;
    traiter_demandes();
    if (g.page != Page::Greffon) g_pile.clear();   // le joueur a ouvert une page du launcher
    else if (g_pile.empty()) g.page = Page::Aucune;
    bienvenue();
    // une page montrée est construite à chaque image (sar_ui.h) ; une page retirée se ferme
    if (g_dessus) {
        if (!page_existe(g_dessus->g, g_dessus->page)) g_dessus.reset(), uic::g_saisie = false;
        else uic::rafraichir_greffon(*g_dessus);
    }
    while (!g_pile.empty() && !page_existe(g_pile.back().g, g_pile.back().page)) fermer_page();
    if (uic::Surface* p = page()) uic::rafraichir_greffon(*p);
    uic::g_change = false;
}

std::vector<Element> accueil() {
    std::vector<Element> v;
    {
        std::lock_guard<std::mutex> lk(uic::g_mx);
        for (auto& [k, r] : uic::g_accueil)
            if (!(r.drapeaux & SAR_UI_HIDDEN) && hos::plugin_actif(r.g) && !uic::g_gr[r.g].panne) v.push_back({0, r, "", ""});
    }
    std::stable_sort(v.begin(), v.end(), [](const Element& a, const Element& b) {
        if (a.r.genre != b.r.genre) return a.r.genre < b.r.genre;
        return a.r.ordre != b.r.ordre ? a.r.ordre < b.r.ordre : a.r.seq < b.r.seq;
    });
    for (int i = 0; i < (int)v.size(); i++) {
        v[i].i = i;
        v[i].titre = uic::titre_de(v[i].r.g, v[i].r.titre, v[i].r.titre_cle);
        v[i].sous = uic::titre_de(v[i].r.g, v[i].r.sous, v[i].r.sous_cle);
    }
    return v;
}

bool question(hos::uic::QuestionR* q) { return uic::question_file(q); }

std::vector<hos::uic::NotifR> notifications() {
    std::lock_guard<std::mutex> lk(uic::g_mx);
    const auto t = uic::Horloge::now();
    for (auto it = uic::g_notifs.begin(); it != uic::g_notifs.end();)
        if (!uic::notification_vivante(*it, t)) uic::ecarter_sous_verrou(*it), it = uic::g_notifs.erase(it);
        else ++it;
    return std::vector<uic::NotifR>(uic::g_notifs.begin(), uic::g_notifs.end());
}

std::wstring avis() {
    std::lock_guard<std::mutex> lk(g_avis_mx);
    return GetTickCount64() < g_avis_fin ? g_avis : std::wstring();
}

bool texture(uint32_t t, uint64_t* version, int* w, int* h, std::vector<uint8_t>* rgba) {
    std::lock_guard<std::mutex> lk(g_tx_mx);
    auto it = g_tex.find(t);
    if (it == g_tex.end()) return false;
    rgba->clear();
    if (it->second.version != *version) {
        *version = it->second.version;
        *rgba = it->second.px;
    }
    *w = it->second.w, *h = it->second.h;
    return true;
}
void textures_vivantes(std::vector<uint32_t>* v) {
    std::lock_guard<std::mutex> lk(g_tx_mx);
    v->clear();
    for (auto& [id, t] : g_tex) v->push_back(id);
}

// ======================================================================== 5. zones et entrées
namespace {
struct ZoneG {
    int cible, surface, a, b;
};
std::vector<ZoneG> g_z, g_z_prec;

uic::Surface* surface(int s) { return s == S_PAGE ? page() : s == S_DESSUS ? g_dessus.get() : nullptr; }
// la surface qui a la main : le dessus, sinon la page
uic::Surface* active() { return g_dessus ? g_dessus.get() : page(); }

void activer_element(const uic::AccueilR& r) {
    if (r.drapeaux & SAR_UI_DISABLED) return;
    if (!r.page.empty()) {
        if (r.page.compare(0, 5, "core:") == 0) ouvrir_core(r.g, r.page);
        else ouvrir_page(r.g, r.page, false);
    }
    if (r.activer) uic::sous_garde(r.g, "home item activate", [&] { r.activer(r.user); });
}
}  // namespace

int zone(int cible, int s, int a, int b) {
    if ((int)g_z.size() > Z_GREFFON_FIN - Z_GREFFON0) return Z_AUCUNE;
    g_z.push_back({cible, s, a, b});
    return Z_GREFFON0 + (int)g_z.size() - 1;
}
void image_finie() {
    g_z_prec.swap(g_z);
    g_z.clear();
    // la manette choisit une ligne : elle a le focus de sa surface (le clavier à l'écran tape dans celle-là, la page
    // défile jusqu'à elle)
    const int k = g.zone_survol - Z_GREFFON0;
    if (g.pad_nav && k >= 0 && k < (int)g_z_prec.size()) {
        const ZoneG& z = g_z_prec[k];
        uic::Surface* s = surface(z.surface);
        if (s && !uic::g_saisie && (z.cible == C_DESC || z.cible == C_GAUCHE || z.cible == C_DROITE || z.cible == C_ACTION) &&
            z.a < (int)s->descs.size())
            s->etat.focus = s->descs[z.a].id;
    }
}

bool cible(int z, int* c, int* s, int* a, int* b) {
    const int k = z - Z_GREFFON0;
    if (k < 0 || k >= (int)g_z_prec.size()) return false;
    *c = g_z_prec[k].cible, *s = g_z_prec[k].surface, *a = g_z_prec[k].a, *b = g_z_prec[k].b;
    return true;
}

int options_de(const std::string& mod) {
    for (int k = 0; k < (int)g_gref.size(); k++)
        if (g_gref[k]->mod == mod && g_gref[k]->ouvert && page_existe(k, "options")) return k;
    return -1;
}

bool modal() {
    uic::QuestionR q;
    // un tiroir ou une fenêtre par-dessus l'accueil : seules ses zones répondent, Jouer aussi attend
    if (uic::g_saisie || g_dessus || uic::question_file(&q)) return true;
    uic::Surface* s = active();
    return s && s->etat.question;
}
bool saisie() { return uic::g_saisie; }

bool action(int z) {
    const int k = z - Z_GREFFON0;
    if (k < 0 || k >= (int)g_z_prec.size()) return false;
    const ZoneG zg = g_z_prec[k];
    if (zg.cible == C_ACCUEIL) {
        const auto v = accueil();
        if (zg.a < (int)v.size()) activer_element(v[zg.a].r);
        return true;
    }
    if (zg.cible == C_NOTIF) return uic::presser((size_t)zg.a), true;
    if (zg.cible == C_OPTIONS) return ouvrir_page(zg.a, "options", false), true;
    if (zg.cible == C_REPONSE && zg.surface == S_FILE) {
        uic::QuestionR q;
        if (uic::question_file(&q)) uic::repondre_file(zg.a < (int)q.reponses.size() ? zg.a : -1);
        return true;
    }
    uic::Surface* s = surface(zg.surface);
    if (!s) return true;
    if (zg.cible == C_FERMER) {
        if (s == g_dessus.get()) g_dessus.reset(), uic::g_saisie = false;
        else fermer_page();
        return true;
    }
    if (zg.cible == C_REPONSE) {   // la question d'un build
        if (s->etat.question) {
            s->etat.reponses[s->etat.q_id] = zg.a < (int)s->etat.q_reponses.size() ? 1 + zg.a : -1;
            s->etat.question = false;
            uic::g_change = true;
        }
        return true;
    }
    if (zg.cible == C_NAV) {
        if (zg.a < (int)s->nav_ids.size() && s->nav_ids[zg.a] != s->etat.nav) {
            s->etat.nav = s->nav_ids[zg.a];
            s->etat.focus.clear();
            s->etat.defil = 0;
            uic::g_saisie = false;
        }
        return true;
    }
    if (zg.cible == C_TOUCHE) {
        const int f = uic::index_focus(*s);
        if (!uic::g_saisie || f < 0) return true;
        const auto t = uic::touches_de(s->descs[f].drapeaux);
        if (zg.b < (int)t.size() && zg.a < (int)t[zg.b].size()) {
            uic::g_clavier_x = zg.a, uic::g_clavier_y = zg.b;
            uic::clavier_presser(*s, t[zg.b][zg.a]);
        }
        return true;
    }
    if (zg.a >= (int)s->descs.size()) return true;
    uic::Desc& d = s->descs[zg.a];
    s->etat.focus = d.id;
    s->etat.sous_focus = 0;
    switch (zg.cible) {
    case C_DESC: uic::valider(*s, d, 1); break;
    case C_GAUCHE:
    case C_DROITE: {
        // ‹ et › : la valeur d'avant, celle d'après ; une bascule change d'état par l'un comme l'autre (comme les
        // sélecteurs du launcher)
        uic::valider(*s, d, zg.cible == C_DROITE ? 1 : -1);
        break;
    }
    case C_ACTION:
        s->etat.sous_focus = 1 + zg.b;
        uic::valider(*s, d, 1);
        break;
    }
    return true;
}

bool retour() {
    if (uic::g_saisie) return uic::g_saisie = false, true;
    uic::QuestionR q;
    if (uic::question_file(&q)) return uic::repondre_file(-1), true;
    uic::Surface* s = active();
    if (s && s->etat.question) {
        s->etat.reponses[s->etat.q_id] = -1;
        s->etat.question = false;
        uic::g_change = true;
        return true;
    }
    if (g_dessus) return g_dessus.reset(), true;
    if (page()) return fermer_page(), true;
    return false;
}

void caractere(uint32_t cp) {
    uic::Surface* s = active();
    if (!uic::g_saisie || !s) return;
    const int f = uic::index_focus(*s);
    if (f >= 0) uic::inserer(s->descs[f], cp);
}

void entree() {
    uic::Surface* s = active();
    if (uic::g_saisie && s) uic::saisie_finir(*s);
}

bool raccourci(uint32_t bouton) {
    uic::QuestionR q;
    if (g.page != Page::Aucune || g_dessus || uic::g_saisie || uic::question_file(&q) || bouton == SAR_UI_BUTTON_NONE) return false;
    for (const Element& e : accueil())
        if (e.r.genre == SAR_UI_HOME_SHORTCUT && e.r.bouton == bouton) {   // le premier dans l'ordre a le bouton
            activer_element(e.r);
            return true;
        }
    return false;
}

bool presser_notification() {
    std::vector<uic::NotifR> v = notifications();
    for (size_t i = v.size(); i-- > 0;)
        if (!v[i].page.empty() || v[i].activer) return uic::presser(i);
    return false;
}

void molette(float, float, int crans) {
    if (uic::Surface* s = active()) s->etat.defil = std::max(0.f, s->etat.defil - crans * 48.f);
}

bool defiler(float px) {
    uic::Surface* s = active();
    if (!s) return false;
    s->etat.defil = std::max(0.f, s->etat.defil + px);   // le dessin borne par le bas
    return true;
}

}  // namespace greffons
}  // namespace lz

// le cœur ouvre une page (valider : l'onglet Mods du jeu ; ici une page d'un greffon)
namespace hos::uic {
void ouvrir_page_de(int g, const std::string& page) { lz::greffons::ouvrir_page(g, page, false); }
}  // namespace hos::uic
