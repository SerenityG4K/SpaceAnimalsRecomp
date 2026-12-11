// L'extension « ui » des greffons dans le menu en jeu : voir ui_mods.h et plugin/sar_ui.h.
//
// Le registre, les catalogues, le constructeur et le modèle d'une page (focus, saisie, clavier à l'écran) sont le cœur,
// commun au launcher (ui_coeur.cpp). Ici : l'hôte du jeu (ui_hote.h), la pile des pages du menu, l'onglet Mods, la
// mise en page, le dessin et les entrées (allure du menu, menu_ui.h).
#include "ui_mods.h"

#include "ui_coeur.h"

#include "garde.h"
#include "menu.h"
#include "plugin/sar_ui.h"
#include "settings.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <type_traits>

namespace hos {

// ======================================================================== l'hôte du jeu (ui_hote.h)
namespace uih {
uint32_t hote() { return SAR_UI_HOST_GAME; }
// la langue choisie en haut du launcher (RECOMP_UI_LANG, l'un des codes de sar_ui.h « Languages ») quand il a lancé le
// jeu ; sinon celle du jeu
std::string langue() {
    static const std::string lanceur = [] {
        const char* e = getenv("RECOMP_UI_LANG");
        return std::string(e && *e && strlen(e) < 16 ? e : "");
    }();
    return lanceur.empty() ? language_code() : lanceur;
}
std::string profil() { return ""; }   // le jeu n'a pas de profils : un seul joueur
const char* journal_nom() { return "recomp_run.log"; }
void avis(const std::string& texte, int secondes) { menu::avis(texte, secondes); }
bool ouvrir_url(const char* url) { return menu::hote::ouvrir_url(url); }
bool presse_papiers(const std::string& t) { return menu::hote::presse_papiers(t); }
uint32_t texture_creer(int w, int h, const uint8_t* rgba, int octets_ligne) { return menu::textures::creer(w, h, rgba, octets_ligne); }
bool texture_maj(uint32_t t, const uint8_t* rgba, int octets_ligne) { return menu::textures::mettre_a_jour(t, rgba, octets_ligne); }
void texture_detruire(uint32_t t) { menu::textures::detruire(t); }
}  // namespace uih

namespace uic {
// ======================================================================== 4. pages, mise en page, dessin, entrées
using namespace menu;
using namespace menu::ui;


std::vector<Surface> g_pile;                  // la page à la racine de l'onglet, puis celles ouvertes au-dessus
int g_onglet = -1;                            // -1 Mods, sinon l'onglet de greffon numéro k
std::pair<int, std::string> g_onglet_cle{-1, ""};   // (greffon, id) de l'onglet ouvert : sa place peut changer
std::unique_ptr<Surface> g_surg;              // fenêtre surgissante (popup, page en tiroir)
bool g_surg_seule = false;                    // ouverte menu fermé
std::vector<std::string> g_mods_ids;          // onglet Mods : mod de chaque ligne
struct Boite {
    float y0, y1;
    int desc;
    float x0 = 0, x1 = 0;   // dans la largeur du contenu (0 à l) : toute, ou sa colonne
    bool centre = false;    // sa colonne est SAR_UI_ALIGN_CENTER
};
struct BoiteColonne {       // une colonne : sa boîte entière (son fond), marge comprise
    float x0, x1, y0, y1;
    int desc;               // son D_COLONNE
};
struct Zone {
    ImVec2 a, b;
    Surface* s;
    int desc;      // -1 : une entrée de la barre latérale (nav)
    int nav = -1;
};
std::vector<Zone> g_zones;

// question en cours (MkwUiApi.ask) : la première de la file

std::vector<OngletR> onglets_tries() {
    std::vector<OngletR> v;
    for (auto& [k, o] : g_onglets)
        if (!(o.drapeaux & SAR_UI_HIDDEN) && o.g >= 0 && plugin_actif(o.g) && !g_gr[o.g].ferme) v.push_back(o);
    std::stable_sort(v.begin(), v.end(), [](const OngletR& a, const OngletR& b) { return a.ordre != b.ordre ? a.ordre < b.ordre : a.seq < b.seq; });
    return v;
}

// relit la surface d'après le registre et la construit (fil qui présente)
void rafraichir(Surface& s) {
    s.descs.clear();
    s.nav_ids.clear();
    s.nav_labels.clear();
    if (s.g < 0) {   // l'onglet Mods : un mod par ligne
        g_mods_ids.clear();
        std::set<std::string> vus;
        for (int g = 0; g < plugin_nombre(); g++) {
            const std::string mod = plugin_mod(g);
            if (!vus.insert(mod).second) continue;
            bool options = false, actif = false, panne = false;
            int greffon = -1;
            for (int k = 0; k < plugin_nombre(); k++)
                if (plugin_mod(k) == mod && plugin_actif(k)) {
                    actif = true;
                    std::lock_guard<std::mutex> lk(g_mx);
                    if (g_gr[k].pages.count("options")) options = true, greffon = k;
                    panne = panne || g_gr[k].panne;
                }
            Desc d;
            d.g = D_ACTION;
            d.id = "mod:" + mod;
            d.label = mod;
            d.valeur = !actif ? T("ui_non_charge", "Not loaded", "Non chargé")
                       : options ? T("ui_options", "Options", "Options")
                       : panne ? T("ui_menu_stoppe", "Menu stopped", "Menu arrêté")
                               : T("ui_charge", "Loaded", "Chargé");
            d.aide = std::string(plugin_dossier(g)) +
                     (!actif ? T("ui_refus", "\nThe mod declined to load: see recomp_run.log.", "\nLe mod a refusé de se charger : voir recomp_run.log.")
                      : options ? ""
                      : panne ? T("ui_panne", "\nAn error in the mod's menu stopped it until the next start: see recomp_run.log.",
                                  "\nUne erreur dans le menu du mod l'a arrêté jusqu'au prochain lancement : voir recomp_run.log.")
                              : T("ui_sans_options", "\nThis mod has no options page.", "\nCe mod n'a pas de page d'options."));
            d.inerte = !actif;
            d.courant = greffon;
            s.descs.push_back(d);
            g_mods_ids.push_back(mod);
        }
        if (s.descs.empty()) {
            Desc d;
            d.g = D_TEXTE;
            d.label = T("ui_aucun_mod", "No mod is enabled. Put a mod in the game folder's mods/ and enable it in recomp.ini (mods = ...) or "
                        "with --mod <name>.",
                        "Aucun mod activé. Mettre un mod dans mods/ du dossier du jeu et l'activer dans recomp.ini (mods = ...) "
                        "ou avec --mod <nom>.");
            d.ton = SAR_UI_TONE_DIM;
            s.descs.push_back(d);
        }
        s.titre = T("ui_mods", "Mods", "Mods");
        return;
    }
    rafraichir_greffon(s);
}


void ouvrir_page_de(int g, const std::string& page);
void saisie_debut(const Desc& d);


Surface* surface_active() {
    if (g_surg) return g_surg.get();
    return g_pile.empty() ? nullptr : &g_pile.back();
}

void ouvrir_page_de(int g, const std::string& page) {
    uint32_t present = SAR_UI_PRESENT_PAGE;
    {
        std::lock_guard<std::mutex> lk(g_mx);
        auto it = g_gr[g].pages.find(page);
        if (it == g_gr[g].pages.end()) return;
        present = it->second.present;
    }
    if (present == SAR_UI_PRESENT_PAGE) {
        g_surg.reset();
        g_pile.push_back(surface_page(g, page));
    } else {   // tiroir et fenêtre surgissante : par-dessus ce qui est à l'écran
        g_surg = std::make_unique<Surface>(surface_page(g, page));
        g_surg->present = present;
    }
}

// ---- mise en page : la hauteur de chaque descripteur à la largeur l
float unite_k(const Ctx& c) { return c.s * 720.0f / 1080.0f; }   // unités de sar_ui.h (1080 lignes) → pixels
bool a_icone(const Surface& s, const Icone& i);
float hauteur(Ctx& c, const Surface& s, const Desc& d, float l) {
    const float u = c.s;
    switch (d.g) {
    case D_SECTION: return 36 * u;
    case D_TITRE: return paragraphe(c, c.f.titre, 22 * u, ImVec2(0, 0), 0, d.label.c_str(), l, false) + 14 * u;
    case D_TEXTE: return paragraphe(c, c.f.texte, 16 * u, ImVec2(0, 0), 0, d.label.c_str(), l, false) + 10 * u;
    case D_OCCUPE: return 34 * u;
    case D_ESPACE: return d.hauteur * unite_k(c);
    case D_IMAGE:
    case D_TOILE: return d.hauteur * unite_k(c);
    case D_PROGRES: return 40 * u;
    case D_LISTE_VIDE: return 34 * u;
    case D_CARTE: {
        const bool icone = a_icone(s, d.icone);
        const float li = l - 28 * u - (icone ? 38 * u : 0);
        const float h = 34 * u + (d.sous.empty() ? 0 : paragraphe(c, c.f.texte, 14 * u, ImVec2(0, 0), 0, d.sous.c_str(), li, false));
        return (icone ? std::max(h, 44 * u) : h) + 14 * u;
    }
    case D_ELEMENT: return (d.sous.empty() ? 44 : 58) * u;
    case D_BOUTON: return 48 * u;
    case D_COLONNE:
    case D_FIN_COLONNES: return 0;
    case D_DOCUMENT: {
        float h = 0;
        for (const Bloc& b : blocs_de(doc_de(s, d.id)))
            h += paragraphe(c, b.genre == 1 ? c.f.titre : c.f.texte, b.genre == 1 ? 19 * u : 15 * u, ImVec2(0, 0), 0, b.t.c_str(),
                            l - (b.genre == 2 ? 18 * u : 0), false) + 10 * u;
        return h;
    }
    default: return 40 * u;   // les lignes
    }
}

bool a_colonnes(const Surface& s) {
    for (const Desc& d : s.descs)
        if (d.g == D_COLONNE) return true;
    return false;
}

// mise en page dans la largeur l : une boîte par descripteur (boites[i] est celle de s.descs[i]) et une par colonne ;
// rend la hauteur totale. Des colonnes (SarUiBuilder.column jusqu'à columns_end ou la fin) côte à côte à partir de
// 900 unités de large, leur largeur selon leur poids ; plus étroit, l'une sous l'autre, chacune de toute la largeur.
// La marge (inset) entoure les descripteurs de la colonne ; la boîte de la colonne, marge comprise, est aussi haute
// que la plus haute du groupe : son fond la couvre.
float mise_en_page(Ctx& c, const Surface& s, float l, std::vector<Boite>& boites, std::vector<BoiteColonne>& cols) {
    const float k = unite_k(c), ecart = 24 * k;
    const bool cote = l >= 900 * k;
    const int n = (int)s.descs.size();
    boites.assign(n, Boite{0, 0, 0});
    for (int i = 0; i < n; i++) boites[i].desc = i;
    cols.clear();
    float y = 0;
    int i = 0;
    while (i < n) {
        const Desc& d = s.descs[i];
        if (d.g != D_COLONNE) {   // hors colonnes : toute la largeur
            const float h = hauteur(c, s, d, l);
            boites[i].y0 = y, boites[i].y1 = y + h, boites[i].x0 = 0, boites[i].x1 = l;
            y += h, i++;
            continue;
        }
        // un groupe : les colonnes jusqu'à columns_end (ou la fin)
        std::vector<int> debut;   // le D_COLONNE de chaque colonne
        int j = i;
        for (; j < n && s.descs[j].g != D_FIN_COLONNES; j++)
            if (s.descs[j].g == D_COLONNE) debut.push_back(j);
        const int fin = j;   // columns_end, ou n
        float poids = 0;
        for (int dc : debut) poids += s.descs[dc].part;
        const float dispo = cote ? l - ecart * (debut.size() - 1) : l;
        float x = 0, haut = 0;
        const size_t premiere = cols.size();
        for (size_t q = 0; q < debut.size(); q++) {
            const Desc& col = s.descs[debut[q]];
            const int a = debut[q] + 1, b = q + 1 < debut.size() ? debut[q + 1] : fin;
            const float w = cote ? dispo * col.part / std::max(poids, 0.001f) : l;
            const float m = std::min(col.hauteur * k, w * 0.25f), li = std::max(w - 2 * m, 40 * k);
            const float y0 = cote ? y : y + haut;
            float yy = y0 + m;
            boites[debut[q]].y0 = boites[debut[q]].y1 = y0, boites[debut[q]].x0 = x, boites[debut[q]].x1 = x + w;
            for (int e = a; e < b; e++) {
                const float h = hauteur(c, s, s.descs[e], li);
                boites[e].y0 = yy, boites[e].y1 = yy + h, boites[e].x0 = x + m, boites[e].x1 = x + m + li;
                boites[e].centre = col.style == SAR_UI_ALIGN_CENTER;
                yy += h;
            }
            const float hc = yy + m - y0;
            cols.push_back({x, x + w, y0, y0 + hc, debut[q]});
            if (cote) {
                haut = std::max(haut, hc);
                x += w + ecart;
            } else {
                haut += hc + (q + 1 < debut.size() ? ecart * 0.5f : 0);
            }
        }
        if (cote)   // côte à côte : toutes aussi hautes que la plus haute
            for (size_t q = premiere; q < cols.size(); q++) cols[q].y1 = cols[q].y0 + haut;
        y += haut;
        if (fin < n) boites[fin].y0 = boites[fin].y1 = y, boites[fin].x1 = l;
        i = fin + 1;
    }
    return y;
}

ImU32 couleur_ton(uint32_t ton) {
    switch (ton) {
    case SAR_UI_TONE_DIM: return kGris;
    case SAR_UI_TONE_INFO: return rvb(0x7FD4FF);
    case SAR_UI_TONE_OK: return kVert;
    case SAR_UI_TONE_WARN: return kAmbre;
    case SAR_UI_TONE_ERROR: return rvb(0xFF6B6B);
    default: return kTexte;
    }
}
void roue(Ctx& c, ImVec2 m, float r) {   // la roue du runtime : un arc qui tourne
    const double t = std::chrono::duration<double>(Horloge::now().time_since_epoch()).count();
    const float a0 = (float)std::fmod(t * 5.0, 6.2831853);
    c.d->PathArcTo(m, r, a0, a0 + 4.2f, 24);
    c.d->PathStroke(kVert, 0, std::max(1.5f, r * 0.25f));
}

// ---- icônes (sar_ui.h, SarUiIcon) : TEXTURE et AVATAR ; le runtime n'a pas de jeu d'icônes nommées (NAMED : rien)
bool a_icone(const Surface& s, const Icone& i) {
    if (i.genre == SAR_UI_ICON_AVATAR) return true;
    return i.genre == SAR_UI_ICON_TEXTURE && texture_de(s.g, i.texture);
}
void dessiner_icone(Ctx& c, const Surface& s, const Icone& i, ImVec2 p0, float t) {
    const ImVec2 p1(p0.x + t, p0.y + t), m(p0.x + t * 0.5f, p0.y + t * 0.5f);
    const uint64_t id = (i.genre == SAR_UI_ICON_TEXTURE || i.genre == SAR_UI_ICON_AVATAR) && i.texture && texture_de(s.g, i.texture)
                            ? textures::id(i.texture)
                            : 0;
    if (i.genre == SAR_UI_ICON_TEXTURE) {
        if (id) c.d->AddImageRounded(ImTextureRef((ImTextureID)id), p0, p1, ImVec2(0, 0), ImVec2(1, 1), kBlanc, t * 0.12f);
        return;
    }
    if (i.genre != SAR_UI_ICON_AVATAR) return;
    // un disque d'une couleur tirée du nom, sa première lettre dessus ; la texture ronde par-dessus
    static const uint32_t kTeintes[] = {0x2E7D5B, 0x2F6FA8, 0x8A4FB0, 0xB0584F, 0xA8812F, 0x3F8F8A, 0x6B7A2E, 0x9A3F6E};
    uint32_t h = 2166136261u;
    for (unsigned char ch_ : i.nom) h = (h ^ ch_) * 16777619u;
    c.d->AddCircleFilled(m, t * 0.5f, i.nom.empty() ? kGris : rvb(kTeintes[h % 8]));
    if (!i.nom.empty()) {
        size_t n = 1;
        while (n < i.nom.size() && ((unsigned char)i.nom[n] & 0xC0) == 0x80) n++;
        const std::string lettre = i.nom.substr(0, n);
        texte_milieu_centre(c, c.f.gras, t * 0.5f, m.x, m.y, kBlanc, lettre.c_str());
    }
    if (id) c.d->AddImageRounded(ImTextureRef((ImTextureID)id), p0, p1, ImVec2(0, 0), ImVec2(1, 1), kBlanc, t * 0.5f);
}

// ---- toile (SarUiBuilder.canvas) : le dessin du greffon, sous garde, donne ses listes à toile_triangles, qui les
// copie et les vérifie ; elles vont dans la liste de dessin seulement si le dessin s'est terminé sans faute.
struct Toile {
    SarUiCanvas c;   // en tête : le greffon nous rend ce pointeur
    int g = -1;
    ImVec2 o;        // coin de la boîte, en pixels de l'image
    struct Cmd {
        ImVec2 a, b;   // découpe, déjà dans la boîte
        uint64_t tex;
        uint32_t debut, n;
    };
    std::vector<ImDrawVert> v;   // un sommet par indice
    std::vector<Cmd> cmds;
    uint32_t n_vtx = 0, n_idx = 0;
    bool trop = false;
};
void toile_triangles(const SarUiCanvas* sc, const SarDrawList* listes, int n) {
    Toile* t = (Toile*)(void*)sc;
    if (!listes) return;
    for (int i = 0; i < std::clamp(n, 0, 64); i++) {
        const SarDrawList L = listes[i];
        if (!L.vtx || !L.idx || !L.cmd) continue;
        if (t->n_vtx + L.n_vtx > 32768 || t->n_idx + L.n_idx > 98304) {
            t->trop = true;
            return;
        }
        t->n_vtx += L.n_vtx, t->n_idx += L.n_idx;
        for (uint32_t k = 0; k < L.n_cmd; k++) {
            if (t->cmds.size() >= 256) {
                t->trop = true;
                return;
            }
            const SarDrawCmd m = L.cmd[k];
            if (m.idx_count % 3 || (uint64_t)m.idx_offset + m.idx_count > L.n_idx) continue;
            const uint64_t tex = texture_de(t->g, m.texture) ? textures::id(m.texture) : 0;
            if (!tex) continue;
            Toile::Cmd cmd;
            cmd.a = ImVec2(t->o.x + std::max(0.0f, m.clip[0]), t->o.y + std::max(0.0f, m.clip[1]));
            cmd.b = ImVec2(t->o.x + std::min(t->c.width, m.clip[2]), t->o.y + std::min(t->c.height, m.clip[3]));
            if (!(cmd.a.x < cmd.b.x && cmd.a.y < cmd.b.y)) continue;
            cmd.tex = tex;
            cmd.debut = (uint32_t)t->v.size();
            bool ok = true;
            for (uint32_t j = 0; j < m.idx_count && ok; j++) {
                const uint64_t vi = (uint64_t)m.vtx_offset + L.idx[m.idx_offset + j];
                if (vi >= L.n_vtx) {
                    ok = false;
                    break;
                }
                const SarDrawVert sv = L.vtx[vi];
                ImDrawVert dv;
                dv.pos = ImVec2(t->o.x + sv.x, t->o.y + sv.y);
                dv.uv = ImVec2(sv.u, sv.v);
                dv.col = sv.col;   // 0xAABBGGRR : l'ordre de Dear ImGui (IM_COL32)
                t->v.push_back(dv);
            }
            if (!ok) {   // un indice hors de la liste : la commande est laissée
                t->v.resize(cmd.debut);
                continue;
            }
            cmd.n = (uint32_t)t->v.size() - cmd.debut;
            t->cmds.push_back(cmd);
        }
    }
}
void dessiner_toile(Ctx& c, Surface& s, const Desc& d, ImVec2 a, ImVec2 b) {
    if (!d.dessin || s.g < 0 || b.x - a.x < 1 || b.y - a.y < 1) return;
    const std::string cle = d.id.empty() ? "#" + std::to_string((uintptr_t)d.dessin_user) : d.id;
    const auto maintenant = Horloge::now();
    auto it = s.etat.toiles_t.find(cle);
    const float dt = it == s.etat.toiles_t.end() ? 1.0f / 60 : std::chrono::duration<float>(maintenant - it->second).count();
    s.etat.toiles_t[cle] = maintenant;
    Toile t;
    t.c.size = sizeof(SarUiCanvas);
    t.c.width = b.x - a.x;
    t.c.height = b.y - a.y;
    t.c.scale = unite_k(c);   // 1 à 1080 lignes
    t.c.dt = std::clamp(dt, 0.0001f, 0.1f);
    t.c.triangles = toile_triangles;
    t.g = s.g;
    t.o = a;
    SarUiDrawFn fn = d.dessin;
    void* user = d.dessin_user;
    if (!sous_garde(s.g, "canvas draw", [&] { fn(&t.c, user); })) return;
    if (t.trop) {
        static bool dit = false;
        if (!dit) dit = true, journal(s.g, "ui: a canvas frame gave over 32768 vertices, 98304 indices or 256 commands: the rest is left out");
    }
    for (const Toile::Cmd& m : t.cmds) {
        c.d->PushClipRect(m.a, m.b, true);
        c.d->PushTexture(ImTextureRef((ImTextureID)m.tex));
        for (uint32_t k = 0; k < m.n;) {   // par paquets : les indices de Dear ImGui sont sur 16 bits
            const uint32_t n = std::min<uint32_t>(m.n - k, 3 * 8000);
            c.d->PrimReserve((int)n, (int)n);
            for (uint32_t j = 0; j < n; j++) {
                const ImDrawVert& v = t.v[m.debut + k + j];
                c.d->PrimWriteIdx((ImDrawIdx)c.d->_VtxCurrentIdx);
                c.d->PrimWriteVtx(v.pos, v.uv, v.col);
            }
            k += n;
        }
        c.d->PopTexture();
        c.d->PopClipRect();
    }
}

// dessine les descripteurs de s dans [a, b] ; aide : la description de l'élément qui a le focus
void dessiner_descs(Ctx& c, Surface& s, ImVec2 a, ImVec2 b, std::string* aide, bool focus_actif) {
    g_echelle = unite_k(c);
    const float u = c.s, bord = 22 * u, lc = b.x - a.x - 2 * bord, px = 18 * u;
    std::vector<Boite> boites;
    std::vector<BoiteColonne> cols;
    const float total = mise_en_page(c, s, lc, boites, cols), vue = b.y - a.y - 8 * u;
    const int f = index_focus(s);
    if (f >= 0 && focus_actif && s.etat.focus != s.etat.focus_vu) {   // le focus devient visible quand il change
        s.etat.focus_vu = s.etat.focus;
        const Boite& bf = boites[f];
        if (bf.y0 < s.etat.defil) s.etat.defil = bf.y0;
        if (bf.y1 > s.etat.defil + vue) s.etat.defil = bf.y1 - vue;
    }
    s.etat.defil = std::clamp(s.etat.defil, 0.0f, std::max(0.0f, total - vue));
    const float y0 = a.y + 4 * u - s.etat.defil;
    c.d->PushClipRect(a, b, true);
    const float trait = std::max(1.0f, u);
    for (const BoiteColonne& bc : cols) {   // le fond de chaque colonne, sous ses descripteurs
        const ImVec2 p0(a.x + bord + bc.x0, y0 + bc.y0), p1(a.x + bord + bc.x1, y0 + bc.y1);
        if (p1.y >= a.y && p0.y <= b.y) dessiner_toile(c, s, s.descs[bc.desc], p0, p1);
    }
    for (const Boite& bx : boites) {
        const float ya = y0 + bx.y0, yb = y0 + bx.y1, ym = (ya + yb) * 0.5f;
        if (yb < a.y || ya > b.y) continue;
        Desc& d = s.descs[bx.desc];
        if (d.g == D_COLONNE || d.g == D_FIN_COLONNES) continue;
        const bool foc = focus_actif && bx.desc == f;
        if (foc && aide) *aide = d.aide;
        const ImU32 texte_col = d.inerte ? kEteint : foc ? kBlanc : kTexte;
        const float xl = a.x + bord + bx.x0, xr = a.x + bord + bx.x1, l = xr - xl;
        // la ligne entière hors colonnes ; dans une colonne, sa largeur
        const bool pleine = bx.x0 <= 0 && bx.x1 >= lc;
        const float za = pleine ? a.x : xl - 8 * u, zb = pleine ? b.x : xr + 8 * u;
        if (d.focalisable()) g_zones.push_back({ImVec2(za, std::max(ya, a.y)), ImVec2(zb, std::min(yb, b.y)), &s, bx.desc});
        if (foc && d.g != D_BOUTON && d.g != D_CARTE) {
            c.d->AddRectFilled(ImVec2(za + trait, ya), ImVec2(zb - trait, yb), kFondLigne);
            c.d->AddRectFilled(ImVec2(za + trait, ya), ImVec2(za + trait + 3 * u, yb), kVert);
        }
        // SAR_UI_ALIGN_CENTER : le décalage qui centre une largeur w dans la colonne
        auto centrer = [&](float w) { return bx.centre ? std::max(0.0f, (l - w) * 0.5f) : 0.0f; };
        // un texte d'une ligne centré ; plus long, il revient à la ligne depuis la gauche
        auto une_ligne = [&](ImFont* f_, float t, const std::string& s_) {
            const float w = taille_de(f_, t, s_.c_str()).x;
            return w <= l ? centrer(w) : 0.0f;
        };
        switch (d.g) {
        case D_SECTION:
            texte_milieu(c, c.f.gras, 14 * u, xl, ya + 20 * u, kVert, d.label.c_str());
            c.d->AddLine(ImVec2(xl, ya + 31 * u), ImVec2(xr, ya + 31 * u), kTrait, trait);
            break;
        case D_TITRE: {
            const float dx = une_ligne(c.f.titre, 22 * u, d.label);
            paragraphe(c, c.f.titre, 22 * u, ImVec2(xl + dx, ya + 6 * u), kBlanc, d.label.c_str(), l - dx);
            break;
        }
        case D_TEXTE: {
            const float dx = une_ligne(c.f.texte, 16 * u, d.label);
            paragraphe(c, c.f.texte, 16 * u, ImVec2(xl + dx, ya + 4 * u), couleur_ton(d.ton), d.label.c_str(), l - dx);
            break;
        }
        case D_OCCUPE:
            roue(c, ImVec2(xl + 9 * u, ym), 8 * u);
            texte_milieu(c, c.f.texte, 16 * u, xl + 26 * u, ym, kTexte, d.label.c_str());
            break;
        case D_LISTE_VIDE: texte_milieu(c, c.f.texte, 16 * u, xl, ym, kGris, d.label.c_str()); break;
        case D_IMAGE: {
            const float w = d.part > 0 ? std::min(l, d.part * unite_k(c)) : l, dx = centrer(w);
            if (const uint64_t id = texture_de(s.g, d.texture) ? textures::id(d.texture) : 0)
                c.d->AddImage(ImTextureRef((ImTextureID)id), ImVec2(xl + dx, ya), ImVec2(xl + dx + w, yb));
            break;
        }
        case D_TOILE: {
            const float w = d.part > 0 ? std::min(l, d.part * unite_k(c)) : l, dx = centrer(w);
            dessiner_toile(c, s, d, ImVec2(xl + dx, ya), ImVec2(xl + dx + w, yb));
            break;
        }
        case D_ESPACE: break;
        case D_PROGRES: {
            texte_milieu(c, c.f.texte, 16 * u, xl, ym, kTexte, d.label.c_str());
            // le texte à droite a sa place (au moins celle de « 100 % »), la barre ce qui reste jusqu'au libellé, 220
            // points au plus : un long texte n'est plus dessiné sur la barre
            const float tw = d.valeur.empty() ? 0 : taille_de(c.f.gras, 15 * u, d.valeur.c_str()).x;
            const float lw = d.label.empty() ? 0 : taille_de(c.f.texte, 16 * u, d.label.c_str()).x + 16 * u;
            const float x1 = xr - std::max(70 * u, tw + 14 * u), ep = 4 * u;
            const float x0 = std::max(x1 - 220 * u, xl + lw);
            if (d.part < 0) {
                roue(c, ImVec2(x1 - 10 * u, ym), 8 * u);
            } else if (x1 - x0 >= 24 * u) {   // (plus de place pour la barre : le libellé et le texte seuls)
                c.d->AddRectFilled(ImVec2(x0, ym - ep), ImVec2(x1, ym + ep), alpha(kVertFonce, 0.45f), ep);
                c.d->AddRectFilled(ImVec2(x0, ym - ep), ImVec2(x0 + (x1 - x0) * std::clamp(d.part, 0.0f, 1.0f), ym + ep),
                                   d.ton ? couleur_ton(d.ton) : kVert, ep);
            }
            texte_milieu_droite(c, c.f.gras, 15 * u, xr, ym, kVertPale, d.valeur.c_str());
            break;
        }
        case D_DOCUMENT: {
            float yy = ya;
            for (const Bloc& bl : blocs_de(doc_de(s, d.id))) {
                const bool titre = bl.genre == 1;
                const float bpx = titre ? 19 * u : 15 * u, dx = bl.genre == 2 ? 18 * u : 0;
                if (bl.genre == 2) c.d->AddCircleFilled(ImVec2(xl + 6 * u, yy + bpx * 0.6f), 2.5f * u, kVertPale);
                yy += paragraphe(c, titre ? c.f.titre : c.f.texte, bpx, ImVec2(xl + dx, yy), titre ? kVert : kTexte, bl.t.c_str(), l - dx) + 10 * u;
            }
            break;
        }
        case D_BOUTON: {
            const float bw = std::min(l, taille_de(c.f.gras, px, d.label.c_str()).x + 48 * u), dx = centrer(bw);
            const ImVec2 p0(xl + dx, ya + 6 * u), p1(xl + dx + bw, yb - 6 * u);
            const ImU32 fond = d.style == SAR_UI_BUTTON_PRIMARY ? kVertFonce : d.style == SAR_UI_BUTTON_DANGER ? rvb(0x7A1F1F) : rvb(0x0C1F14);
            c.d->AddRectFilled(p0, p1, d.inerte ? alpha(fond, 0.4f) : fond, 5 * u);
            c.d->AddRect(p0, p1, foc ? kVert : kTrait, 5 * u, 0, foc ? 2 * trait : trait);
            texte_milieu_centre(c, c.f.gras, px, (p0.x + p1.x) * 0.5f, ym, texte_col, d.label.c_str());
            break;
        }
        case D_CARTE: {
            const ImVec2 p0(xl, ya + 4 * u), p1(xr, yb - 6 * u);
            c.d->AddRectFilled(p0, p1, rvb(0x0A1A11), 6 * u);
            c.d->AddRectFilled(p0, ImVec2(p0.x + 4 * u, p1.y), d.ton ? couleur_ton(d.ton) : kVertFonce, 2 * u);
            c.d->AddRect(p0, p1, foc ? kVert : kTrait, 6 * u, 0, foc ? 2 * trait : trait);
            float xt = p0.x + 16 * u;   // le titre et le texte, après l'icône
            if (a_icone(s, d.icone)) {
                dessiner_icone(c, s, d.icone, ImVec2(xt, p0.y + 8 * u), 28 * u);
                xt += 38 * u;
            }
            texte_milieu(c, c.f.gras, 17 * u, xt, p0.y + 17 * u, texte_col, d.label.c_str());
            if (!d.sous.empty()) paragraphe(c, c.f.texte, 14 * u, ImVec2(xt, p0.y + 30 * u), kTexte, d.sous.c_str(), l - 12 * u - (xt - p0.x));
            break;
        }
        case D_ELEMENT: {
            const float yt = d.sous.empty() ? ym : ya + 20 * u;
            float xt = xl;   // le titre, après l'icône
            if (a_icone(s, d.icone)) {
                const float ti = (d.sous.empty() ? 28 : 38) * u;
                dessiner_icone(c, s, d.icone, ImVec2(xl, ym - ti * 0.5f), ti);
                xt += ti + 10 * u;
            }
            texte_milieu(c, c.f.texte, px, xt, yt, texte_col, d.label.c_str());
            if (!d.sous.empty()) texte_milieu(c, c.f.texte, 14 * u, xt, ya + 42 * u, kGris, d.sous.c_str());
            float x = xr;
            for (int k = (int)d.noms.size() - 1; k >= 0; k--) {   // ses actions, à droite
                const bool sel = foc && s.etat.sous_focus == k + 1;
                const float w = taille_de(c.f.gras, 14 * u, d.noms[k].c_str()).x + 18 * u;
                const ImVec2 p0(x - w, ym - 13 * u), p1(x, ym + 13 * u);
                c.d->AddRectFilled(p0, p1, sel ? kVertFonce : rvb(0x0C1F14), 4 * u);
                c.d->AddRect(p0, p1, sel ? kVert : kTrait, 4 * u, 0, trait);
                texte_milieu_centre(c, c.f.gras, 14 * u, (p0.x + p1.x) * 0.5f, ym, sel ? kBlanc : kVertPale, d.noms[k].c_str());
                x -= w + 8 * u;
            }
            if (!d.detail.empty())
                texte_milieu_droite(c, c.f.gras, 15 * u, x - 6 * u, yt, d.ton == SAR_UI_TONE_DIM ? kGris : d.ton ? couleur_ton(d.ton) : kVertPale,
                                    d.detail.c_str());
            if (d.badge > 0 || d.badge == SAR_UI_BADGE_DOT) {
                const float bx0 = xt + taille_de(c.f.texte, px, d.label.c_str()).x + 10 * u;
                if (d.badge > 0) {
                    const std::string n = d.badge > 99 ? "99+" : std::to_string(d.badge);
                    const float w = std::max(20 * u, taille_de(c.f.gras, 12 * u, n.c_str()).x + 10 * u);
                    c.d->AddRectFilled(ImVec2(bx0, yt - 9 * u), ImVec2(bx0 + w, yt + 9 * u), kVert, 9 * u);
                    texte_milieu_centre(c, c.f.gras, 12 * u, bx0 + w * 0.5f, yt, kEncre, n.c_str());
                } else {
                    c.d->AddCircleFilled(ImVec2(bx0 + 4 * u, yt), 4 * u, kVert);
                }
            }
            if (d.drapeaux & SAR_UI_BUSY) roue(c, ImVec2(xl - 12 * u, yt), 6 * u);
            break;
        }
        default: {   // les lignes : le nom à gauche, la valeur à droite
            texte_milieu(c, c.f.texte, px, xl, ym, texte_col, d.label.c_str());
            const ImU32 vcol = d.inerte ? kEteint : foc ? kVert : kVertPale;
            const float fl = 16 * u;
            if (d.g == D_BASCULE) {
                const float w = 40 * u, hh = 20 * u, x1 = xr, x0 = x1 - w;
                c.d->AddRectFilled(ImVec2(x0, ym - hh * 0.5f), ImVec2(x1, ym + hh * 0.5f), d.courant ? kVertFonce : rvb(0x1C2A22), hh * 0.5f);
                c.d->AddCircleFilled(ImVec2(d.courant ? x1 - hh * 0.5f : x0 + hh * 0.5f, ym), hh * 0.38f, d.courant ? kBlanc : kGris);
            } else if (d.g == D_PLAGE) {
                const float nombre = 70 * u, piste = 190 * u, x1 = xr - nombre, x0 = x1 - piste, ep = 3 * u;
                c.d->AddRectFilled(ImVec2(x0, ym - ep), ImVec2(x1, ym + ep), alpha(kVertFonce, 0.45f), ep);
                c.d->AddRectFilled(ImVec2(x0, ym - ep), ImVec2(x0 + piste * d.part, ym + ep), foc ? kVert : kVertFonce, ep);
                c.d->AddCircleFilled(ImVec2(x0 + piste * d.part, ym), 7 * u, foc ? kBlanc : kVertPale);
                texte_milieu_droite(c, c.f.gras, px, xr, ym, vcol, d.valeur.c_str());
            } else if (d.g == D_SAISIE) {
                const bool ecrit = foc && g_saisie;
                std::string t = ecrit ? g_saisie_tampon : d.valeur;
                if (d.drapeaux & SAR_INPUT_PASSWORD) {
                    std::string p;
                    for (unsigned char ch_ : t)
                        if ((ch_ & 0xC0) != 0x80) p += "\xE2\x80\xA2";   // •
                    t = p;
                }
                const bool indice = t.empty() && !ecrit;
                if (indice) t = d.sous;
                const float w = std::min(l * 0.5f, 300 * u), x0 = xr - w;
                c.d->AddRectFilled(ImVec2(x0, ym - 14 * u), ImVec2(xr, ym + 14 * u), rvb(0x020503), 4 * u);
                c.d->AddRect(ImVec2(x0, ym - 14 * u), ImVec2(xr, ym + 14 * u), ecrit ? kVert : kTrait, 4 * u, 0, trait);
                c.d->PushClipRect(ImVec2(x0 + 6 * u, ym - 14 * u), ImVec2(xr - 6 * u, ym + 14 * u), true);
                const float tw = taille_de(c.f.texte, 16 * u, t.c_str()).x;
                const float tx0 = std::min(x0 + 8 * u, xr - 12 * u - tw);
                texte_milieu(c, c.f.texte, 16 * u, tx0, ym, indice ? kGris : kBlanc, t.c_str());
                if (ecrit && std::fmod(ImGui::GetTime(), 1.0) < 0.6)
                    c.d->AddLine(ImVec2(tx0 + tw + 2 * u, ym - 9 * u), ImVec2(tx0 + tw + 2 * u, ym + 9 * u), kVert, trait);
                c.d->PopClipRect();
            } else {   // choix, action
                const bool fleches = foc && d.g == D_CHOIX;
                const float place = l * 0.5f;
                const float vpx = taille_qui_tient(c.f.gras, px, 11 * u, u, place, d.valeur.c_str());
                const float tw = taille_de(c.f.gras, vpx, d.valeur.c_str()).x;
                const float tx0 = xr - fl - tw;
                texte_milieu(c, c.f.gras, vpx, tx0, ym, vcol, d.valeur.c_str());
                if (fleches) {
                    triangle(c, ImVec2(xr - 5 * u, ym), 10 * u, 1, kVert);
                    triangle(c, ImVec2(tx0 - fl + 5 * u, ym), 10 * u, 0, kVert);
                } else if (d.g == D_ACTION) {
                    triangle(c, ImVec2(xr - 5 * u, ym), 10 * u, 1, foc ? kVert : kGris);
                }
            }
            break;
        }
        }
    }
    c.d->PopClipRect();
    if (total > vue) {   // ascenseur
        const float hb = vue * vue / total, yb0 = a.y + 4 * u + (vue - hb) * (s.etat.defil / std::max(1.0f, total - vue));
        c.d->AddRectFilled(ImVec2(b.x - 5 * u, yb0), ImVec2(b.x - 2 * u, yb0 + hb), alpha(kVert, 0.55f), 2 * u);
    }
}

// une surface avec sa barre latérale (page SIDEBAR_CONTENT) ou seule
void dessiner_surface(Ctx& c, Surface& s, ImVec2 a, ImVec2 b, std::string* aide) {
    if (s.nav_ids.empty() || s.present != SAR_UI_PRESENT_PAGE) {
        dessiner_descs(c, s, a, b, aide, true);
        return;
    }
    const float u = c.s, lb = std::min(240 * u, (b.x - a.x) * 0.32f), hl = 38 * u;
    for (int k = 0; k < (int)s.nav_ids.size(); k++) {
        const float ya = a.y + 4 * u + k * hl, yb = ya + hl;
        if (yb > b.y) break;
        const bool choisie = s.nav_ids[k] == s.etat.nav, foc = choisie && s.etat.dans_nav;
        if (choisie) c.d->AddRectFilled(ImVec2(a.x, ya), ImVec2(a.x + lb, yb), foc ? kFondLigne : rvb(0x3CFF7A, 12));
        if (foc) c.d->AddRectFilled(ImVec2(a.x, ya), ImVec2(a.x + 3 * u, yb), kVert);
        texte_milieu(c, c.f.texte, 17 * u, a.x + 16 * u, (ya + yb) * 0.5f, choisie ? kVert : kTexte, s.nav_labels[k].c_str());
        g_zones.push_back({ImVec2(a.x, ya), ImVec2(a.x + lb, yb), &s, -1, k});
    }
    c.d->AddLine(ImVec2(a.x + lb, a.y), ImVec2(a.x + lb, b.y), kTrait, std::max(1.0f, u));
    dessiner_descs(c, s, ImVec2(a.x + lb, a.y), b, s.etat.dans_nav ? nullptr : aide, !s.etat.dans_nav);
}

struct ZoneTouche {
    ImVec2 a, b;
    int x, y;
};
std::vector<ZoneTouche> g_zones_clavier;

void dessiner_clavier(Ctx& c, Surface& s) {
    g_zones_clavier.clear();
    const int f = index_focus(s);
    if (f < 0) return;
    const Desc& d = s.descs[f];
    const auto t = touches_de(d.drapeaux);
    g_clavier_y = std::clamp(g_clavier_y, 0, (int)t.size() - 1);
    g_clavier_x = std::clamp(g_clavier_x, 0, (int)t[g_clavier_y].size() - 1);
    const float u = c.s, w = std::min(c.w - 40 * u, 760 * u), ht = 46 * u, ec = 6 * u, bord = 18 * u, hc = 56 * u;
    const float h = bord + hc + (float)t.size() * (ht + ec) + bord;
    const ImVec2 a((c.w - w) * 0.5f, c.h - h - 16 * u), b(a.x + w, c.h - 16 * u);
    ombre(c, a, b, 20 * u, 0.9f);
    c.d->AddRectFilled(a, b, kFond, 8 * u);
    c.d->AddRect(a, b, kTrait, 8 * u, 0, std::max(1.0f, u));
    // en tête : le nom de la ligne, le texte saisi avec le curseur, la règle et le compte
    texte_milieu(c, c.f.gras, 15 * u, a.x + bord, a.y + bord + 8 * u, kVert, d.label.c_str());
    std::string compte = std::to_string(caracteres(g_saisie_tampon)) + " / " + std::to_string(d.courant);
    if (!d.aide.empty()) compte = d.aide + "   " + compte;
    texte_milieu_droite(c, c.f.texte, 13 * u, b.x - bord, a.y + bord + 8 * u, caracteres(g_saisie_tampon) < d.badge ? kAmbre : kGris,
                        compte.c_str());
    std::string vu = g_saisie_tampon;
    if (d.drapeaux & SAR_INPUT_PASSWORD) {
        vu.clear();
        for (int k = caracteres(g_saisie_tampon); k > 0; k--) vu += "\xE2\x80\xA2";   // •
    }
    const ImVec2 c0(a.x + bord, a.y + bord + 20 * u), c1(b.x - bord, a.y + bord + hc - 4 * u);
    c.d->AddRectFilled(c0, c1, rvb(0x020503), 4 * u);
    c.d->AddRect(c0, c1, kVert, 4 * u, 0, std::max(1.0f, u));
    c.d->PushClipRect(ImVec2(c0.x + 6 * u, c0.y), ImVec2(c1.x - 6 * u, c1.y), true);
    const float tw = taille_de(c.f.texte, 17 * u, vu.c_str()).x, ym = (c0.y + c1.y) * 0.5f;
    const float tx0 = std::min(c0.x + 10 * u, c1.x - 14 * u - tw);
    if (vu.empty() && !d.sous.empty()) texte_milieu(c, c.f.texte, 17 * u, tx0, ym, kGris, d.sous.c_str());
    else texte_milieu(c, c.f.texte, 17 * u, tx0, ym, kBlanc, vu.c_str());
    if (std::fmod(ImGui::GetTime(), 1.0) < 0.6) c.d->AddLine(ImVec2(tx0 + tw + 2 * u, ym - 10 * u), ImVec2(tx0 + tw + 2 * u, ym + 10 * u), kVert, std::max(1.0f, u));
    c.d->PopClipRect();
    // les touches
    float y = a.y + bord + hc + ec;
    const float lw = w - 2 * bord;
    for (int ly = 0; ly < (int)t.size(); ly++) {
        float total = 0;
        for (const Touche& k : t[ly]) total += k.poids;
        const float unite = std::min((lw + ec) / 10.0f, (lw + ec) / total);   // une touche ordinaire, avec son écart
        float x = a.x + (w - unite * total + ec) * 0.5f;
        for (int lx = 0; lx < (int)t[ly].size(); lx++) {
            const Touche& k = t[ly][lx];
            const ImVec2 p0(x, y), p1(x + unite * k.poids - ec, y + ht);
            const bool sel = lx == g_clavier_x && ly == g_clavier_y;
            const bool actif = (k.genre == TG_MAJ && g_clavier_maj) || (k.genre == TG_OK && caracteres(g_saisie_tampon) >= d.badge);
            const ImU32 fond = sel ? kVertFonce : k.genre == TG_OK && actif ? rvb(0x15402A) : k.genre == TG_CAR ? rvb(0x0C1F14) : rvb(0x081610);
            c.d->AddRectFilled(p0, p1, fond, 5 * u);
            c.d->AddRect(p0, p1, sel ? kVert : actif ? kVertPale : kTrait, 5 * u, 0, sel ? 2 * u : std::max(1.0f, u));
            texte_milieu_centre(c, k.genre == TG_CAR ? c.f.texte : c.f.gras, k.genre == TG_CAR ? 20 * u : 15 * u, (p0.x + p1.x) * 0.5f,
                                (p0.y + p1.y) * 0.5f, sel ? kBlanc : k.genre == TG_OK && !actif ? kEteint : kTexte, k.t.c_str());
            g_zones_clavier.push_back({p0, p1, lx, ly});
            x += unite * k.poids;
        }
        y += ht + ec;
    }
}
bool clic_clavier(Surface& s, float x, float y) {
    for (const ZoneTouche& z : g_zones_clavier)
        if (x >= z.a.x && x < z.b.x && y >= z.a.y && y < z.b.y) {
            const int f = index_focus(s);
            if (f < 0) return true;
            const auto t = touches_de(s.descs[f].drapeaux);
            if (z.y < (int)t.size() && z.x < (int)t[z.y].size()) {
                g_clavier_x = z.x, g_clavier_y = z.y;
                clavier_presser(s, t[z.y][z.x]);
            }
            return true;
        }
    return false;
}


// la question à dessiner (d'un build ou de la file) : un cadre au milieu, au-dessus de tout
void dessiner_question(Ctx& c, const std::string& titre, const std::string& texte, const std::vector<std::string>& reponses,
                       uint32_t style, int choix) {
    const float u = c.s, w = std::min(c.w - 40 * u, 560 * u), bord = 24 * u, l = w - 2 * bord;
    const float ht = paragraphe(c, c.f.texte, 16 * u, ImVec2(0, 0), 0, texte.c_str(), l, false);
    const int n = (int)reponses.size() + 1;
    const float hb = 40 * u, h = 64 * u + ht + 16 * u + n * (hb + 8 * u) + 12 * u;
    c.d->AddRectFilled(ImVec2(0, 0), ImVec2(c.w, c.h), kVoile);
    const ImVec2 a((c.w - w) * 0.5f, (c.h - h) * 0.5f), b(a.x + w, a.y + h);
    ombre(c, a, b, 24 * u, 0.9f);
    c.d->AddRectFilled(a, b, kFond, 6 * u);
    c.d->AddRect(a, b, kTrait, 6 * u, 0, std::max(1.0f, u));
    texte_milieu(c, c.f.titre, 22 * u, a.x + bord, a.y + 32 * u, kVert, titre.c_str());
    float y = a.y + 56 * u;
    y += paragraphe(c, c.f.texte, 16 * u, ImVec2(a.x + bord, y), kTexte, texte.c_str(), l) + 16 * u;
    for (int k = 0; k < n; k++) {
        const bool annuler = k == n - 1, sel = k == choix;
        const std::string t = annuler ? T("ui_cancel", "Cancel", "Annuler") : reponses[k];
        const ImU32 fond = !annuler && k == 0 && style == SAR_UI_BUTTON_DANGER ? rvb(0x7A1F1F)
                           : !annuler && k == 0 && style == SAR_UI_BUTTON_PRIMARY ? kVertFonce : rvb(0x0C1F14);
        const ImVec2 p0(a.x + bord, y), p1(b.x - bord, y + hb);
        c.d->AddRectFilled(p0, p1, fond, 5 * u);
        c.d->AddRect(p0, p1, sel ? kVert : kTrait, 5 * u, 0, sel ? 2 * u : std::max(1.0f, u));
        texte_milieu_centre(c, c.f.gras, 17 * u, (p0.x + p1.x) * 0.5f, y + hb * 0.5f, sel ? kBlanc : kTexte, t.c_str());
        g_zones.push_back({p0, p1, nullptr, -100 - k});
        y += hb + 8 * u;
    }
}

// ---- notifications
struct ZoneNotif {
    ImVec2 a, b;
    size_t i;
};
std::vector<ZoneNotif> g_zones_notifs;

// la notification à répondre pendant la partie qui a les boutons (la plus récente avec hold_button ou dismiss_button,
// menu fermé) : tenir_notifications la suit à chaque image, le dessin montre ses boutons et l'anneau
struct Tenue {
    uint64_t num = 0;               // NotifR.num ; 0 : aucune
    float part = 0;                 // l'anneau, 0 à 1
    bool arme_t = false, arme_e = false;   // le bouton a été relâché depuis que la carte est là
};
Tenue g_tenue;
Signe signe_bouton(uint32_t b) {   // SAR_UI_BUTTON_* → le signe des invites
    return b == SAR_UI_BUTTON_A ? kValider : b == SAR_UI_BUTTON_B ? kRetour : b == SAR_UI_BUTTON_Y ? kNord : kOuest;
}
// la ligne des boutons d'une carte à tenir : « (A) Maintenir pour accepter   (B) Ignorer », l'anneau autour du premier
void dessiner_tenue(Ctx& c, const NotifR& n, float x, float yc) {
    const float u = c.s, px = 13 * u, hh = px + 10 * u;
    Ctx cp = c;
    cp.pad = true;   // (seule la manette répond pendant la partie)
    auto bouton = [&](uint32_t b, const char* mot, bool anneau) {
        const Invite in{signe_bouton(b), mot};
        const float w = signe(cp, px, ImVec2(x, yc - hh * 0.5f), in, true);
        if (anneau) {
            const ImVec2 m(x + w * 0.5f, yc);
            const float r = hh * 0.5f + 3 * u;
            c.d->AddCircle(m, r, alpha(kVertFonce, 0.6f), 40, 2 * u);
            if (g_tenue.part > 0) {
                const float a0 = -1.5707963f;
                c.d->PathArcTo(m, r, a0, a0 + 6.2831853f * std::min(1.0f, g_tenue.part), 40);
                c.d->PathStroke(kVert, 0, 3 * u);
            }
            x += 4 * u;
        }
        x += w + 7 * u;
        texte_milieu(c, c.f.texte, px, x, yc, kTexte, mot);
        x += taille_de(c.f.texte, px, mot).x + 18 * u;
    };
    if (n.tenir) bouton(n.tenir, T("ui_tenir", "Hold to accept", "Maintenir pour accepter"), true);
    if (n.ecarter) bouton(n.ecarter, T("ui_ecarter", "Dismiss", "Ignorer"), false);
}

void dessiner_notifications(Ctx& c) {
    std::vector<NotifR> v;
    {
        std::lock_guard<std::mutex> lk(g_mx);
        const auto t = Horloge::now();
        for (auto it = g_notifs.begin(); it != g_notifs.end();)
            if (!notification_vivante(*it, t)) ecarter_sous_verrou(*it), it = g_notifs.erase(it);
            else ++it;
        v.assign(g_notifs.begin(), g_notifs.end());
    }
    g_zones_notifs.clear();
    const float u = c.s, w = std::min(360 * u, c.w * 0.4f), m = 14 * u, l = w - 32 * u;
    float y = m + (settings().show_fps ? 34 * u : 0);
    for (size_t i = v.size(); i-- > 0;) {   // la plus récente en haut
        const NotifR& n = v[i];
        const float ht = n.texte.empty() ? 0 : paragraphe(c, c.f.texte, 14 * u, ImVec2(0, 0), 0, n.texte.c_str(), l, false) + 4 * u;
        const bool tenue = g_tenue.num && g_tenue.num == n.num;   // elle a les boutons : leur ligne sous le texte
        const float h = 34 * u + ht + 8 * u + (tenue ? 32 * u : 0);
        const ImVec2 a(c.w - m - w, y), b(c.w - m, y + h);
        c.d->AddRectFilled(a, b, rvb(0x030604, 225), 6 * u);
        c.d->AddRectFilled(a, ImVec2(a.x + 4 * u, b.y), n.ton ? couleur_ton(n.ton) : kVert, 2 * u);
        texte_milieu(c, c.f.gras, 16 * u, a.x + 16 * u, a.y + 18 * u, kBlanc, n.titre.c_str());
        if (!n.texte.empty()) paragraphe(c, c.f.texte, 14 * u, ImVec2(a.x + 16 * u, a.y + 32 * u), kTexte, n.texte.c_str(), l);
        if (tenue) dessiner_tenue(c, n, a.x + 16 * u, b.y - 20 * u);
        else if (!n.page.empty() || n.activer) texte_milieu_droite(c, c.f.texte, 12 * u, b.x - 10 * u, a.y + 18 * u, kGris, "F2");
        g_zones_notifs.push_back({a, b, i});
        y += h + 8 * u;
        if (y > c.h * 0.6f) break;
    }
}

// ---- demandes des greffons (open, popup) traitées sur le fil qui présente
void traiter_demandes() {
    ecartees_traiter();   // les rappels dismissed des notifications parties
    std::vector<std::pair<int, std::string>> ouv, surg;
    std::vector<int> pannes;
    int onglet = -2;   // la place de l'onglet ouvert parmi ceux montrés : -1 s'il n'y est plus
    {
        std::lock_guard<std::mutex> lk(g_mx);
        ouv.swap(g_ouvertures);
        surg.swap(g_surgissantes);
        pannes.swap(g_pannes);
        if (g_onglet >= 0) {
            const auto v = onglets_tries();
            onglet = -1;
            for (int k = 0; k < (int)v.size(); k++)
                if (v[k].g == g_onglet_cle.first && v[k].id == g_onglet_cle.second) onglet = k;
        }
    }
    // un greffon en panne : ses surfaces s'en vont (son onglet aussi, ci-dessous)
    for (int g : pannes) {
        if (g_surg && g_surg->g == g) g_surg.reset(), g_surg_seule = false;
        for (size_t i = g_pile.size(); i-- > 1;)
            if (g_pile[i].g == g) g_pile.erase(g_pile.begin() + (long)i);
        g_saisie = false;
    }
    if (onglet == -1) menu::mods::ouvrir_onglet(-1);   // l'onglet ouvert a été retiré : l'onglet Mods
    else if (onglet >= 0) g_onglet = onglet;
    for (auto& [g, page] : surg) {
        if (page.empty()) {
            if (g_surg && g_surg->g == g) g_surg.reset(), g_surg_seule = false;
            continue;
        }
        g_surg = std::make_unique<Surface>(surface_page(g, page));
        g_surg->present = SAR_UI_PRESENT_POPUP;
        g_surg_seule = !menu::ouvert();
        g_saisie = false;
    }
    for (auto& [g, page] : ouv) {
        if (page.empty()) {   // retour : le tiroir ou la page du dessus
            if (g_surg) g_surg.reset(), g_surg_seule = false;
            else if (g_pile.size() > 1) g_pile.pop_back();
            continue;
        }
        if (page.compare(0, 5, "core:") == 0) {
            if (page == "core:mods") menu::mods::ouvrir_onglet(-1);
            continue;
        }
        if (!menu::ouvert()) {   // menu fermé : la page vient en fenêtre surgissante
            g_surg = std::make_unique<Surface>(surface_page(g, page));
            g_surg->present = SAR_UI_PRESENT_POPUP;
            g_surg_seule = true;
            continue;
        }
        ouvrir_page_de(g, page);
    }
}

}  // namespace uic
using namespace uic;


// ======================================================================== interface pour menu.cpp
namespace menu {
namespace mods {

int nb_onglets() {
    std::lock_guard<std::mutex> lk(g_mx);
    return (int)onglets_tries().size();
}
std::string titre_onglet(int k) {
    if (k < 0) return T("ui_onglet_mods", "MODS", "MODS");   // en capitales comme les onglets du menu
    OngletR o;
    {
        std::lock_guard<std::mutex> lk(g_mx);
        const auto v = onglets_tries();
        if (k >= (int)v.size()) return "";
        o = v[k];
    }
    return titre_de(o.g, o.titre, o.titre_cle);
}
int badge_onglet(int k) {
    std::lock_guard<std::mutex> lk(g_mx);
    const auto v = onglets_tries();
    return k >= 0 && k < (int)v.size() ? v[k].badge : 0;
}
void ouvrir_onglet(int k) {
    g_pile.clear();
    g_saisie = false;
    g_onglet = k;
    g_onglet_cle = {-1, ""};
    Surface s;
    if (k >= 0) {
        std::lock_guard<std::mutex> lk(g_mx);
        const auto v = onglets_tries();
        if (k >= (int)v.size()) g_onglet = -1;   // (plus là : l'onglet Mods)
        if (k < (int)v.size()) {
            g_onglet_cle = {v[k].g, v[k].id};
            s.g = v[k].g;
            if (!v[k].page.empty()) s.page = v[k].page;
            else s.onglet = v[k].id;
        }
    }
    g_pile.push_back(std::move(s));
}
int onglet_ouvert() { return g_onglet; }
bool agir(Act a) {
    if (g_pile.empty()) ouvrir_onglet(g_onglet);
    Surface& s = g_pile.back();
    if (agir_surface(s, a)) return true;
    if (g_pile.size() > 1) {   // Retour : la page d'avant
        g_pile.pop_back();
        return true;
    }
    return false;
}
bool a_valeur(Act) {
    const Surface* s = g_pile.empty() ? nullptr : &g_pile.back();
    if (!s || s->etat.dans_nav) return false;
    const int f = index_focus(*s);
    if (f < 0) return false;
    const Genre g = s->descs[f].g;
    return g == D_CHOIX || g == D_PLAGE || g == D_BASCULE || (g == D_ELEMENT && !s->descs[f].noms.empty());
}
void dessiner_contenu(Ctx& c, ImVec2 a, ImVec2 b, std::string* aide, std::string* titre_page) {
    traiter_demandes();
    if (g_pile.empty()) ouvrir_onglet(g_onglet);
    g_zones.clear();
    Surface& s = g_pile.back();
    rafraichir(s);
    if (titre_page) *titre_page = g_pile.size() > 1 ? s.titre : "";
    dessiner_surface(c, s, a, b, aide);
}
bool saisie() { return g_saisie; }
void caractere(uint32_t cp) {
    if (!g_saisie) return;
    Surface* s = surface_active();
    if (!s) return;
    const int f = index_focus(*s);
    if (f < 0) return;
    inserer(s->descs[f], cp);
}
void saisie_valider() {
    if (!g_saisie) return;
    if (Surface* s = surface_active()) saisie_finir(*s);
}
void survol(float x, float y) {
    if (g_saisie) return;
    for (const Zone& z : g_zones)
        if (z.s && x >= z.a.x && x < z.b.x && y >= z.a.y && y < z.b.y) {
            if (z.desc >= 0 && z.desc < (int)z.s->descs.size()) {
                if (z.s->etat.focus != z.s->descs[z.desc].id) z.s->etat.sous_focus = 0;
                z.s->etat.focus = z.s->descs[z.desc].id;
                z.s->etat.dans_nav = false;
            }
            return;
        }
}
bool clic(float x, float y) {
    if (g_saisie)   // le clavier à l'écran d'abord
        if (Surface* s = surface_active(); s && clic_clavier(*s, x, y)) return true;
    for (const Zone& z : g_zones)
        if (z.s && x >= z.a.x && x < z.b.x && y >= z.a.y && y < z.b.y) {
            Surface& s = *z.s;
            g_saisie = false;
            if (z.desc == -1) {   // une entrée de la barre latérale
                if (z.nav >= 0 && z.nav < (int)s.nav_ids.size() && s.etat.nav != s.nav_ids[z.nav]) {
                    s.etat.nav = s.nav_ids[z.nav];
                    s.etat.focus.clear();
                    s.etat.defil = 0;
                }
                s.etat.dans_nav = true;
                return true;
            }
            if (z.desc < 0 || z.desc >= (int)s.descs.size()) return true;
            Desc& d = s.descs[z.desc];
            s.etat.focus = d.id;
            s.etat.dans_nav = false;
            if (d.g == D_PLAGE) {   // la piste : la valeur sous le curseur
                const float k = std::clamp((x - (z.b.x - 22 * (z.b.y - z.a.y) / 40 - 70 * (z.b.y - z.a.y) / 40 - 190 * (z.b.y - z.a.y) / 40)) /
                                               std::max(1.0f, 190 * (z.b.y - z.a.y) / 40),
                                           0.0f, 1.0f);
                Valeur v;
                v.d = std::clamp(d.lo + std::round(k * (d.hi - d.lo) / d.pas) * d.pas, d.lo, d.hi);
                changer(s, d, v);
            } else if (d.g == D_CHOIX) {   // moitié gauche : avant ; droite : après
                valider(s, d, x < (z.a.x + z.b.x) * 0.5f + (z.b.x - z.a.x) * 0.25f ? -1 : 1);
            } else {
                valider(s, d, 1);
            }
            return true;
        }
    return false;
}
void molette(int crans) {
    Surface* s = surface_active();
    if (s) s->etat.defil -= crans * 60.0f;
}
void defiler(float px) {
    Surface* s = surface_active();
    // px pour une fenêtre de 720 lignes, comme le launcher ; g_echelle (dernier dessin) vaut c.s × 720 / 1080
    if (s) s->etat.defil = std::max(0.0f, s->etat.defil + px * g_echelle * 1.5f);   // le dessin borne par le bas
}

bool modal() {
    if (g_surg) return true;
    for (const Surface& s : g_pile)
        if (s.etat.question) return true;
    QuestionR q;
    return question_file(&q);
}
void agir_modal(Act a) {
    QuestionR q;
    if (question_file(&q)) {   // la file des questions passe d'abord
        const int n = (int)q.reponses.size() + 1;
        if (!g_q_actif) g_q_actif = true, g_q_choix = n - 1;
        switch (a) {
        case HAUT:
        case GAUCHE: g_q_choix = (g_q_choix + n - 1) % n; break;
        case BAS:
        case DROITE: g_q_choix = (g_q_choix + 1) % n; break;
        case VALIDER: repondre_file(g_q_choix < n - 1 ? g_q_choix : -1); break;
        case RETOUR: repondre_file(-1); break;
        }
        return;
    }
    if (g_surg) {
        if (!agir_surface(*g_surg, a)) {
            g_surg.reset();
            g_surg_seule = false;
        }
        return;
    }
    if (!g_pile.empty()) agir_surface(g_pile.back(), a);
}
bool clic_modal(float x, float y) {
    if (g_saisie)
        if (Surface* s = surface_active(); s && clic_clavier(*s, x, y)) return true;
    for (const Zone& z : g_zones)
        if (z.desc <= -100 && x >= z.a.x && x < z.b.x && y >= z.a.y && y < z.b.y) {
            const int k = -100 - z.desc;
            QuestionR q;
            if (question_file(&q)) {
                repondre_file(k < (int)q.reponses.size() ? k : -1);
                return true;
            }
            for (Surface& s : g_pile)
                if (s.etat.question) {
                    s.etat.reponses[s.etat.q_id] = k < (int)s.etat.q_reponses.size() ? 1 + k : -1;
                    s.etat.question = false;
                    g_change = true;
                    return true;
                }
            return true;
        }
    if (g_surg) {
        if (clic(x, y)) return true;
        return true;
    }
    return false;
}
bool surgissante_seule() {
    if (g_surg && g_surg_seule) return true;
    QuestionR q;   // une question SHOW_NOW en tête de la file, menu fermé
    return !menu::ouvert() && question_file(&q) && q.maintenant;
}
bool a_dessiner() {
    traiter_demandes();
    if (g_surg) return true;
    std::lock_guard<std::mutex> lk(g_mx);
    return !g_notifs.empty() || !g_questions.empty();
}
void dessiner_dessus(Ctx& c, bool menu_ouvert) {
    if (!menu_ouvert) g_zones.clear();
    if (g_surg) {   // fenêtre surgissante (ou tiroir) : un cadre au milieu, ou à droite pour un tiroir
        Surface& s = *g_surg;
        rafraichir(s);
        const float u = c.s;
        const bool tiroir = s.present == SAR_UI_PRESENT_DRAWER;
        // une fenêtre dont la page a des colonnes : 1280 unités de large, autant que l'image le permet (sar_ui.h)
        const float w = tiroir ? std::min(c.w * 0.45f, 507 * u)
                               : std::min(c.w - 40 * u, a_colonnes(s) ? 1280 * unite_k(c) : 480 * u);
        std::vector<Boite> bt;
        std::vector<BoiteColonne> bc;
        const float hc = mise_en_page(c, s, w - 44 * u, bt, bc);
        const float hmax = tiroir ? c.h : c.h * 0.85f, hh = 56 * u, hi = 44 * u, haide = 0;
        const float h = tiroir ? c.h : std::min(hmax, hh + hc + 16 * u + hi + haide);
        const ImVec2 a(tiroir ? c.w - w : (c.w - w) * 0.5f, tiroir ? 0 : (c.h - h) * 0.5f), b(a.x + w, a.y + h);
        c.d->AddRectFilled(ImVec2(0, 0), ImVec2(c.w, c.h), kVoile);
        ombre(c, a, b, 24 * u, 0.9f);
        c.d->AddRectFilled(a, b, kFond, tiroir ? 0 : 6 * u);
        c.d->AddRect(a, b, kTrait, tiroir ? 0 : 6 * u, 0, std::max(1.0f, u));
        texte_milieu(c, c.f.titre, 22 * u, a.x + 22 * u, a.y + hh * 0.5f, kVert, s.titre.c_str());
        if (!s.sous.empty()) texte_milieu_droite(c, c.f.texte, 14 * u, b.x - 22 * u, a.y + hh * 0.5f, kGris, s.sous.c_str());
        c.d->AddLine(ImVec2(a.x, a.y + hh), ImVec2(b.x, a.y + hh), kTrait, std::max(1.0f, u));
        std::string aide;
        dessiner_descs(c, s, ImVec2(a.x, a.y + hh + 4 * u), ImVec2(b.x, b.y - hi), &aide, true);
        c.d->AddLine(ImVec2(a.x, b.y - hi), ImVec2(b.x, b.y - hi), kTrait, std::max(1.0f, u));
        const Invite in[] = {{kValider, T("ui_ok", "OK", "OK"), "Enter"}, {kRetour, T("ui_back", "Back", "Retour"), "Esc"}};
        const float ipx = 14 * u, iw = invites(c, ImVec2(0, 0), in, 2, ipx, false);
        invites(c, ImVec2(b.x - 22 * u - iw, b.y - hi + (hi - ipx - 10 * u) * 0.5f), in, 2, ipx, true);
        if (!aide.empty()) texte_milieu(c, c.f.texte, 13 * u, a.x + 22 * u, b.y - hi * 0.5f, kGris, aide.c_str());
        if (s.etat.question) dessiner_question(c, s.etat.q_titre, s.etat.q_texte, s.etat.q_reponses, s.etat.q_style, s.etat.q_choix);
    }
    for (Surface& s : g_pile)   // la question d'une page du menu
        if (s.etat.question && menu_ouvert) dessiner_question(c, s.etat.q_titre, s.etat.q_texte, s.etat.q_reponses, s.etat.q_style, s.etat.q_choix);
    QuestionR q;
    if (question_file(&q) && (menu_ouvert || g_surg || (q.maintenant && menu::ouvert()))) {
        const int n = (int)q.reponses.size() + 1;
        if (!g_q_actif) g_q_actif = true, g_q_choix = n - 1;
        dessiner_question(c, q.titre, q.texte, q.reponses, q.style, g_q_choix);
    }
    if (g_saisie)   // le clavier à l'écran, au-dessus de la page ou de la fenêtre qui a la ligne de texte
        if (Surface* s = surface_active()) dessiner_clavier(c, *s);
    dessiner_notifications(c);
}
bool presser_notification() {
    size_t n;
    {
        std::lock_guard<std::mutex> lk(g_mx);
        n = g_notifs.size();
    }
    for (size_t i = n; i-- > 0;)
        if (presser(i)) return true;
    return false;
}
bool clic_notification(float x, float y) {
    for (const ZoneNotif& z : g_zones_notifs)
        if (x >= z.a.x && x < z.b.x && y >= z.a.y && y < z.b.y) return presser(z.i), true;
    return false;
}

// ---- notifications à répondre pendant la partie (hold_button, dismiss_button : sar_ui.h)
uint32_t tenir_notifications(bool actif, uint32_t pad, const int entree[5]) {
    static Horloge::time_point avant{};
    static uint32_t garder = 0;   // entrées qui ont pressé ou écarté : gardées au jeu jusqu'à leur relâchement
    const auto t = Horloge::now();
    const float dt = avant == Horloge::time_point{} ? 0.0f : std::min(0.1f, std::chrono::duration<float>(t - avant).count());
    avant = t;
    garder &= pad;
    uint32_t pris = garder;
    NotifR n;
    if (actif) {
        std::lock_guard<std::mutex> lk(g_mx);
        for (size_t i = g_notifs.size(); i-- > 0;)   // la plus récente a les boutons
            if (g_notifs[i].tenir || g_notifs[i].ecarter) {
                n = g_notifs[i];
                break;
            }
    }
    if (!n.num) {
        g_tenue = Tenue();
        return pris;
    }
    if (g_tenue.num != n.num) {   // une autre carte : rien n'est tenu tant que ses boutons n'ont pas été relâchés
        g_tenue = Tenue();
        g_tenue.num = n.num;
    }
    auto bit_de = [&](uint32_t b) -> uint32_t {
        return b >= SAR_UI_BUTTON_Y && b <= SAR_UI_BUTTON_B && entree[b] > 0 && entree[b] < 32 ? 1u << entree[b] : 0;
    };
    const uint32_t bt = bit_de(n.tenir), be = bit_de(n.ecarter) & ~bt;
    pris |= bt | be;
    if (!(pad & bt)) g_tenue.arme_t = true;
    if (!(pad & be)) g_tenue.arme_e = true;
    if (be && g_tenue.arme_e && (pad & be)) {   // écartée tout de suite
        garder |= be;
        g_tenue = Tenue();
        ecarter_num(n.num);
        return pris;
    }
    if (bt && g_tenue.arme_t && (pad & bt)) g_tenue.part += dt / n.tenir_s;
    else g_tenue.part = std::max(0.0f, g_tenue.part - dt / 0.25f);   // relâchée trop tôt : l'anneau se vide vite
    if (g_tenue.part >= 1) {   // pleine : pressée (page, puis activate)
        garder |= bt;
        g_tenue = Tenue();
        presser_num(n.num);
    }
    return pris;
}

// ---- raccourcis : les éléments SHORTCUT de l'accueil du launcher, dans la barre des invites du menu (sar_ui.h)
std::vector<Raccourci> raccourcis() {
    if (modal() || g_saisie) return {};
    std::vector<AccueilR> v;
    {
        std::lock_guard<std::mutex> lk(g_mx);
        for (auto& [k, e] : g_accueil)
            if (e.genre == SAR_UI_HOME_SHORTCUT && !(e.drapeaux & SAR_UI_HIDDEN) && plugin_actif(e.g) && !g_gr[e.g].panne)
                v.push_back(e);
    }
    std::stable_sort(v.begin(), v.end(), [](const AccueilR& a, const AccueilR& b) {   // l'ordre de l'accueil
        return a.ordre != b.ordre ? a.ordre < b.ordre : a.seq < b.seq;
    });
    std::vector<Raccourci> r;
    bool pris_y = false, pris_x = false;
    for (const AccueilR& e : v) {
        Raccourci q;
        q.g = e.g;
        q.id = e.id;
        q.titre = titre_de(e.g, e.titre, e.titre_cle);
        if (e.badge > 99) q.titre += " (99+)";
        else if (e.badge > 0) q.titre += " (" + std::to_string(e.badge) + ")";
        else if (e.badge < 0) q.titre += " \xE2\x80\xA2";   // le point
        q.actif = !(e.drapeaux & SAR_UI_DISABLED);
        bool* pris = e.bouton == SAR_UI_BUTTON_Y ? &pris_y : e.bouton == SAR_UI_BUTTON_X ? &pris_x : nullptr;
        if (pris) {   // le premier dans l'ordre a le bouton ; les autres, le clic seulement
            q.bouton = *pris ? SAR_UI_BUTTON_NONE : e.bouton;
            *pris = true;
        }
        r.push_back(std::move(q));
    }
    return r;
}
bool raccourci(uint32_t bouton) {
    if (bouton == SAR_UI_BUTTON_NONE) return false;
    for (const Raccourci& r : raccourcis())
        if (r.bouton == bouton) return activer_raccourci(r.g, r.id);
    return false;
}
bool activer_raccourci(int g, const std::string& id) {
    if (modal() || g_saisie) return false;
    AccueilR e;
    uint32_t present = SAR_UI_PRESENT_PAGE;
    bool page = false;
    {
        std::lock_guard<std::mutex> lk(g_mx);
        const auto it = g_accueil.find({g, id});
        if (it == g_accueil.end() || it->second.genre != SAR_UI_HOME_SHORTCUT) return false;
        e = it->second;
        if (!e.page.empty() && e.page.compare(0, 5, "core:") != 0) {
            const auto p = g_gr[g].pages.find(e.page);
            if (p != g_gr[g].pages.end()) page = true, present = p->second.present;
        }
    }
    if (e.drapeaux & SAR_UI_DISABLED) return true;
    if (e.page == "core:mods") ouvrir_onglet(-1);
    if (page) {   // par-dessus le menu : un tiroir à droite ; une page qui n'est pas un tiroir, en fenêtre surgissante
        g_surg = std::make_unique<Surface>(surface_page(g, e.page));
        g_surg->present = present == SAR_UI_PRESENT_DRAWER ? SAR_UI_PRESENT_DRAWER : SAR_UI_PRESENT_POPUP;
        g_surg_seule = false;
    }
    if (e.activer) sous_garde(g, "shortcut activate", [&] { e.activer(e.user); });
    return true;
}

}  // namespace mods
}  // namespace menu
}  // namespace hos
