// Explorateur de fichiers du launcher (explorateur.h) : le modèle (dossier ouvert, lignes, lieux, retour, sélection) et
// la machine (lieux, disques, bibliothèques Steam, listes de dossiers, gestionnaire de fichiers du système). Repris de
// l'explorateur de mkw-recomp (runtime/ui/pages/explorer/explorer.cpp et explorer_fs.cpp) et de ses fonctions de la
// plateforme (runtime/platform : plat_dir_list, plat_volumes), après le sélecteur de MKWMP (licence MIT, même auteur).
#include "explorateur.h"

#ifdef _WIN32
#include <shlobj.h>
#include <knownfolders.h>
#include <shellapi.h>
#else
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>

namespace lz {
namespace ex {

Etat g_ex;

namespace {

constexpr int MAX_ENTREES = 20000;   // zones Z_EX_LIGNE0 … Z_EX_LIGNE_FIN

// ================================================================ chemins
bool sep(char c) { return c == '/' || c == '\\'; }
bool lecteur(const std::string& p) { return p.size() >= 2 && p[1] == ':' && std::isalpha((unsigned char)p[0]); }   // « C: »
bool chemin_windows(const std::string& p) { return lecteur(p) || p.find('\\') != std::string::npos; }
char sep_de(const std::string& p) { return chemin_windows(p) ? '\\' : '/'; }

// sans séparateur à la fin, sauf une racine (« C:\ », « / »)
std::string net(std::string p) {
    while (p.size() > 1 && sep(p.back()) && !(lecteur(p) && p.size() == 3)) p.pop_back();
    if (lecteur(p) && p.size() == 2) p += '\\';
    return p;
}

std::string minuscules(const std::string& s) {
    std::string r = s;
    for (char& c : r) c = (char)std::tolower((unsigned char)c);
    return r;
}

// le premier %ls (ou %d) du format remplacé par arg (une traduction qui l'a perdu garde ses mots)
std::wstring remplir(const wchar_t* fmt, const std::wstring& arg) {
    std::wstring f = fmt;
    size_t k = f.find(L"%ls");
    size_t n = 3;
    if (k == std::wstring::npos) k = f.find(L"%d"), n = 2;
    if (k == std::wstring::npos) return f;
    return f.substr(0, k) + arg + f.substr(k + n);
}

bool a_extension(const std::string& nom, const std::vector<std::string>& exts) {
    if (exts.empty()) return true;
    const size_t p = nom.rfind('.');
    if (p == std::string::npos) return false;
    const std::string e = minuscules(nom.substr(p + 1));
    for (const std::string& x : exts)
        if (minuscules(x) == e) return true;
    return false;
}

// ================================================================ la machine
#ifdef _WIN32
std::wstring w(const std::string& s) { return wide(s); }
std::string u(const std::wstring& s) { return utf8(s); }

bool est_dossier(const std::string& p) {
    if (p.empty()) return false;
    const DWORD a = GetFileAttributesW(w(p).c_str());
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
}
int genre_chemin(const std::string& p) {   // -1 absent, 0 fichier, 1 dossier
    const DWORD a = GetFileAttributesW(w(p).c_str());
    if (a == INVALID_FILE_ATTRIBUTES) return -1;
    return (a & FILE_ATTRIBUTE_DIRECTORY) ? 1 : 0;
}
std::string dossier_connu(const KNOWNFOLDERID& id) {
    PWSTR p = nullptr;
    std::string r;
    if (SUCCEEDED(SHGetKnownFolderPath(id, 0, nullptr, &p)) && p) r = u(p);
    CoTaskMemFree(p);
    return r;
}
std::string lire_fichier(const std::string& p) {
    std::string r;
    if (FILE* f = _wfopen(w(p).c_str(), L"rb")) {
        char b[65536];
        size_t n;
        while ((n = fread(b, 1, sizeof b, f)) > 0 && r.size() < 1000000) r.append(b, n);
        fclose(f);
    }
    return r;
}
Liste lister(const std::string& dossier) {
    Liste l;
    l.chemin = dossier;
    std::wstring d = w(dossier);
    while (!d.empty() && (d.back() == L'\\' || d.back() == L'/')) d.pop_back();   // « C:\ » et « C: » : la racine
    WIN32_FIND_DATAW fd;
    const HANDLE h = FindFirstFileExW((d + L"\\*").c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr,
                                      FIND_FIRST_EX_LARGE_FETCH);
    if (h == INVALID_HANDLE_VALUE) {
        const DWORD e = GetLastError();
        if (e == ERROR_FILE_NOT_FOUND) return l;   // une racine vide n'a même pas « . »
        if (e == ERROR_PATH_NOT_FOUND || e == ERROR_INVALID_NAME || e == ERROR_NOT_READY || e == ERROR_BAD_NETPATH ||
            e == ERROR_DIRECTORY)
            l.pb = Liste::Absent;
        else l.pb = e == ERROR_ACCESS_DENIED ? Liste::Refuse : Liste::Illisible;
        return l;
    }
    do {
        if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
        if ((int)l.entrees.size() >= MAX_ENTREES) {
            l.tronquee = true;
            break;
        }
        Entree e;
        e.nom = u(fd.cFileName);
        e.chemin = chemin_joindre(dossier, e.nom);
        e.dossier = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
        e.cache = (fd.dwFileAttributes & (FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM)) != 0 || e.nom[0] == '.';
        e.taille = e.dossier ? -1 : (long long)((uint64_t)fd.nFileSizeHigh << 32 | fd.nFileSizeLow);
        const uint64_t t = (uint64_t)fd.ftLastWriteTime.dwHighDateTime << 32 | fd.ftLastWriteTime.dwLowDateTime;
        e.mtime = t > 116444736000000000ull ? (long long)((t - 116444736000000000ull) / 10000000ull) : 0;   // depuis 1601
        l.entrees.push_back(std::move(e));
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return l;
}
std::vector<Place> volumes() {
    std::vector<Place> v;
    const DWORD d = GetLogicalDrives();
    const UINT avant = SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOOPENFILEERRORBOX);   // lecteur vide : pas de boîte
    for (int i = 0; i < 26; i++) {
        if (!(d & (1u << i))) continue;
        const wchar_t racine[4] = {(wchar_t)(L'A' + i), L':', L'\\', 0};
        const UINT t = GetDriveTypeW(racine);
        if (t == DRIVE_NO_ROOT_DIR || t == DRIVE_UNKNOWN) continue;
        Place p;
        p.chemin = u(racine);
        p.genre = t == DRIVE_REMOVABLE ? Lieu::Amovible : t == DRIVE_REMOTE ? Lieu::Reseau : Lieu::Disque;
        if (t == DRIVE_REMOTE) {   // jamais interrogé : un serveur absent répond après des secondes
            v.push_back(p);
            continue;
        }
        wchar_t nom[128];
        if (!GetVolumeInformationW(racine, nom, 128, nullptr, nullptr, nullptr, nullptr, 0)) {
            if (t == DRIVE_CDROM || t == DRIVE_REMOVABLE) continue;   // rien dedans
            nom[0] = 0;
        }
        p.nom = u(nom);
        ULARGE_INTEGER libre;
        if (GetDiskFreeSpaceExW(racine, &libre, nullptr, nullptr)) p.libre = (long long)libre.QuadPart;
        v.push_back(p);
    }
    SetErrorMode(avant);
    return v;
}
std::vector<std::string> installs_steam() {
    std::vector<std::string> r;
    wchar_t b[1024];
    DWORD n = sizeof b;
    if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\Valve\\Steam", L"SteamPath", RRF_RT_REG_SZ, nullptr, b, &n) == ERROR_SUCCESS) {
        std::string s = u(b);
        std::replace(s.begin(), s.end(), '/', '\\');
        r.push_back(s);
    }
    for (const wchar_t* v : {L"ProgramFiles(x86)", L"ProgramFiles"})
        if (const wchar_t* pf = _wgetenv(v)) r.push_back(u(pf) + "\\Steam");
    return r;
}
std::string perso() { return dossier_connu(FOLDERID_Profile); }
std::string dossier_utilisateur(Lieu l) {
    return dossier_connu(l == Lieu::Telechargements ? FOLDERID_Downloads : l == Lieu::Bureau ? FOLDERID_Desktop : FOLDERID_Documents);
}
#else
std::string u(const std::wstring& s) { return utf8(s); }

bool est_dossier(const std::string& p) {
    struct stat st;
    return !p.empty() && stat(p.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}
int genre_chemin(const std::string& p) {
    struct stat st;
    if (stat(p.c_str(), &st)) return -1;
    return S_ISDIR(st.st_mode) ? 1 : 0;
}
std::string lire_fichier(const std::string& p) {
    std::string r;
    if (FILE* f = fopen(p.c_str(), "rb")) {
        char b[65536];
        size_t n;
        while ((n = fread(b, 1, sizeof b, f)) > 0 && r.size() < 1000000) r.append(b, n);
        fclose(f);
    }
    return r;
}
Liste lister(const std::string& dossier) {
    Liste l;
    l.chemin = dossier;
    DIR* d = opendir(dossier.c_str());
    if (!d) {
        l.pb = errno == ENOENT || errno == ENOTDIR ? Liste::Absent : errno == EACCES || errno == EPERM ? Liste::Refuse : Liste::Illisible;
        return l;
    }
    for (struct dirent* de; (de = readdir(d));) {
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
        if ((int)l.entrees.size() >= MAX_ENTREES) {
            l.tronquee = true;
            break;
        }
        struct stat st, cible;
        if (fstatat(dirfd(d), de->d_name, &st, AT_SYMLINK_NOFOLLOW)) continue;
        // un lien est ce qu'il désigne (un lien cassé : un fichier qui ne s'ouvre pas)
        const struct stat* s = S_ISLNK(st.st_mode) && !fstatat(dirfd(d), de->d_name, &cible, 0) ? &cible : &st;
        Entree e;
        e.nom = de->d_name;
        e.chemin = chemin_joindre(dossier, e.nom);
        e.dossier = S_ISDIR(s->st_mode);
        e.cache = de->d_name[0] == '.';
        e.taille = S_ISREG(s->st_mode) ? (long long)s->st_size : -1;
        e.mtime = (long long)s->st_mtime;
        l.entrees.push_back(std::move(e));
    }
    closedir(d);
    return l;
}
void volume(std::vector<Place>& v, const std::string& racine, const std::string& nom, Lieu genre) {
    for (const Place& p : v)
        if (p.chemin == racine) return;
    if (!est_dossier(racine)) return;
    Place p;
    p.genre = genre, p.chemin = racine, p.nom = nom;
    struct statvfs fs;
    if (!statvfs(racine.c_str(), &fs)) p.libre = (long long)fs.f_bavail * (long long)fs.f_frsize;
    v.push_back(p);
}
// les dossiers d'un dossier de supports : <media>/<utilisateur>/<carte> (SteamOS 3.5 et suivants, les bureaux) et
// <media>/<carte> (SteamOS plus ancien : /run/media/mmcblk0p1). Un dossier au nom d'un utilisateur contient des cartes.
void supports(std::vector<Place>& v, const std::string& media, Lieu genre, bool utilisateurs) {
    DIR* d = opendir(media.c_str());
    if (!d) return;
    std::vector<std::string> noms;
    for (struct dirent* de; (de = readdir(d)) && noms.size() < 64;)
        if (de->d_name[0] != '.') noms.push_back(de->d_name);
    closedir(d);
    std::sort(noms.begin(), noms.end());
    const char* moi = getenv("USER");
    for (const std::string& n : noms) {
        const std::string c = media + "/" + n;
        if (utilisateurs && ((moi && n == moi) || est_dossier("/home/" + n))) supports(v, c, genre, false);
        else volume(v, c, n, genre);
    }
}
std::vector<Place> volumes() {
    std::vector<Place> v;
    supports(v, "/run/media", Lieu::Amovible, true);
    supports(v, "/media", Lieu::Amovible, true);
    supports(v, "/mnt", Lieu::Montage, false);
    volume(v, "/", "", Lieu::Racine);
    return v;
}
std::string perso() {
    const char* h = getenv("HOME");
    return h && *h ? net(h) : std::string();
}
std::vector<std::string> installs_steam() {
    const std::string h = perso();
    if (h.empty()) return {};
    return {h + "/.local/share/Steam", h + "/.steam/steam", h + "/.var/app/com.valvesoftware.Steam/.local/share/Steam"};
}
// XDG_DOWNLOAD_DIR="$HOME/Téléchargements" de user-dirs.dirs, sinon le nom anglais
std::string dossier_utilisateur(Lieu l) {
    const std::string h = perso();
    if (h.empty()) return {};
    const char* cle = l == Lieu::Telechargements ? "XDG_DOWNLOAD_DIR=" : l == Lieu::Bureau ? "XDG_DESKTOP_DIR=" : "XDG_DOCUMENTS_DIR=";
    const char* cfg = getenv("XDG_CONFIG_HOME");
    std::string r;
    const std::string f = lire_fichier((cfg && *cfg ? std::string(cfg) : h + "/.config") + "/user-dirs.dirs");
    size_t k = f.find(cle);
    if (k != std::string::npos) {
        k += strlen(cle);
        const size_t fin = f.find('\n', k);
        r = f.substr(k, fin == std::string::npos ? std::string::npos : fin - k);
        r.erase(std::remove(r.begin(), r.end(), '"'), r.end());
        if (r.rfind("$HOME", 0) == 0) r = h + r.substr(5);
    }
    if (r.empty() || r == h) r = h + (l == Lieu::Telechargements ? "/Downloads" : l == Lieu::Bureau ? "/Desktop" : "/Documents");
    return r;
}
#endif

// les valeurs « path » d'un libraryfolders.vdf (leurs \\ défaits)
std::vector<std::string> chemins_vdf(const std::string& vdf) {
    std::vector<std::string> r;
    size_t k = 0;
    while ((k = vdf.find("\"path\"", k)) != std::string::npos && r.size() < 32) {
        k += 6;
        const size_t q = vdf.find('"', k);
        if (q == std::string::npos) break;
        std::string v;
        size_t i = q + 1;
        for (; i < vdf.size() && vdf[i] != '"'; ++i) {
            if (vdf[i] == '\\' && i + 1 < vdf.size()) ++i;
            v += vdf[i];
        }
        r.push_back(v);
        k = i;
    }
    return r;
}

// les bibliothèques de Steam : steamapps/common de chacune, d'après le libraryfolders.vdf de chaque Steam trouvé
std::vector<std::string> bibliotheques_steam() {
    std::vector<std::string> r;
    for (const std::string& inst : installs_steam()) {
        std::vector<std::string> libs = chemins_vdf(lire_fichier(chemin_joindre(chemin_joindre(inst, "steamapps"), "libraryfolders.vdf")));
        if (libs.empty()) libs.push_back(inst);
        for (const std::string& lib : libs) {
            const std::string c = chemin_joindre(chemin_joindre(lib, "steamapps"), "common");
            if (!est_dossier(c)) continue;
            bool vu = false;
            for (const std::string& o : r) vu = vu || chemin_sous(o, c);
            if (!vu) r.push_back(c);
        }
    }
    return r;
}

std::vector<Place> lieux_machine() {
    std::vector<Place> r;
    auto ajouter = [&](Lieu genre, const std::string& c, const std::string& nom = "", long long libre = -1) {
        if (!est_dossier(c)) return;
        for (const Place& p : r)
            if (chemin_sous(p.chemin, c) && chemin_sous(c, p.chemin)) return;
        Place p;
        p.genre = genre, p.chemin = net(c), p.nom = nom, p.libre = libre;
        r.push_back(p);
    };
    ajouter(Lieu::Perso, perso());
    for (Lieu l : {Lieu::Telechargements, Lieu::Bureau, Lieu::Documents}) ajouter(l, dossier_utilisateur(l));
    for (const std::string& lib : bibliotheques_steam()) ajouter(Lieu::Steam, lib);
    for (const Place& v : volumes()) {
        if (v.genre == Lieu::Reseau) r.push_back(v);   // jamais interrogé
        else ajouter(v.genre, v.chemin, v.nom, v.libre);
    }
    return r;
}

// ================================================================ le modèle
enum class Pourquoi : uint8_t { Ouverture, Entree, Retour, Rafraichir };

void note(const std::wstring& t, int ton) { g_ex.note = t, g_ex.ton = ton; }

// La sélection de la manette (ou du clavier) sur la ligne i de la liste
void choisir_ligne(int i) {
    if (!g.pad_nav) return;
    g.zone_survol = g_ex.lignes.empty() ? (peut_monter() ? Z_EX_HAUT : Z_EX_FERMER) : Z_EX_LIGNE0 + std::clamp(i, 0, (int)g_ex.lignes.size() - 1);
}

// Ce que la liste montre de la liste lue : les entrées cachées et les fichiers que la demande ne prend pas seulement avec
// « tout afficher » (grisés s'ils ne peuvent pas être choisis), les dossiers d'abord, chaque groupe par nom.
void lignes() {
    Etat& s = g_ex;
    s.lignes.clear();
    s.caches = 0;
    std::vector<Entree> dossiers, fichiers;
    const bool disques = s.chemin.empty();
    for (Entree e : s.liste.entrees) {
        e.pris = !e.dossier && s.req.mode == Mode::Fichier && a_extension(e.nom, s.req.exts);
        const bool voulu = e.dossier || s.req.mode == Mode::Parcourir || e.pris;
        if ((e.cache || !voulu) && !s.tout && !disques) {
            s.caches++;
            continue;
        }
        e.grise = !e.dossier && !e.pris && s.req.mode != Mode::Parcourir;
        (e.dossier ? dossiers : fichiers).push_back(std::move(e));
    }
    auto par_nom = [](const Entree& a, const Entree& b) { return avant_naturel(a.nom, b.nom); };
    if (!disques) std::sort(dossiers.begin(), dossiers.end(), par_nom);
    std::sort(fichiers.begin(), fichiers.end(), par_nom);
    s.lignes = std::move(dossiers);
    s.lignes.insert(s.lignes.end(), fichiers.begin(), fichiers.end());
}

// "" : chaque disque, carte et point de montage, en lignes
Liste disques() {
    Liste l;
    for (const Place& p : g_ex.places) {
        if (p.genre != Lieu::Disque && p.genre != Lieu::Amovible && p.genre != Lieu::Reseau && p.genre != Lieu::Montage &&
            p.genre != Lieu::Racine)
            continue;
        Entree e;
        e.nom = u(libelle_lieu(p)), e.chemin = p.chemin, e.dossier = true;
        if (p.libre >= 0) e.detail = u(remplir(T("ex_libre"), taille_texte(p.libre)));
        l.entrees.push_back(std::move(e));
    }
    return l;
}

// Ouvre un dossier et le montre. Un dossier disparu : à l'ouverture ou au retour, le plus proche encore là ; ouvert à
// la main, l'explorateur reste où il est et le dit. focus : la ligne à choisir (le dossier d'où l'on vient).
void montrer(std::string c, Pourquoi pq, const std::string& focus = "") {
    Etat& s = g_ex;
    c = c.empty() ? c : net(c);
    if (parcourir() && !chemin_sous(c, s.req.racine)) {
        if (pq == Pourquoi::Entree) return note(remplir(T("ex_introuvable"), wide(c)), 2);
        c = s.req.racine;
    }
    if (pq == Pourquoi::Ouverture || pq == Pourquoi::Rafraichir) {
        s.places = parcourir() ? std::vector<Place>() : lieux_machine();
        if (!parcourir()) s.places.push_back(Place{Lieu::Ordinateur, "", "", -1});
    }
    Liste l = c.empty() ? disques() : lister(c);
    if (l.pb == Liste::Absent && pq != Pourquoi::Entree) {
        while (l.pb == Liste::Absent && !c.empty() && !(parcourir() && chemin_sous(s.req.racine, c))) {
            c = chemin_parent(c);
            l = c.empty() ? disques() : lister(c);
        }
    }
    if (l.pb == Liste::Absent && s.liste_faite) return note(remplir(T("ex_introuvable"), wide(c)), 2);
    if (pq == Pourquoi::Entree && s.liste_faite && minuscules(c) != minuscules(s.chemin)) s.retour.push_back(s.chemin);
    l.chemin = c;
    s.chemin = c;
    s.liste = std::move(l);
    s.liste_faite = true;
    s.defil = 0;
    s.vu = -1;
    lignes();
    if (s.liste.tronquee) note(remplir(T("ex_tronque"), std::to_wstring(s.lignes.size())), 0);
    else note(s.req.legende, 0);
    int i = 0;
    for (size_t k = 0; k < s.lignes.size(); k++)
        if (!focus.empty() && minuscules(s.lignes[k].chemin) == minuscules(focus)) i = (int)k;
    choisir_ligne(i);
}

void prendre(const std::string& c, bool dossier) {
    Etat& s = g_ex;
    const std::string ou = dossier ? c : chemin_parent(c);
    bool trouve = false;
    for (auto& d : s.derniers)
        if (d.first == s.req.but) d.second = ou, trouve = true;
    if (!trouve && !s.req.but.empty()) s.derniers.emplace_back(s.req.but, ou);
    s.choisi = true;
    s.resultat = c;
    s.ouvert = false;
}

void activer(const Entree& e) {
    if (e.dossier) return montrer(e.chemin, Pourquoi::Entree);
    if (g_ex.req.mode == Mode::Dossier) return note(T("ex_dossier_seul"), 2);
    if (g_ex.req.mode == Mode::Fichier && e.pris) prendre(e.chemin, false);
}

// colonne de la zone sélectionnée : 1 la liste, 2 les lieux, 0 ailleurs
int colonne(int z, int* i) {
    if (z >= Z_EX_LIGNE0 && z <= Z_EX_LIGNE_FIN) return *i = z - Z_EX_LIGNE0, 1;
    if (z >= Z_EX_LIEU0 && z <= Z_EX_LIEU_FIN) return *i = z - Z_EX_LIEU0, 2;
    return 0;
}

}  // namespace

// ================================================================ chemins (publics)
bool chemin_racine(const std::string& p0) {
    const std::string p = net(p0);
    return p == "/" || (lecteur(p) && p.size() == 3) ||
           (p.size() > 2 && p[0] == '\\' && p[1] == '\\' && std::count(p.begin() + 2, p.end(), '\\') <= 1);
}
std::string chemin_parent(const std::string& p0) {
    const std::string p = net(p0);
    if (p.empty() || chemin_racine(p)) return "";
    size_t k = p.size();
    while (k > 0 && !sep(p[k - 1])) k--;
    if (k == 0) return "";
    const std::string r = p.substr(0, k - 1);
    return r.empty() ? "/" : net(r);
}
std::string chemin_joindre(const std::string& d0, const std::string& nom) {
    if (d0.empty()) return nom;
    const std::string d = net(d0);
    return sep(d.back()) ? d + nom : d + sep_de(d) + nom;
}
std::string chemin_nom(const std::string& p0) {
    const std::string p = net(p0);
    if (p == "/") return "/";
    if (lecteur(p) && p.size() == 3) return p.substr(0, 2);
    size_t k = p.size();
    while (k > 0 && !sep(p[k - 1])) k--;
    return p.substr(k);
}
bool chemin_sous(const std::string& p0, const std::string& d0) {
    if (d0.empty()) return false;
    std::string a = net(p0), b = net(d0);
    if (chemin_windows(a) || chemin_windows(b)) {
        a = minuscules(a), b = minuscules(b);
        std::replace(a.begin(), a.end(), '/', '\\');
        std::replace(b.begin(), b.end(), '/', '\\');
    }
    if (a.compare(0, b.size(), b) != 0) return false;
    return a.size() == b.size() || sep(b.back()) || sep(a[b.size()]);
}
bool avant_naturel(const std::string& x, const std::string& y) {
    size_t a = 0, b = 0;
    while (a < x.size() && b < y.size()) {
        const bool da = std::isdigit((unsigned char)x[a]) != 0, db = std::isdigit((unsigned char)y[b]) != 0;
        if (da && db) {   // un nombre contre un nombre : par sa valeur
            size_t ea = a, eb = b;
            while (ea < x.size() && std::isdigit((unsigned char)x[ea])) ea++;
            while (eb < y.size() && std::isdigit((unsigned char)y[eb])) eb++;
            size_t sa = a, sb = b;
            while (sa + 1 < ea && x[sa] == '0') sa++;
            while (sb + 1 < eb && y[sb] == '0') sb++;
            if (ea - sa != eb - sb) return ea - sa < eb - sb;
            const int c = x.compare(sa, ea - sa, y, sb, eb - sb);
            if (c != 0) return c < 0;
            a = ea, b = eb;
            continue;
        }
        const int ca = std::tolower((unsigned char)x[a]), cb = std::tolower((unsigned char)y[b]);
        if (ca != cb) return ca < cb;
        a++, b++;
    }
    if (a < x.size() || b < y.size()) return b < y.size();
    return x < y;   // égaux à la casse près : un ordre stable
}

std::wstring taille_texte(long long o) {
    if (o < 0) return L"";
    wchar_t b[32];
    const bool fr = g.langue == Langue::Fr;
    if (o < 1000) swprintf(b, 32, fr ? L"%lld o" : L"%lld B", o);
    else if (o < 1000000) swprintf(b, 32, fr ? L"%lld ko" : L"%lld KB", (o + 999) / 1000);
    else if (o < 1000000000) swprintf(b, 32, fr ? L"%.1f Mo" : L"%.1f MB", o / 1e6);
    else swprintf(b, 32, fr ? L"%.1f Go" : L"%.1f GB", o / 1e9);
    std::wstring r = b;
    if (fr) std::replace(r.begin(), r.end(), L'.', L',');
    return r;
}
std::wstring date_texte(long long mtime) {
    if (mtime <= 0) return L"";
    const time_t t = (time_t)mtime;
    struct tm tm;
#ifdef _WIN32
    if (localtime_s(&tm, &t)) return L"";
#else
    if (!localtime_r(&t, &tm)) return L"";
#endif
    wchar_t b[32];
    swprintf(b, 32, L"%04d-%02d-%02d", tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday);
    return b;
}

// ================================================================ ce que le dessin montre
std::wstring libelle_lieu(const Place& p) {
    switch (p.genre) {
    case Lieu::Perso: return T("ex_perso");
    case Lieu::Telechargements: return T("ex_telechargements");
    case Lieu::Bureau: return T("ex_bureau");
    case Lieu::Documents: return T("ex_documents");
    case Lieu::Steam: return T("ex_steam");
    case Lieu::Racine: return T("ex_racine");
    case Lieu::Ordinateur: return T("ex_ordinateur");
    case Lieu::Montage: return wide(p.nom.empty() ? chemin_nom(p.chemin) : p.nom);
    case Lieu::Reseau: return remplir(T("ex_reseau"), wide(chemin_nom(p.chemin)));
    case Lieu::Amovible:
        if (!lecteur(p.chemin)) return p.nom.empty() ? std::wstring(T("ex_amovible")) : wide(p.nom);
        [[fallthrough]];
    case Lieu::Disque:
        return p.nom.empty() ? remplir(T("ex_disque"), wide(chemin_nom(p.chemin))) : wide(p.nom + " (" + chemin_nom(p.chemin) + ")");
    }
    return wide(p.nom);
}
std::wstring detail_lieu(const Place& p) {
    if (p.genre == Lieu::Steam) {   // « …/steamapps/common » : le dossier de la bibliothèque
        std::string lib = p.chemin;
        for (int i = 0; i < 2; ++i) {
            const std::string f = minuscules(chemin_nom(lib));
            if (f == "common" || f == "steamapps") lib = chemin_parent(lib);
        }
        const std::wstring l = wide(lib);
        return l.size() > 26 ? L"…" + l.substr(l.size() - 24) : l;
    }
    if (p.libre >= 0) return remplir(T("ex_libre"), taille_texte(p.libre));
    if (p.genre == Lieu::Amovible) return T("ex_amovible");
    return L"";
}
int lieu_courant() {
    const Etat& s = g_ex;
    int best = -1;
    size_t n = 0;
    for (size_t i = 0; i < s.places.size(); ++i) {
        const Place& p = s.places[i];
        if (p.genre == Lieu::Ordinateur) {
            if (s.chemin.empty()) return (int)i;
            continue;
        }
        if (!s.chemin.empty() && chemin_sous(s.chemin, p.chemin) && (best < 0 || p.chemin.size() > n)) best = (int)i, n = p.chemin.size();
    }
    return best;
}
std::vector<Miette> miettes() {
    const Etat& s = g_ex;
    std::vector<Miette> v;
    if (s.chemin.empty()) {
        v.push_back({T("ex_ordinateur"), "", false});
        return v;
    }
    std::string ancre;
    std::wstring nom;
    if (parcourir()) {
        ancre = net(s.req.racine), nom = wide(chemin_nom(ancre));
    } else {
        for (const Place& p : s.places) {
            const bool genre = p.genre == Lieu::Perso || p.genre == Lieu::Amovible || p.genre == Lieu::Montage || p.genre == Lieu::Racine;
            if (genre && chemin_sous(s.chemin, p.chemin) && p.chemin.size() > ancre.size()) ancre = net(p.chemin), nom = libelle_lieu(p);
        }
        if (ancre.empty()) {   // le disque, ou la racine du chemin
            std::string a = s.chemin;
            while (!chemin_parent(a).empty()) a = chemin_parent(a);
            ancre = a, nom = wide(chemin_nom(a));
        }
    }
    v.push_back({nom, ancre, false});
    const std::string reste = s.chemin.size() > ancre.size() ? s.chemin.substr(ancre.size()) : "";
    std::string a = ancre;
    size_t i = 0;
    while (i < reste.size()) {
        while (i < reste.size() && sep(reste[i])) i++;
        size_t j = i;
        while (j < reste.size() && !sep(reste[j])) j++;
        if (j > i) {
            a = chemin_joindre(a, reste.substr(i, j - i));
            v.push_back({wide(reste.substr(i, j - i)), a, false});
        }
        i = j;
    }
    if (v.size() > 4) {   // les 4 dernières, après « … » (qui mène à l'étape d'avant)
        std::vector<Miette> r;
        r.push_back({L"…", v[v.size() - 5].chemin, true});
        r.insert(r.end(), v.end() - 4, v.end());
        return r;
    }
    return v;
}
int icone_lieu(Lieu l) {
    switch (l) {
    case Lieu::Perso: return ICONE_PERSO;
    case Lieu::Telechargements: return ICONE_TELECHARGEMENTS;
    case Lieu::Bureau: return ICONE_BUREAU;
    case Lieu::Documents: return ICONE_DOCUMENTS;
    case Lieu::Steam: return ICONE_STEAM;
    case Lieu::Amovible: return ICONE_CARTE;
    case Lieu::Reseau: return ICONE_RESEAU;
    case Lieu::Ordinateur: return ICONE_ORDINATEUR;
    default: return ICONE_DISQUE;
    }
}
int icone_entree(const Entree& e) {
    if (g_ex.chemin.empty()) return ICONE_DISQUE;
    if (e.dossier) return ICONE_DOSSIER;
    const size_t p = e.nom.rfind('.');
    const std::string x = p == std::string::npos ? "" : minuscules(e.nom.substr(p + 1));
    if (x == "zip" || x == "rar" || x == "7z" || x == "nup" || x == "nsp" || x == "xci") return ICONE_PAQUET;
    if (x == "exe" || x == "dll" || x == "so" || x == "appimage" || x == "sh") return ICONE_PROGRAMME;
    return ICONE_FICHIER;
}

// ================================================================ actions
bool parcourir() { return g_ex.req.mode == Mode::Parcourir; }
bool peut_monter() {
    if (g_ex.chemin.empty()) return false;
    return !parcourir() || !chemin_sous(g_ex.req.racine, g_ex.chemin);
}
// Le mode Jeu de Steam (la session de gamescope) n'a ni bureau ni gestionnaire de fichiers ; un jeu Windows sous Proton
// y voit la même variable
bool peut_ouvrir_systeme() {
    const char* gs = getenv("GAMESCOPE_WAYLAND_DISPLAY");
    return !g_ex.chemin.empty() && !(gs && *gs);
}

void ouvrir(const Requete& r) {
    std::vector<std::pair<std::string, std::string>> d = std::move(g_ex.derniers);
    g_ex = Etat();
    g_ex.derniers = std::move(d);
    g_ex.req = r;
    g_ex.ouvert = true;
    // le premier dossier : le départ demandé (un fichier : son dossier), le dernier du but, Téléchargements, le dossier
    // personnel
    std::string dep = r.mode == Mode::Parcourir ? r.racine : r.depart, focus;
    if (!dep.empty() && genre_chemin(dep) == 0) focus = dep, dep = chemin_parent(dep);
    if (dep.empty())
        for (const auto& x : g_ex.derniers)
            if (x.first == r.but) dep = x.second;
    if (dep.empty()) {
        dep = dossier_utilisateur(Lieu::Telechargements);
        if (!est_dossier(dep)) dep = perso();
    }
    montrer(dep, Pourquoi::Ouverture, focus);
}

void fermer() { g_ex.ouvert = false; }

void retour() {
    Etat& s = g_ex;
    if (s.retour.empty()) return fermer();
    const std::string avant = s.retour.back(), de = s.chemin;
    s.retour.pop_back();
    montrer(avant, Pourquoi::Retour, de);
}

void monter() {
    if (!peut_monter()) return;
    const std::string de = g_ex.chemin;
    montrer(chemin_parent(de), Pourquoi::Entree, de);
}

void utiliser() {
    if (g_ex.req.mode == Mode::Dossier && !g_ex.chemin.empty() && g_ex.liste.pb != Liste::Absent) prendre(g_ex.chemin, true);
}

void basculer_tout() {
    Etat& s = g_ex;
    s.tout = !s.tout;
    std::string focus;
    int i = -1;
    if (colonne(g.zone_survol, &i) == 1 && i < (int)s.lignes.size()) focus = s.lignes[i].chemin;
    lignes();
    int k = 0;
    for (size_t j = 0; j < s.lignes.size(); j++)
        if (!focus.empty() && s.lignes[j].chemin == focus) k = (int)j;
    if (colonne(g.zone_survol, &i) == 1 || g.zone_survol == Z_AUCUNE) choisir_ligne(k);
    s.vu = -1;
}

void ouvrir_systeme() {
    if (!peut_ouvrir_systeme()) return;
#ifdef _WIN32
    ShellExecuteW(g.hwnd, L"open", wide(g_ex.chemin).c_str(), nullptr, nullptr, SW_SHOWNORMAL);
#else
    ShellExecuteW(g.hwnd, nullptr, wide(g_ex.chemin).c_str(), nullptr, nullptr, SW_SHOWNORMAL);   // xdg-open
#endif
}

void vers_lieux() {
    if (parcourir() || g_ex.places.empty()) return;
    const int i = lieu_courant();
    g.zone_survol = Z_EX_LIEU0 + std::max(0, i);
    g.pad_nav = true;
    g.sx = g.sy = -1;
}
void vers_liste() {
    int i = 0;
    if (colonne(g.zone_survol, &i) != 1) i = 0;
    g.pad_nav = true;
    g.sx = g.sy = -1;
    choisir_ligne(i);
}

bool deplacer(int dy) {
    int i = 0;
    const int c = colonne(g.zone_survol, &i);
    const int n = c == 1 ? (int)g_ex.lignes.size() : c == 2 ? (int)g_ex.places.size() : 0;
    if (!c || i + dy < 0 || i + dy >= n) return false;   // au bord : la zone voisine (chemin, boutons du bas)
    g.zone_survol = (c == 1 ? Z_EX_LIGNE0 : Z_EX_LIEU0) + i + dy;
    return true;
}

void defiler(float dy, bool lieux) { (lieux ? g_ex.defil_lieux : g_ex.defil) = std::max(0.f, (lieux ? g_ex.defil_lieux : g_ex.defil) + dy); }

bool action(int z) {
    Etat& s = g_ex;
    if (!s.ouvert) return false;
    if (z == Z_EX_FERMER) fermer();
    else if (z == Z_EX_HAUT) monter();
    else if (z == Z_EX_UTILISER) utiliser();
    else if (z == Z_EX_SYSTEME) ouvrir_systeme();
    else if (z == Z_EX_TOUT) basculer_tout();
    else if (z >= Z_EX_MIETTE0 && z <= Z_EX_MIETTE_FIN) {
        const std::vector<Miette> m = miettes();
        const int i = z - Z_EX_MIETTE0;
        if (i < (int)m.size() - 1) montrer(m[i].chemin, Pourquoi::Entree, m[i + 1].chemin);
    } else if (z >= Z_EX_LIEU0 && z <= Z_EX_LIEU_FIN) {
        const int i = z - Z_EX_LIEU0;
        if (i < (int)s.places.size()) {
            const std::string c = s.places[i].chemin;   // montrer change places : copie
            montrer(c, Pourquoi::Entree);
            g.zone_survol = g.pad_nav ? Z_EX_LIEU0 + i : g.zone_survol;   // la sélection reste sur le lieu
        }
    } else if (z >= Z_EX_LIGNE0 && z <= Z_EX_LIGNE_FIN) {
        const int i = z - Z_EX_LIGNE0;
        if (i < (int)s.lignes.size()) {
            const Entree e = s.lignes[i];   // activer peut lister un autre dossier à la place des lignes
            activer(e);
        }
    } else {
        return false;
    }
    return true;
}

}  // namespace ex
}  // namespace lz
