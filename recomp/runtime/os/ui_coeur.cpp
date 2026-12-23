// Le cœur de l'extension « ui » des greffons, commun au jeu et au launcher : voir ui_coeur.h.
//
// Trois parties, puis le modèle d'une page à l'écran :
//   1. le registre (pages, entrées, onglets, accueil, bienvenue, notifications, questions, documents) et la table
//      SarUiApi par greffon ;
//   2. les catalogues de textes des mods (<dossier du mod>/i18n/<langue>.json) ;
//   3. le constructeur : un build ajoute des descripteurs, ce que le joueur a fait revient par id au build suivant ;
//   4. les surfaces : construction, focus, valeurs changées, saisie et clavier à l'écran, notifications, questions.
#include "ui_coeur.h"

#include <cmath>
#include <cstdarg>

namespace hos {
namespace uic {
void journal(int g, const char* fmt, ...) __attribute__((format(printf, 2, 3)));
void journal(int g, const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    plugin_journal_v(g, fmt, ap);
    va_end(ap);
}

// texte UTF-8 coupé à `max` octets sur un caractère entier
std::string couper(const char* t, size_t max) {
    if (!t) return "";
    size_t n = strnlen(t, max + 1);
    if (n <= max) return std::string(t, n);
    n = max;
    while (n && ((unsigned char)t[n] & 0xC0) == 0x80) n--;
    return std::string(t, n);
}
std::string ch(const char* t) { return couper(t, 1023); }

bool id_valide(const char* id) {
    if (!id || !*id) return false;
    size_t n = 0;
    for (const char* p = id; *p; p++, n++) {
        const char c = *p;
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || strchr("._-:/", c))) return false;
    }
    return n <= 63;
}

// textes du runtime (anglais, français) : les rares mots que l'interface des mods ajoute au menu
bool francais() {
    return uih::langue().compare(0, 2, "fr") == 0;   // le launcher change de langue sans redémarrer
}
const char* T(const char* en, const char* fr) { return francais() ? fr : en; }

// ======================================================================== 1. registre
Icone icone_de(const SarUiIcon* i) {
    Icone r;
    if (!i) return r;
    r.genre = i->kind;
    r.texture = i->texture;
    r.nom = couper(i->name, 127);
    return r;
}


std::mutex g_mx;
std::mutex g_cat_mx;   // catalogues (texte_de) : pris sous g_mx parfois, jamais l'inverse
Greffe g_gr[kMax];
std::map<std::pair<int, std::string>, OngletR> g_onglets;   // (greffon, id)
std::map<std::pair<int, std::string>, AccueilR> g_accueil;
std::map<std::pair<int, std::string>, BienvenueR> g_bienvenues;
std::deque<NotifR> g_notifs;
std::deque<QuestionR> g_questions;
std::vector<std::pair<int, std::string>> g_ouvertures;     // open() : (greffon, page ; vide : retour)
std::vector<std::pair<int, std::string>> g_surgissantes;   // popup() : (greffon, page ; vide : fermer)
uint64_t g_seq = 0;
std::atomic<bool> g_change{false};

int greffon_de(void* ctx) {
    const intptr_t g = (intptr_t)ctx - 1;
    return g >= 0 && g < kMax && g < plugin_nombre() && plugin_actif((int)g) && g_gr[g].ui && !g_gr[g].ferme && !g_gr[g].panne
               ? (int)g
               : -1;
}
// texte du greffon copié avant tout verrou (une faute en le lisant, sous garde, ne doit pas laisser un verrou pris)
std::string copie(const char* t, size_t max = 1023) { return couper(t, max); }

// ---- les entrées de SarUiApi
void ui_log(void* ctx, const char* fmt, ...) {
    const intptr_t g = (intptr_t)ctx - 1;
    va_list ap;
    va_start(ap, fmt);
    plugin_journal_v((int)g, fmt, ap);
    va_end(ap);
}
int ui_setting_get(void* ctx, const char* k, char* out, size_t cap) {
    const int g = (int)((intptr_t)ctx - 1);
    return plugin_reglage_lire(g, k, out, cap);
}
int ui_setting_set(void* ctx, const char* k, const char* v) {
    const int g = (int)((intptr_t)ctx - 1);
    return plugin_reglage_ecrire(g, k, v);
}
const char* ui_i18n(void*, const char* key) {
    if (!key) return nullptr;
    static const struct {
        const char *k, *en, *fr;
    } kTextes[] = {{"back", "Back", "Retour"}, {"ok", "OK", "OK"},         {"cancel", "Cancel", "Annuler"},
                   {"yes", "Yes", "Oui"},       {"no", "No", "Non"},       {"close", "Close", "Fermer"},
                   {"options", "Options", "Options"}, {"mods", "Mods", "Mods"}, {"loading", "Loading…", "Chargement…"}};
    for (auto& t : kTextes)
        if (!strcmp(t.k, key)) return T(t.en, t.fr);
    return nullptr;
}

int ui_page(void* ctx, const SarUiPage* p) {
    const int g = greffon_de(ctx);
    if (g < 0 || !p || !LU(p, SarUiPage, flags)) return 0;
    if (!id_valide(p->id) || !strncmp(p->id, "core:", 5)) {
        journal(g, "ui: page refused: id '%s' (1 to 63 of letters, digits, . _ - : /, not core:)", p->id ? p->id : "(null)");
        return 0;
    }
    if (p->layout != SAR_UI_LAYOUT_CONTENT && p->layout != SAR_UI_LAYOUT_SIDEBAR_CONTENT) {
        journal(g, "ui: page '%s' refused: layout %u", p->id, p->layout);
        return 0;
    }
    PageR r;
    r.id = p->id;
    r.titre = couper(p->title, 127);
    r.disposition = p->layout;
    r.build = p->build;
    r.user = p->user;
    r.drapeaux = p->flags;
    if (LU(p, SarUiPage, title_key) && p->title_key) r.titre_cle = couper(p->title_key, 63);
    if (LU(p, SarUiPage, present)) {
        if (p->present > SAR_UI_PRESENT_POPUP) {
            journal(g, "ui: page '%s' refused: present %u", p->id, p->present);
            return 0;
        }
        r.present = p->present;
    }
    if (LU(p, SarUiPage, icon)) r.icone = icone_de(&p->icon);
    if (LU(p, SarUiPage, subtitle_key)) {
        r.sous = couper(p->subtitle, 255);
        if (p->subtitle_key) r.sous_cle = couper(p->subtitle_key, 63);
    }
    if (LU(p, SarUiPage, start_entry) && p->start_entry) r.depart = couper(p->start_entry, 63);
    std::lock_guard<std::mutex> lk(g_mx);
    auto& pages = g_gr[g].pages;
    if (!pages.count(r.id) && pages.size() >= 32) {
        journal(g, "ui: page '%s' refused: 32 pages at most", p->id);
        return 0;
    }
    pages[r.id] = std::move(r);
    g_change = true;
    return 1;
}

int ui_nav_item(void* ctx, const SarUiNavItem* n) {
    const int g = greffon_de(ctx);
    if (g < 0 || !n || !LU(n, SarUiNavItem, user)) return 0;
    if (!id_valide(n->id) || !n->page) {
        journal(g, "ui: sidebar entry refused: id '%s'", n->id ? n->id : "(null)");
        return 0;
    }
    NavR r;
    r.page = copie(n->page, 63);
    r.id = n->id;
    r.label = couper(n->label, 127);
    r.drapeaux = n->flags;
    r.badge = n->badge;
    r.ordre = n->order;
    r.build = n->build;
    r.user = n->user;
    if (LU(n, SarUiNavItem, label_key) && n->label_key) r.label_cle = couper(n->label_key, 63);
    std::lock_guard<std::mutex> lk(g_mx);
    Greffe& gr = g_gr[g];
    if (!gr.pages.count(r.page)) {
        journal(g, "ui: sidebar entry '%s' refused: no page '%s' (register the page first)", r.id.c_str(), r.page.c_str());
        return 0;
    }
    for (auto& e : gr.navs)
        if (e.page == r.page && e.id == r.id) {
            r.seq = e.seq;
            e = std::move(r);
            g_change = true;
            return 1;
        }
    if (gr.navs.size() >= 48) {
        journal(g, "ui: sidebar entry '%s' refused: 48 at most", r.id.c_str());
        return 0;
    }
    r.seq = ++g_seq;
    gr.navs.push_back(std::move(r));
    g_change = true;
    return 1;
}

int ui_tab(void* ctx, const SarUiTab* t) {
    const int g = greffon_de(ctx);
    if (g < 0 || !t || !LU(t, SarUiTab, user)) return 0;
    const bool cle = LU(t, SarUiTab, title_key) && t->title_key;
    if (!id_valide(t->id) || ((!t->title || !*t->title) && !cle) || (t->where != 0 && t->where != SAR_UI_TAB_OVERLAY)) {
        journal(g, "ui: tab refused: id '%s' (a title and a valid id needed)", t->id ? t->id : "(null)");
        return 0;
    }
    OngletR r;
    r.g = g;
    r.id = t->id;
    r.titre = couper(t->title, 127);
    r.titre_cle = cle ? couper(t->title_key, 63) : "";
    r.page = copie(t->page, 63);
    r.badge = t->badge;
    r.ordre = t->order;
    r.drapeaux = t->flags;
    r.build = t->build;
    r.user = t->user;
    std::lock_guard<std::mutex> lk(g_mx);
    const auto k = std::make_pair(g, r.id);
    int n = 0;
    for (auto& [kk, o] : g_onglets) n += kk.first == g;
    if (!g_onglets.count(k) && n >= 4) {
        journal(g, "ui: tab '%s' refused: 4 tabs at most", r.id.c_str());
        return 0;
    }
    OngletR& o = g_onglets[k];
    r.seq = o.seq ? o.seq : ++g_seq;
    o = std::move(r);
    g_change = true;
    return 1;
}

// L'accueil est celui du launcher (le jeu n'en a pas : il garde l'élément sans le montrer, sar_ui.h)
int ui_home_item(void* ctx, const SarUiHomeItem* h) {
    const int g = greffon_de(ctx);
    if (g < 0 || !h || !LU(h, SarUiHomeItem, user)) return 0;
    AccueilR r;
    r.g = g;
    r.id = copie(h->id, 127);
    r.genre = h->kind;
    r.titre = couper(h->title, 127);
    r.sous = couper(h->subtitle, 255);
    r.icone = icone_de(&h->icon);
    r.badge = h->badge;
    r.ordre = h->order;
    r.drapeaux = h->flags;
    r.ton = h->tone;
    r.page = copie(h->page, 63);
    r.activer = h->activate;
    r.user = h->user;
    if (LU(h, SarUiHomeItem, subtitle_key)) {
        r.titre_cle = copie(h->title_key, 63);
        r.sous_cle = copie(h->subtitle_key, 63);
    }
    if (LU(h, SarUiHomeItem, button)) r.bouton = h->button;
    if (!id_valide(r.id.c_str()) || r.genre < SAR_UI_HOME_DOCK || r.genre > SAR_UI_HOME_SHORTCUT) {
        journal(g, "ui: home item refused: id '%s', kind %u", r.id.c_str(), r.genre);
        return 0;
    }
    if (r.genre == SAR_UI_HOME_SHORTCUT && ((r.titre.empty() && r.titre_cle.empty()) || r.bouton > SAR_UI_BUTTON_X)) {
        journal(g, "ui: shortcut '%s' refused: a title and a button NONE, Y or X needed", r.id.c_str());
        return 0;
    }
    std::lock_guard<std::mutex> lk(g_mx);
    const auto k = std::make_pair(g, r.id);
    int n = 0;
    for (auto& [kk, e] : g_accueil) n += kk.first == g;
    if (!g_accueil.count(k) && n >= 8) {
        journal(g, "ui: home item '%s' refused: 8 at most", r.id.c_str());
        return 0;
    }
    AccueilR& e = g_accueil[k];
    r.seq = e.seq ? e.seq : ++g_seq;
    e = std::move(r);
    g_change = true;
    return 1;
}

int ui_toast(void* ctx, const SarUiToast* t) {
    const int g = greffon_de(ctx);
    if (g < 0 || !t || !LU(t, SarUiToast, user)) return 0;
    if (t->id && !id_valide(t->id)) {
        journal(g, "ui: toast refused: id '%s'", t->id);
        return 0;
    }
    NotifR n;
    n.g = g;
    n.id = t->id ? t->id : "";
    n.titre = couper(t->title, 127);
    n.texte = couper(t->text, 255);
    n.ton = t->tone;
    n.secondes = t->seconds > 0 ? std::min(t->seconds, 600.0f) : 6.0f;
    n.page = t->page ? t->page : "";
    n.activer = t->activate;
    n.user = t->user;
    if (LU(t, SarUiToast, dismissed)) {   // à répondre pendant la partie
        if (t->hold_button > SAR_UI_BUTTON_B || t->dismiss_button > SAR_UI_BUTTON_B) {
            journal(g, "ui: toast '%s' refused: hold_button and dismiss_button are SAR_UI_BUTTON_*", n.id.c_str());
            return 0;
        }
        n.tenir = t->hold_button;
        n.ecarter = t->dismiss_button;
        n.tenir_s = t->hold_seconds > 0 ? std::clamp(t->hold_seconds, 0.3f, 5.0f) : 1.0f;
        n.ecartee = t->dismissed;
    }
    std::lock_guard<std::mutex> lk(g_mx);
    if (!n.id.empty())
        for (auto& e : g_notifs)
            if (e.g == g && e.id == n.id) {   // même id : remplacée sur place, le décompte repart
                n.num = e.num;                // (la même carte : un appui tenu continue)
                e = std::move(n);
                return 1;
            }
    int du_greffon = 0;
    for (auto& e : g_notifs) du_greffon += e.g == g;
    if (du_greffon >= 4)   // une cinquième remplace la plus ancienne
        for (auto it = g_notifs.begin(); it != g_notifs.end(); ++it)
            if (it->g == g) {
                ecarter_sous_verrou(*it);
                g_notifs.erase(it);
                break;
            }
    n.num = ++g_seq;
    g_notifs.push_back(std::move(n));
    return 1;
}

int ui_remove(void* ctx, uint32_t genre, const char* id_) {
    const int g = greffon_de(ctx);
    if (g < 0 || !id_) return 0;
    const std::string ids = copie(id_, 127);
    const char* id = ids.c_str();
    std::lock_guard<std::mutex> lk(g_mx);
    Greffe& gr = g_gr[g];
    int n = 0;
    const bool tout = genre == SAR_UI_ANY;
    if (tout || genre == SAR_UI_PAGE) {
        if (gr.pages.erase(id)) {
            n++;
            const size_t avant = gr.navs.size();
            gr.navs.erase(std::remove_if(gr.navs.begin(), gr.navs.end(), [&](const NavR& e) { return e.page == id; }), gr.navs.end());
            n += (int)(avant - gr.navs.size());
        }
    }
    if (tout || genre == SAR_UI_NAV_ITEM) {
        const char* sl = strchr(id, '/');
        if (sl) {
            const std::string page(id, sl), entree(sl + 1);
            const size_t avant = gr.navs.size();
            gr.navs.erase(std::remove_if(gr.navs.begin(), gr.navs.end(), [&](const NavR& e) { return e.page == page && e.id == entree; }),
                          gr.navs.end());
            n += (int)(avant - gr.navs.size());
        }
    }
    if (tout || genre == SAR_UI_TAB) n += (int)g_onglets.erase({g, id});
    if (tout || genre == SAR_UI_HOME_ITEM) n += (int)g_accueil.erase({g, id});
    if (tout || genre == SAR_UI_WELCOME) n += (int)g_bienvenues.erase({g, id});
    if (tout || genre == SAR_UI_TOAST) {
        const size_t avant = g_notifs.size();
        for (const NotifR& e : g_notifs)
            if (e.g == g && e.id == id) ecarter_sous_verrou(e);
        g_notifs.erase(std::remove_if(g_notifs.begin(), g_notifs.end(), [&](const NotifR& e) { return e.g == g && e.id == id; }),
                       g_notifs.end());
        n += (int)(avant - g_notifs.size());
    }
    if (tout || genre == SAR_UI_ASK) {
        const size_t avant = g_questions.size();
        g_questions.erase(std::remove_if(g_questions.begin(), g_questions.end(), [&](const QuestionR& e) { return e.g == g && e.id == id; }),
                          g_questions.end());
        n += (int)(avant - g_questions.size());
    }
    if (tout || genre == SAR_UI_DOCUMENT) n += (int)gr.documents.erase(id);
    if (n) g_change = true;
    return n;
}

void ui_invalidate(void*) { g_change = true; }

int ui_open(void* ctx, const char* page_) {
    const int g = greffon_de(ctx);
    if (g < 0) return 0;
    const std::string page = copie(page_, 127);
    std::lock_guard<std::mutex> lk(g_mx);
    if (!page.empty() && page.compare(0, 5, "core:") && !g_gr[g].pages.count(page)) {
        journal(g, "ui: open('%s'): no such page of the mod", page.c_str());
        return 0;
    }
    g_ouvertures.push_back({g, page});
    return 1;
}

// ---- textures : menu.h, textures ; chaque greffon ne voit que les siennes
uint32_t ui_texture_create(void* ctx, int w, int h, const uint8_t* rgba, int octets_ligne, int) {
    const int g = greffon_de(ctx);
    if (g < 0) return 0;
    {
        std::lock_guard<std::mutex> lk(g_mx);
        if (g_gr[g].textures.size() >= 128) {
            journal(g, "ui: texture_create refused: 128 textures at most");
            return 0;
        }
    }
    const uint32_t t = uih::texture_creer(w, h, rgba, octets_ligne);
    if (!t) {
        journal(g, "ui: texture_create(%d x %d) refused (1 to 4096 a side, row_bytes at least width x 4, 256 MiB for all)", w, h);
        return 0;
    }
    std::lock_guard<std::mutex> lk(g_mx);
    if (g_gr[g].panne || g_gr[g].ferme) {   // fermé entre-temps
        uih::texture_detruire(t);
        return 0;
    }
    g_gr[g].textures.insert(t);
    return t;
}
bool texture_de(int g, uint32_t t) {
    std::lock_guard<std::mutex> lk(g_mx);
    return g >= 0 && g_gr[g].textures.count(t);
}
int ui_texture_update(void* ctx, uint32_t t, const uint8_t* rgba, int octets_ligne) {
    const int g = greffon_de(ctx);
    if (!texture_de(g, t)) return 0;
    if (!uih::texture_maj(t, rgba, octets_ligne)) return 0;
    g_change = true;
    return 1;
}
void ui_texture_destroy(void* ctx, uint32_t t) {
    const int g = (int)((intptr_t)ctx - 1);
    if (g < 0 || g >= kMax) return;
    {
        std::lock_guard<std::mutex> lk(g_mx);
        if (!g_gr[g].textures.erase(t)) return;
    }
    uih::texture_detruire(t);
}
// toutes les textures du greffon g (sa fermeture, sa panne)
void detruire_textures(int g) {
    std::set<uint32_t> v;
    {
        std::lock_guard<std::mutex> lk(g_mx);
        v.swap(g_gr[g].textures);
    }
    for (uint32_t t : v) uih::texture_detruire(t);
}

void ui_on_fault(void* ctx, void (*cb)(void*), void* user) {
    const int g = greffon_de(ctx);
    if (g < 0) return;
    std::lock_guard<std::mutex> lk(g_mx);
    g_gr[g].en_faute = cb;
    g_gr[g].faute_user = user;
}
void ui_on_close(void* ctx, void (*cb)(void*), void* user) {
    const int g = greffon_de(ctx);
    if (g < 0) return;
    std::lock_guard<std::mutex> lk(g_mx);
    g_gr[g].a_la_fermeture = cb;
    g_gr[g].fermeture_user = user;
}

int ui_data_dir(void* ctx, char* out, size_t cap) {
    const int g = greffon_de(ctx);
    if (out && cap) *out = 0;
    if (g < 0 || !out) return 0;
    const std::string d = plugin_dossier_donnees(g);
    if (d.empty() || d.size() + 1 > cap) return 0;
    memcpy(out, d.c_str(), d.size() + 1);
    return 1;
}
int ui_open_url(void* ctx, const char* url) {
    const int g = greffon_de(ctx);
    if (g < 0 || !url || (strncmp(url, "http://", 7) && strncmp(url, "https://", 8))) return 0;
    if (uih::ouvrir_url(url)) return 1;
    journal(g, "ui: open_url: the system could not open %s", url);
    uih::avis(url, 12);   // à lire ou recopier
    return 0;
}
int ui_clipboard_set(void* ctx, const char* t) {
    if (greffon_de(ctx) < 0 || !t) return 0;
    return uih::presse_papiers(couper(t, 4095)) ? 1 : 0;
}
int ui_ask(void* ctx, const SarUiAsk* a) {
    const int g = greffon_de(ctx);
    if (g < 0 || !a || !LU(a, SarUiAsk, user) || !id_valide(a->id) || a->n_answers < 1 || a->n_answers > 4 || !a->answers) return 0;
    QuestionR q;
    q.g = g;
    q.id = a->id;
    q.titre = couper(a->title, 127);
    q.texte = ch(a->text);
    for (uint32_t i = 0; i < a->n_answers; i++) q.reponses.push_back(couper(a->answers[i], 127));
    q.style = a->style;
    q.repondre = a->answer;
    q.user = a->user;
    if (LU(a, SarUiAsk, flags)) q.maintenant = (a->flags & SAR_UI_ASK_SHOW_NOW) != 0;
    std::lock_guard<std::mutex> lk(g_mx);
    for (auto& e : g_questions)
        if (e.g == g && e.id == q.id) {
            e = std::move(q);
            return 1;
        }
    int n = 0;
    for (auto& e : g_questions) n += e.g == g;
    if (n >= 2) {
        journal(g, "ui: ask '%s' refused: 2 questions waiting at most", a->id);
        return 0;
    }
    g_questions.push_back(std::move(q));
    return 1;
}
// Une étape de bienvenue : le launcher ouvre sa page tant qu'elle n'est pas DONE (le jeu la garde sans la montrer)
int ui_welcome(void* ctx, const SarUiWelcome* w) {
    const int g = greffon_de(ctx);
    if (g < 0 || !w || !LU(w, SarUiWelcome, order)) return 0;
    BienvenueR r;
    r.g = g;
    r.id = copie(w->id, 127);
    r.page = copie(w->page, 127);
    r.drapeaux = w->flags;
    r.ordre = w->order;
    if (!id_valide(r.id.c_str()) || !id_valide(r.page.c_str())) {
        journal(g, "ui: welcome step refused: id '%s', page '%s'", r.id.c_str(), r.page.c_str());
        return 0;
    }
    std::lock_guard<std::mutex> lk(g_mx);
    const auto k = std::make_pair(g, r.id);
    int n = 0;
    for (auto& [kk, e] : g_bienvenues) n += kk.first == g;
    if (!g_bienvenues.count(k) && n >= 2) {
        journal(g, "ui: welcome step '%s' refused: 2 at most", r.id.c_str());
        return 0;
    }
    BienvenueR& e = g_bienvenues[k];
    r.seq = e.seq ? e.seq : ++g_seq;
    e = std::move(r);
    g_change = true;
    return 1;
}
int ui_document_set(void* ctx, const char* id_, const char* t, size_t len) {
    const int g = greffon_de(ctx);
    if (g < 0 || !id_valide(id_)) return 0;
    const std::string id = id_;
    std::string d;
    if (t) {   // copié avant le verrou
        d.assign(t, std::min(len, (size_t)256 * 1024));
        if (len > d.size())
            while (!d.empty() && ((unsigned char)d.back() & 0xC0) == 0x80) d.pop_back();
    }
    std::lock_guard<std::mutex> lk(g_mx);
    Greffe& gr = g_gr[g];
    if (!t) {
        gr.documents.erase(id);
        return 1;
    }
    if (!gr.documents.count(id) && gr.documents.size() >= 4) {
        journal(g, "ui: document '%s' refused: 4 at most", id.c_str());
        return 0;
    }
    gr.documents[id] = std::move(d);
    g_change = true;
    return 1;
}

// ======================================================================== 2. catalogues
// un objet JSON plat de chaînes (sar_ui.h, « Languages ») ; faux : fichier ignoré en entier (ligne dans *ligne)
bool lire_json(const std::string& s, std::map<std::string, std::string>* out, int* ligne, int* rejetes) {
    size_t i = 0;
    if (s.compare(0, 3, "\xEF\xBB\xBF") == 0) i = 3;
    auto lig = [&](size_t p) { return 1 + (int)std::count(s.begin(), s.begin() + (long)std::min(p, s.size()), '\n'); };
    auto blancs = [&] {
        while (i < s.size() && strchr(" \t\r\n", s[i])) i++;
    };
    auto chaine = [&](std::string* r) {
        if (i >= s.size() || s[i] != '"') return false;
        i++;
        while (i < s.size() && s[i] != '"') {
            unsigned char c = (unsigned char)s[i++];
            if (c < 0x20) return false;
            if (c != '\\') {
                r->push_back((char)c);
                continue;
            }
            if (i >= s.size()) return false;
            const char e = s[i++];
            switch (e) {
            case '"': r->push_back('"'); break;
            case '\\': r->push_back('\\'); break;
            case '/': r->push_back('/'); break;
            case 'b': r->push_back('\b'); break;
            case 'f': r->push_back('\f'); break;
            case 'n': r->push_back('\n'); break;
            case 'r': r->push_back('\r'); break;
            case 't': r->push_back('\t'); break;
            case 'u': {
                auto hex4 = [&](uint32_t* v) {
                    if (i + 4 > s.size()) return false;
                    *v = 0;
                    for (int k = 0; k < 4; k++) {
                        const char h = s[i++];
                        *v = *v * 16 + (h >= '0' && h <= '9' ? h - '0' : h >= 'a' && h <= 'f' ? h - 'a' + 10 : h >= 'A' && h <= 'F' ? h - 'A' + 10 : 99);
                        if (*v > 0xFFFF) return false;
                    }
                    return true;
                };
                uint32_t cp;
                if (!hex4(&cp)) return false;
                if (cp >= 0xD800 && cp < 0xDC00) {   // paire de substitution
                    uint32_t bas;
                    if (i + 2 > s.size() || s[i] != '\\' || s[i + 1] != 'u') return false;
                    i += 2;
                    if (!hex4(&bas) || bas < 0xDC00 || bas >= 0xE000) return false;
                    cp = 0x10000 + ((cp - 0xD800) << 10) + (bas - 0xDC00);
                }
                if (cp < 0x80) r->push_back((char)cp);
                else if (cp < 0x800) r->push_back((char)(0xC0 | cp >> 6)), r->push_back((char)(0x80 | (cp & 63)));
                else if (cp < 0x10000)
                    r->push_back((char)(0xE0 | cp >> 12)), r->push_back((char)(0x80 | ((cp >> 6) & 63))), r->push_back((char)(0x80 | (cp & 63)));
                else
                    r->push_back((char)(0xF0 | cp >> 18)), r->push_back((char)(0x80 | ((cp >> 12) & 63))),
                        r->push_back((char)(0x80 | ((cp >> 6) & 63))), r->push_back((char)(0x80 | (cp & 63)));
                break;
            }
            default: return false;
            }
        }
        if (i >= s.size()) return false;
        i++;
        return true;
    };
    blancs();
    if (i >= s.size() || s[i] != '{') return *ligne = lig(i), false;
    i++;
    blancs();
    if (i < s.size() && s[i] == '}') return true;
    while (true) {
        blancs();
        std::string k, v;
        if (!chaine(&k)) return *ligne = lig(i), false;
        blancs();
        if (i >= s.size() || s[i] != ':') return *ligne = lig(i), false;
        i++;
        blancs();
        if (!chaine(&v)) return *ligne = lig(i), false;
        if (id_valide(k.c_str()) && v.size() <= 4095 && out->size() < 8192) (*out)[k] = std::move(v);
        else (*rejetes)++;
        blancs();
        if (i < s.size() && s[i] == ',') {
            i++;
            continue;
        }
        if (i < s.size() && s[i] == '}') return true;
        return *ligne = lig(i), false;
    }
}

// le catalogue d'une langue, lu la première fois (sous g_cat_mx)
Catalogue& catalogue(int g, const std::string& lang) {
    Greffe& gr = g_gr[g];
    Catalogue& c = gr.catalogues[lang];
    if (c.lu) return c;
    c.lu = true;
    const std::string f = gr.dossier + "/i18n/" + lang + ".json";
    FILE* fp = fopen(f.c_str(), "rb");
    if (!fp) return c;
    std::string s;
    char b[16384];
    size_t n;
    while ((n = fread(b, 1, sizeof b, fp)) > 0 && s.size() <= 1024 * 1024) s.append(b, n);
    fclose(fp);
    if (s.size() > 1024 * 1024) {
        journal(g, "ui: %s ignored: over 1 MiB", f.c_str());
        return c;
    }
    int ligne = 0, rejetes = 0;
    std::map<std::string, std::string> t;
    if (!lire_json(s, &t, &ligne, &rejetes)) {
        journal(g, "ui: %s ignored: not a flat JSON object of strings (line %d)", f.c_str(), ligne);
        return c;
    }
    size_t taille = 0;
    for (auto& [k, v] : t) taille += k.size() + v.size();
    if (gr.octets_catalogues + taille > 4 * 1024 * 1024) {
        journal(g, "ui: %s ignored: the mod's catalogues would pass 4 MiB", f.c_str());
        return c;
    }
    gr.octets_catalogues += taille;
    c.textes = std::move(t);
    if (rejetes) journal(g, "ui: %s: %d entr%s left out (key or text not allowed)", f.c_str(), rejetes, rejetes > 1 ? "ies" : "y");
    return c;
}
// langues à essayer : celle du menu (forme des catalogues), sa base, puis en
std::vector<std::string> langues() {
    std::string l = uih::langue();
    if (l == "en-US" || l == "en-GB") l = "en";
    std::vector<std::string> v{l};
    const size_t tiret = l.find('-');
    if (tiret != std::string::npos) v.push_back(l.substr(0, tiret));
    if (std::find(v.begin(), v.end(), "en") == v.end()) v.push_back("en");
    return v;
}
const char* texte_de(int g, const char* cle, const char* repli) {
    if (g < 0 || !id_valide(cle)) return repli;
    std::lock_guard<std::mutex> lk(g_cat_mx);
    for (const std::string& l : langues()) {
        Catalogue& c = catalogue(g, l);
        auto it = c.textes.find(cle);
        if (it != c.textes.end() && !it->second.empty()) return it->second.c_str();
    }
    return repli;
}
std::string remplacer(const char* t, const char* const* noms, const char* const* valeurs, int n) {
    std::string r;
    if (!t) return r;
    n = std::clamp(n, 0, 16);
    for (const char* p = t; *p;) {
        if (*p == '{') {
            const char* f = strchr(p, '}');
            bool fait = false;
            if (f && noms)
                for (int k = 0; k < n && !fait; k++)
                    if (noms[k] && (size_t)(f - p - 1) == strlen(noms[k]) && !strncmp(p + 1, noms[k], f - p - 1)) {
                        if (valeurs && valeurs[k]) r += valeurs[k];
                        p = f + 1;
                        fait = true;
                    }
            if (fait) continue;
        }
        r.push_back(*p++);
    }
    return r;
}
const char* ui_text(void* ctx, const char* key, const char* fallback) { return texte_de(greffon_de(ctx), key, fallback); }
size_t ui_format(void* ctx, const char* key, const char* fallback, const char* const* names, const char* const* values, int n,
                 char* out, size_t cap) {
    const char* t = texte_de(greffon_de(ctx), key, fallback);
    if (!out || !cap) return 0;
    const std::string r = couper(remplacer(t, names, values, n).c_str(), cap - 1);
    memcpy(out, r.c_str(), r.size() + 1);
    return r.size();
}
// titre d'après une clé de catalogue, sinon le texte donné
std::string titre_de(int g, const std::string& titre, const std::string& cle) {
    if (!cle.empty()) {
        const char* t = texte_de(g, cle.c_str(), nullptr);
        if (t) return t;
    }
    return titre;
}

int ui_popup(void* ctx, const char* page_) {
    const int g = greffon_de(ctx);
    if (g < 0) return 0;
    const std::string page = copie(page_, 127);
    std::lock_guard<std::mutex> lk(g_mx);
    if (!page.empty() && !g_gr[g].pages.count(page)) {
        journal(g, "ui: popup('%s'): no such page of the mod", page.c_str());
        return 0;
    }
    g_surgissantes.push_back({g, page});
    return 1;
}

// open_entry : l'entrée de la barre latérale à choisir quand la page (greffon, page) se construit (sous g_mx)
std::map<std::pair<int, std::string>, std::string> g_entrees_voulues;

int ui_open_entry(void* ctx, const char* page_, const char* entree_) {
    const int g = greffon_de(ctx);
    if (g < 0) return 0;
    const std::string page = copie(page_, 127), entree = copie(entree_, 127);
    std::lock_guard<std::mutex> lk(g_mx);
    auto it = g_gr[g].pages.find(page);
    if (it == g_gr[g].pages.end() || it->second.disposition != SAR_UI_LAYOUT_SIDEBAR_CONTENT) {
        journal(g, "ui: open_entry('%s', '%s'): no such SIDEBAR_CONTENT page of the mod", page.c_str(), entree.c_str());
        return 0;
    }
    bool trouvee = false;
    for (const NavR& n : g_gr[g].navs)
        if (n.page == page && n.id == entree && !(n.drapeaux & SAR_UI_HIDDEN)) trouvee = true;
    if (!trouvee) {
        journal(g, "ui: open_entry('%s', '%s'): no such shown entry of the page", page.c_str(), entree.c_str());
        return 0;
    }
    g_entrees_voulues[{g, page}] = entree;
    g_ouvertures.push_back({g, page});
    return 1;
}

void remplir_table(int g) {
    Greffe& gr = g_gr[g];
    SarUiApi& a = gr.api;
    a = SarUiApi{};
    a.size = sizeof(SarUiApi);
    a.version = SAR_UI_VERSION;
    a.host = uih::hote();
    a.ctx = (void*)(intptr_t)(g + 1);
    gr.mod = plugin_mod(g);
    gr.dossier = plugin_dossier(g);
    gr.port = plugin_version_port();
    gr.langue = langues()[0];
    a.port_version = gr.port.c_str();
    a.mod_dir = gr.dossier.c_str();
    a.mod_name = gr.mod.c_str();
    a.language = gr.langue.c_str();
    gr.profil = uih::profil();
    a.profile_name = gr.profil.c_str();
    a.log = ui_log;
    a.setting_get = ui_setting_get;
    a.setting_set = ui_setting_set;
    a.i18n = ui_i18n;
    a.page = ui_page;
    a.nav_item = ui_nav_item;
    a.tab = ui_tab;
    a.home_item = ui_home_item;
    a.toast = ui_toast;
    a.remove = ui_remove;
    a.invalidate = ui_invalidate;
    a.open = ui_open;
    a.texture_create = ui_texture_create;
    a.texture_update = ui_texture_update;
    a.texture_destroy = ui_texture_destroy;
    a.on_fault = ui_on_fault;
    a.on_close = ui_on_close;
    a.data_dir = ui_data_dir;
    a.open_url = ui_open_url;
    a.clipboard_set = ui_clipboard_set;
    a.ask = ui_ask;
    a.welcome = ui_welcome;
    a.document_set = ui_document_set;
    a.text = ui_text;
    a.format = ui_format;
    a.popup = ui_popup;
    a.open_entry = ui_open_entry;
}

// ======================================================================== rappels sous garde
// Chaque rappel d'un greffon (build, dessin d'une toile, activate, answer, on_fault, on_close) passe par sous_garde
// (garde.h). Une faute l'arrête là, retire tout ce que le greffon a inscrit, refuse ce qu'il inscrit ensuite jusqu'au
// prochain lancement, le dit une fois au joueur et appelle son on_fault (sar_ui.h, « Faults »).
std::vector<int> g_pannes;   // greffons tombés en panne : leurs surfaces sont retirées par traiter_demandes

void effacer_inscriptions(int g) {   // sous g_mx
    Greffe& gr = g_gr[g];
    gr.pages.clear();
    gr.navs.clear();
    gr.documents.clear();
    for (auto it = g_onglets.begin(); it != g_onglets.end();)
        if (it->first.first == g) it = g_onglets.erase(it);
        else ++it;
    for (auto it = g_accueil.begin(); it != g_accueil.end();)
        if (it->first.first == g) it = g_accueil.erase(it);
        else ++it;
    for (auto it = g_bienvenues.begin(); it != g_bienvenues.end();)
        if (it->first.first == g) it = g_bienvenues.erase(it);
        else ++it;
    g_notifs.erase(std::remove_if(g_notifs.begin(), g_notifs.end(), [g](const NotifR& n) { return n.g == g; }), g_notifs.end());
    g_questions.erase(std::remove_if(g_questions.begin(), g_questions.end(), [g](const QuestionR& q) { return q.g == g; }), g_questions.end());
    g_ouvertures.erase(std::remove_if(g_ouvertures.begin(), g_ouvertures.end(), [g](const auto& o) { return o.first == g; }), g_ouvertures.end());
    g_surgissantes.erase(std::remove_if(g_surgissantes.begin(), g_surgissantes.end(), [g](const auto& o) { return o.first == g; }),
                         g_surgissantes.end());
    for (auto it = g_entrees_voulues.begin(); it != g_entrees_voulues.end();)
        if (it->first.first == g) it = g_entrees_voulues.erase(it);
        else ++it;
}

void en_panne(int g, const char* quoi, const FauteGardee& f) {
    void (*cb)(void*) = nullptr;
    void* user = nullptr;
    std::string mod;
    {
        std::lock_guard<std::mutex> lk(g_mx);
        Greffe& gr = g_gr[g];
        if (gr.panne) return;
        gr.panne = true;
        cb = gr.en_faute, user = gr.faute_user;
        gr.en_faute = nullptr;
        effacer_inscriptions(g);
        g_pannes.push_back(g);
        g_change = true;
        mod = gr.mod;
    }
    detruire_textures(g);
    journal(g, "ui: %s at %s in its %s callback: the mod's UI is removed until the next start", nom_faute(f.code),
            lieu_hote(f.adresse).c_str(), quoi);
    uih::avis(mod + T(": its menu stopped after an error (see ", " : son menu s'est arrêté après une erreur (voir ") + uih::journal_nom() + ")", 10);
    if (cb) {
        struct A {
            void (*cb)(void*);
            void* user;
        } a{cb, user};
        FauteGardee f2;
        if (!garde_executer([](void* p) { ((A*)p)->cb(((A*)p)->user); }, &a, &f2))
            journal(g, "ui: %s at %s in its on_fault callback too", nom_faute(f2.code), lieu_hote(f2.adresse).c_str());
    }
}


// ======================================================================== 3. constructeur

struct Cons {
    SarUiBuilder b;   // en tête : le greffon nous rend ce pointeur
    int g = -1;
    Etat* e = nullptr;
    std::vector<Desc>* out = nullptr;
    bool inerte = false;
    std::deque<std::string> textes;   // résultats de trf, valides jusqu'à la fin du build
    size_t octets = 0;
    bool trop = false;
    bool question = false;
    int toiles = 0;   // canvas du build (8 au plus)
    std::string langue, profil;
};
Cons* cons(const SarUiBuilder* b) { return (Cons*)(void*)b; }
float g_echelle = 1;   // unités de sar_ui.h → pixels au dernier dessin (SarUiBuilder.scale)

Desc* ajouter(const SarUiBuilder* b, Genre g, const char* id = nullptr) {
    Cons* c = cons(b);
    if (c->out->size() >= 512) {
        if (!c->trop) journal(c->g, "ui: a build gave over 512 descriptors: the rest is left out");
        c->trop = true;
        return nullptr;
    }
    c->out->push_back(Desc{});
    Desc& d = c->out->back();
    d.g = g;
    d.inerte = c->inerte;
    if (id) d.id = couper(id, 63);
    return &d;
}
std::string tx(const SarUiBuilder* b, const char* t) {
    Cons* c = cons(b);
    std::string r = ch(t);
    if (c->octets + r.size() > 64 * 1024) r.clear();
    c->octets += r.size();
    return r;
}
bool changement(const SarUiBuilder* b, const char* id, Valeur* v) {
    Etat* e = cons(b)->e;
    if (!id) return false;
    auto it = e->changes.find(id);
    if (it == e->changes.end()) return false;
    *v = it->second;
    e->changes.erase(it);
    return true;
}
bool active(const SarUiBuilder* b, const char* id) {
    return id && cons(b)->e->actives.erase(id) > 0;
}

void b_section(const SarUiBuilder* b, const char* t) {
    if (Desc* d = ajouter(b, D_SECTION)) d->label = tx(b, t);
}
void b_heading(const SarUiBuilder* b, const char* t) {
    if (Desc* d = ajouter(b, D_TITRE)) d->label = tx(b, t);
}
void b_text(const SarUiBuilder* b, uint32_t ton, const char* t) {
    if (Desc* d = ajouter(b, D_TEXTE)) d->label = tx(b, t), d->ton = ton;
}
void b_busy(const SarUiBuilder* b, const char* t) {
    if (Desc* d = ajouter(b, D_OCCUPE)) d->label = tx(b, t);
}
void b_spacer(const SarUiBuilder* b, float h) {
    if (Desc* d = ajouter(b, D_ESPACE)) d->hauteur = std::clamp(h, 0.0f, 2000.0f);
}
void b_image(const SarUiBuilder* b, uint32_t texture, float w, float h) {
    if (Desc* d = ajouter(b, D_IMAGE)) d->hauteur = std::clamp(h, 0.0f, 2000.0f), d->part = std::clamp(w, 0.0f, 4000.0f), d->texture = texture;
}
void b_disabled(const SarUiBuilder* b, int on) { cons(b)->inerte = on != 0; }

int b_row_toggle(const SarUiBuilder* b, const char* id, const char* label, const char* aide, int* on) {
    Valeur v;
    int r = 0;
    if (on && changement(b, id, &v)) *on = v.i, r = 1;
    if (Desc* d = ajouter(b, D_BASCULE, id)) {
        d->label = tx(b, label);
        d->aide = tx(b, aide);
        d->courant = on && *on ? 1 : 0;
    }
    return r;
}
int b_row_choice(const SarUiBuilder* b, const char* id, const char* label, const char* aide, const char* const* noms, int n,
                 int* courant) {
    Valeur v;
    int r = 0;
    n = std::clamp(n, 0, 64);
    if (courant && changement(b, id, &v) && v.i >= 0 && v.i < n) *courant = v.i, r = 1;
    if (Desc* d = ajouter(b, D_CHOIX, id)) {
        d->label = tx(b, label);
        d->aide = tx(b, aide);
        for (int k = 0; k < n && noms; k++) d->noms.push_back(couper(noms[k], 127));
        d->courant = courant ? *courant : -1;
        d->valeur = d->courant >= 0 && d->courant < n ? d->noms[d->courant] : "";
    }
    return r;
}
std::string formater(const std::string& fmt, double v) {
    char t[64];
    const std::string f = fmt.empty() ? "%g" : fmt;
    // une seule conversion de double attendue ; un format qui en demande autre chose est remplacé
    int conv = 0;
    bool ok = true;
    for (size_t i = 0; i < f.size(); i++)
        if (f[i] == '%') {
            if (i + 1 < f.size() && f[i + 1] == '%') {
                i++;
                continue;
            }
            size_t j = i + 1;
            while (j < f.size() && strchr("0123456789.+- #", f[j])) j++;
            if (j >= f.size() || !strchr("fFeEgG", f[j])) ok = false;
            conv++;
            i = j;
        }
    snprintf(t, sizeof t, ok && conv == 1 ? f.c_str() : "%g", v);
    return t;
}
int b_row_range(const SarUiBuilder* b, const char* id, const char* label, const char* aide, double lo, double hi, double pas,
                const char* fmt, double* valeur) {
    Valeur v;
    int r = 0;
    if (valeur && changement(b, id, &v)) *valeur = v.d, r = 1;
    if (Desc* d = ajouter(b, D_PLAGE, id)) {
        d->label = tx(b, label);
        d->aide = tx(b, aide);
        d->lo = std::min(lo, hi);
        d->hi = std::max(lo, hi);
        d->pas = pas > 0 ? pas : (d->hi - d->lo) / 20;
        d->v = valeur ? std::clamp(*valeur, d->lo, d->hi) : d->lo;
        d->fmt = fmt ? couper(fmt, 31) : "";
        d->valeur = formater(d->fmt, d->v);
        d->part = d->hi > d->lo ? (float)((d->v - d->lo) / (d->hi - d->lo)) : 0;
    }
    return r;
}
int saisie_commune(const SarUiBuilder* b, const char* id, const char* label, const char* indice, char* buf, int cap,
                   uint32_t drapeaux, int min_car, int max_car, const char* regle) {
    Valeur v;
    int r = 0;
    cap = std::clamp(cap, 0, 256);
    if (buf && cap > 0 && changement(b, id, &v)) {
        const std::string s = couper(v.s.c_str(), (size_t)cap - 1);
        memcpy(buf, s.c_str(), s.size() + 1);
        r = 1;
    }
    if (Desc* d = ajouter(b, D_SAISIE, id)) {
        d->label = tx(b, label);
        d->sous = tx(b, indice);
        d->valeur = buf && cap > 0 ? couper(buf, (size_t)cap - 1) : "";
        d->drapeaux = drapeaux;
        d->courant = max_car > 0 ? std::min(max_car, cap - 1) : cap - 1;   // caractères au plus
        d->badge = min_car;
        d->aide = tx(b, regle);
    }
    return r;
}
int b_row_text(const SarUiBuilder* b, const char* id, const char* label, const char* indice, char* buf, int cap, uint32_t drapeaux) {
    return saisie_commune(b, id, label, indice, buf, cap, drapeaux, 0, 0, nullptr);
}
int b_row_text2(const SarUiBuilder* b, const char* id, const char* label, const char* indice, char* buf, int cap,
                const SarUiTextRule* regle) {
    if (!regle || !LU(regle, SarUiTextRule, rule)) return saisie_commune(b, id, label, indice, buf, cap, 0, 0, 0, nullptr);
    return saisie_commune(b, id, label, indice, buf, cap, regle->flags, regle->min_chars, regle->max_chars, regle->rule);
}
int b_row_action(const SarUiBuilder* b, const char* id, const char* label, const char* valeur, const char* aide) {
    const int r = active(b, id);
    if (Desc* d = ajouter(b, D_ACTION, id)) d->label = tx(b, label), d->valeur = tx(b, valeur), d->aide = tx(b, aide);
    return r;
}
int b_button(const SarUiBuilder* b, const char* id, const char* label, uint32_t style) {
    const int r = active(b, id);
    if (Desc* d = ajouter(b, D_BOUTON, id)) d->label = tx(b, label), d->style = style;
    return r;
}
int b_card(const SarUiBuilder* b, const char* id, const char* titre, const char* texte, const SarUiIcon* icone, uint32_t ton) {
    const int r = active(b, id);
    if (Desc* d = ajouter(b, D_CARTE, id)) d->label = tx(b, titre), d->sous = tx(b, texte), d->ton = ton, d->icone = icone_de(icone);
    return r;
}
void b_list_begin(const SarUiBuilder* b, const char* id, const char* vide) {
    // la liste vide montre son texte : mis en attente, retiré au premier élément
    if (Desc* d = ajouter(b, D_LISTE_VIDE, id)) d->label = tx(b, vide);
}
int element(const SarUiBuilder* b, const char* id, const char* titre, const char* detail, const char* sous, const SarUiIcon* icone,
            int32_t badge, uint32_t ton, uint32_t drapeaux, const char* const* actions, int n) {
    Cons* c = cons(b);
    if (!c->out->empty() && c->out->back().g == D_LISTE_VIDE) c->out->pop_back();
    int r = 0;
    if (id) {
        auto it = c->e->elements.find(id);
        if (it != c->e->elements.end()) r = it->second, c->e->elements.erase(it);
    }
    if (Desc* d = ajouter(b, D_ELEMENT, id)) {
        d->label = tx(b, titre);
        d->detail = tx(b, detail);
        d->sous = tx(b, sous);
        d->badge = badge;
        d->ton = ton;
        d->drapeaux = drapeaux;
        d->icone = icone_de(icone);
        if (drapeaux & SAR_UI_DISABLED) d->inerte = true;
        for (int k = 0; k < std::clamp(n, 0, 4) && actions; k++) d->noms.push_back(couper(actions[k], 63));
    }
    return r;
}
int b_list_item(const SarUiBuilder* b, const char* id, const char* titre, const char* detail, const SarUiIcon* icone, int32_t badge,
                const char* const* actions, int n) {
    return element(b, id, titre, detail, nullptr, icone, badge, 0, 0, actions, n);
}
int b_list_item2(const SarUiBuilder* b, const SarUiListItem* it) {
    if (!it || !LU(it, SarUiListItem, n_actions)) return 0;
    return element(b, it->id, it->title, it->detail, it->subtitle, &it->icon, it->badge, it->tone, it->flags, it->actions, it->n_actions);
}
void b_list_end(const SarUiBuilder*) {}
void b_canvas(const SarUiBuilder* b, const char* id, float w, float h, SarUiDrawFn dessin, void* user) {
    Cons* c = cons(b);
    if (c->toiles >= 8) {
        if (c->toiles++ == 8) journal(c->g, "ui: a build gave over 8 canvases: the rest is left empty");
        dessin = nullptr;
    } else {
        c->toiles++;
    }
    if (Desc* d = ajouter(b, D_TOILE, id)) {
        d->hauteur = std::clamp(h, 0.0f, 2000.0f);
        d->part = std::clamp(w, 0.0f, 4000.0f);
        d->dessin = dessin;
        d->dessin_user = user;
    }
}
int b_was_activated(const SarUiBuilder* b, const char* id) { return active(b, id); }
void b_progress(const SarUiBuilder* b, const char* label, float part, const char* texte, uint32_t ton) {
    if (Desc* d = ajouter(b, D_PROGRES)) {
        d->label = tx(b, label);
        d->valeur = tx(b, texte);
        d->part = part == part ? part : -1;   // NaN : la roue
        d->ton = ton;
        // NULL : le pour cent du runtime ; "" : aucun texte (la barre seule)
        if (!texte && d->part >= 0) d->valeur = std::to_string((int)std::lround(std::clamp(d->part, 0.0f, 1.0f) * 100)) + " %";
    }
}
int b_ask(const SarUiBuilder* b, const char* id, const char* titre, const char* texte, const char* const* reponses, int n,
          uint32_t style) {
    Cons* c = cons(b);
    if (!id || n < 1 || n > 4 || !reponses) return 0;
    auto it = c->e->reponses.find(id);
    if (it != c->e->reponses.end()) {
        const int r = it->second;
        c->e->reponses.erase(it);
        return r;
    }
    if (c->question) return 0;   // une seule par build : la première
    c->question = true;
    Etat& e = *c->e;
    if (!e.question || e.q_id != id) e.q_choix = n;   // le focus commence sur Annuler
    e.question = true;
    e.q_id = couper(id, 63);
    e.q_titre = tx(b, titre);
    e.q_texte = tx(b, texte);
    e.q_reponses.clear();
    for (int k = 0; k < n; k++) e.q_reponses.push_back(couper(reponses[k], 127));
    e.q_style = style;
    return 0;
}
void b_document(const SarUiBuilder* b, const char* doc) {
    if (Desc* d = ajouter(b, D_DOCUMENT, doc)) d->id = doc ? couper(doc, 63) : "";
}
const char* b_tr(const SarUiBuilder* b, const char* cle, const char* repli) { return texte_de(cons(b)->g, cle, repli); }
const char* b_trf(const SarUiBuilder* b, const char* cle, const char* repli, const char* const* noms, const char* const* valeurs, int n) {
    Cons* c = cons(b);
    c->textes.push_back(couper(remplacer(texte_de(c->g, cle, repli), noms, valeurs, n).c_str(), 1023));
    return c->textes.back().c_str();
}
// colonnes : l'hôte les met côte à côte (à partir de 900 unités de large) ou l'une sous l'autre ; le fond compte parmi
// les 8 toiles d'un build. Quatre au plus par groupe : la suite d'une cinquième reste dans la quatrième (sar_ui.h)
void b_column(const SarUiBuilder* b, const SarUiColumn* col) {
    SarUiColumn defaut{};
    defaut.size = sizeof defaut;
    if (!col) col = &defaut;
    if (!LU(col, SarUiColumn, weight)) return;
    Cons* c = cons(b);
    int groupe = 0;
    for (size_t i = c->out->size(); i-- > 0 && (*c->out)[i].g != D_FIN_COLONNES;) groupe += (*c->out)[i].g == D_COLONNE;
    if (groupe >= 4) return;
    SarUiDrawFn fond = LU(col, SarUiColumn, background) ? col->background : nullptr;
    if (fond) {
        if (c->toiles >= 8) {
            if (c->toiles++ == 8) journal(c->g, "ui: a build gave over 8 canvases: the rest is left empty");
            fond = nullptr;
        } else {
            c->toiles++;
        }
    }
    const std::string id = "#colonne" + std::to_string(c->out->size());   // la toile du fond : son horloge (dt)
    if (Desc* d = ajouter(b, D_COLONNE, id.c_str())) {
        d->part = col->weight > 0 && col->weight == col->weight ? std::min(col->weight, 100.0f) : 1.0f;
        d->style = LU(col, SarUiColumn, align) && col->align == SAR_UI_ALIGN_CENTER ? SAR_UI_ALIGN_CENTER : SAR_UI_ALIGN_START;
        d->hauteur = LU(col, SarUiColumn, inset) && col->inset == col->inset ? std::clamp(col->inset, 0.0f, 120.0f) : 0.0f;
        d->dessin = fond;
        d->dessin_user = LU(col, SarUiColumn, user) ? col->user : nullptr;
        d->drapeaux = LU(col, SarUiColumn, flags) ? col->flags : 0;
    }
}
void b_columns_end(const SarUiBuilder* b) { ajouter(b, D_FIN_COLONNES); }

// un build du greffon g : fn(b, user) → descripteurs (sans g_mx : le greffon peut inscrire pendant son build)
void construire(int g, SarUiBuildFn fn, void* user, Etat& e, std::vector<Desc>& out) {
    if (!fn) return;
    Cons c;
    SarUiBuilder& b = c.b;
    b.size = sizeof(SarUiBuilder);
    b.host = uih::hote();
    b.scale = g_echelle;
    b.opened = e.premier ? 1 : 0;
    c.langue = langues()[0];
    b.language = c.langue.c_str();
    c.profil = uih::profil();
    b.profile_name = c.profil.c_str();
    b.section = b_section;
    b.text = b_text;
    b.busy = b_busy;
    b.spacer = b_spacer;
    b.image = b_image;
    b.disabled = b_disabled;
    b.row_toggle = b_row_toggle;
    b.row_choice = b_row_choice;
    b.row_range = b_row_range;
    b.row_text = b_row_text;
    b.row_action = b_row_action;
    b.button = b_button;
    b.card = b_card;
    b.list_begin = b_list_begin;
    b.list_item = b_list_item;
    b.list_end = b_list_end;
    b.canvas = b_canvas;
    b.was_activated = b_was_activated;
    b.list_item2 = b_list_item2;
    b.row_text2 = b_row_text2;
    b.progress = b_progress;
    b.ask = b_ask;
    b.document = b_document;
    b.tr = b_tr;
    b.trf = b_trf;
    b.column = b_column;
    b.columns_end = b_columns_end;
    b.heading = b_heading;
    c.g = g;
    c.e = &e;
    c.out = &out;
    if (!sous_garde(g, "build", [&] { fn(&b, user); })) {   // rien d'un build à moitié fait n'est montré
        out.clear();
        e.question = false;
    }
}

Surface surface_page(int g, const std::string& page) {
    Surface s;
    s.g = g;
    s.page = page;
    return s;
}

// ---- focus
std::vector<int> focalisables(const Surface& s) {
    std::vector<int> v;
    for (int i = 0; i < (int)s.descs.size(); i++)
        if (s.descs[i].focalisable()) v.push_back(i);
    return v;
}
int index_focus(const Surface& s) {
    const std::vector<int> f = focalisables(s);
    if (f.empty()) return -1;
    for (int i : f)
        if (!s.etat.focus.empty() && s.descs[i].id == s.etat.focus) return i;
    return f[0];
}
void deplacer_focus(Surface& s, int sens) {
    const std::vector<int> f = focalisables(s);
    if (f.empty()) {   // rien à choisir : la page défile
        s.etat.defil += sens * 60.0f;
        return;
    }
    const int cur = index_focus(s);
    int k = (int)(std::find(f.begin(), f.end(), cur) - f.begin());
    k = std::clamp(k + sens, 0, (int)f.size() - 1);
    s.etat.focus = s.descs[f[k]].id;
    s.etat.sous_focus = 0;
}
// Gauche ou droite entre des colonnes (SarUiBuilder.column) : le focus passe à la colonne voisine du même groupe qui a
// quelque chose à choisir, au même rang si elle l'a, sinon à son dernier. false : pas de colonne de ce côté.
bool changer_colonne(Surface& s, int sens) {
    const int cur = index_focus(s);
    if (cur < 0) return false;
    std::map<int, std::vector<int>> cols;   // du groupe de cur : la colonne → ses descripteurs à choisir, dans l'ordre
    int col = 0, la_col = 0;                // 0 : hors des colonnes
    for (int i = 0; i < (int)s.descs.size(); i++) {
        if (s.descs[i].g == D_FIN_COLONNES) {
            if (la_col) break;              // le groupe de cur est fini
            cols.clear();
            col = 0;
        } else if (s.descs[i].g == D_COLONNE) {
            col++;
        } else if (col && s.descs[i].focalisable()) {
            cols[col].push_back(i);
            if (i == cur) la_col = col;
        }
    }
    if (!la_col) return false;
    const std::vector<int>& ici = cols[la_col];
    const size_t rang = (size_t)(std::find(ici.begin(), ici.end(), cur) - ici.begin());
    auto it = cols.find(la_col);
    if (sens > 0 ? ++it == cols.end() : it == cols.begin()) return false;
    if (sens < 0) --it;
    s.etat.focus = s.descs[it->second[std::min(rang, it->second.size() - 1)]].id;
    s.etat.sous_focus = 0;
    return true;
}

// une valeur changée par le joueur : rendue au prochain build par sa ligne
void changer(Surface& s, const Desc& d, const Valeur& v) {
    if (d.id.empty()) return;
    s.etat.changes[d.id] = v;
    g_change = true;
}

void valider(Surface& s, Desc& d, int sens) {
    if (d.inerte) return;
    Valeur v;
    switch (d.g) {
    case D_BASCULE:
        v.i = d.courant ? 0 : 1;
        changer(s, d, v);
        break;
    case D_CHOIX:
        if (d.noms.empty()) break;
        v.i = ((d.courant < 0 ? 0 : d.courant) + (sens < 0 ? -1 : 1) + (int)d.noms.size()) % (int)d.noms.size();
        changer(s, d, v);
        break;
    case D_PLAGE:
        v.d = std::clamp(d.v + (sens < 0 ? -d.pas : d.pas), d.lo, d.hi);
        changer(s, d, v);
        break;
    case D_SAISIE: saisie_debut(d); break;
    case D_ELEMENT:
        s.etat.elements[d.id] = s.etat.sous_focus == 0 ? 1 : 1 + s.etat.sous_focus;
        g_change = true;
        break;
    case D_ACTION:
        if (s.g < 0) {   // onglet Mods : la page « options » du mod
            if (d.courant >= 0) ouvrir_page_de(d.courant, "options");
            break;
        }
        [[fallthrough]];
    default:
        if (!d.id.empty()) s.etat.actives.insert(d.id), g_change = true;
        break;
    }
}

std::string doc_de(const Surface& s, const std::string& id) {
    std::lock_guard<std::mutex> lk(g_mx);
    if (s.g < 0) return "";
    auto it = g_gr[s.g].documents.find(id);
    return it == g_gr[s.g].documents.end() ? "" : it->second;
}
// document : du Markdown simple → blocs (titre, puce, paragraphe)
std::vector<Bloc> blocs_de(const std::string& doc) {
    std::vector<Bloc> v;
    std::string para;
    auto fin_para = [&] {
        if (!para.empty()) v.push_back({0, para});
        para.clear();
    };
    auto propre = [](std::string l) {
        for (size_t p; (p = l.find("**")) != std::string::npos;) l.erase(p, 2);
        for (size_t p = 0; (p = l.find('[', p)) != std::string::npos;) {   // [texte](adresse) → texte (adresse)
            const size_t f = l.find("](", p), g = f == std::string::npos ? f : l.find(')', f);
            if (f == std::string::npos || g == std::string::npos) break;
            l = l.substr(0, p) + l.substr(p + 1, f - p - 1) + " (" + l.substr(f + 2, g - f - 2) + ")" + l.substr(g + 1);
            p++;
        }
        return l;
    };
    size_t i = 0;
    while (i <= doc.size()) {
        size_t f = doc.find('\n', i);
        if (f == std::string::npos) f = doc.size();
        std::string l = doc.substr(i, f - i);
        if (!l.empty() && l.back() == '\r') l.pop_back();
        i = f + 1;
        if (l.find_first_not_of(" \t") == std::string::npos) {
            fin_para();
        } else if (l[0] == '#') {
            fin_para();
            size_t k = l.find_first_not_of('#');
            v.push_back({1, propre(k == std::string::npos ? "" : l.substr(l.find_first_not_of(' ', k) == std::string::npos ? k : l.find_first_not_of(' ', k)))});
        } else if (l.compare(0, 2, "- ") == 0 || l.compare(0, 2, "* ") == 0) {
            fin_para();
            v.push_back({2, propre(l.substr(2))});
        } else {
            para += (para.empty() ? "" : " ") + propre(l);
        }
        if (f == doc.size()) break;
    }
    fin_para();
    return v;
}

// ---- saisie d'une ligne de texte : le clavier du PC (caractere) et le clavier à l'écran (manette, souris, toucher)
// un caractère de plus dans le tampon, d'après les drapeaux de la ligne (SAR_INPUT_*) ; 8 : retour arrière
void inserer(const Desc& d, uint32_t cp) {
    if (cp == 8) {   // le dernier caractère entier
        while (!g_saisie_tampon.empty() && ((unsigned char)g_saisie_tampon.back() & 0xC0) == 0x80) g_saisie_tampon.pop_back();
        if (!g_saisie_tampon.empty()) g_saisie_tampon.pop_back();
        return;
    }
    if (cp < 0x20 || cp == 0x7F || cp > 0x10FFFF) return;
    if ((d.drapeaux & SAR_INPUT_DIGITS) && !(cp >= '0' && cp <= '9')) return;
    if ((d.drapeaux & SAR_INPUT_CODE) && cp >= 'a' && cp <= 'z') cp -= 32;
    if ((d.drapeaux & SAR_INPUT_CODE) && !((cp >= 'A' && cp <= 'Z') || (cp >= '0' && cp <= '9'))) return;
    if ((d.drapeaux & SAR_INPUT_NAME) && !((cp >= 'A' && cp <= 'Z') || (cp >= 'a' && cp <= 'z') || (cp >= '0' && cp <= '9') || cp == '_' || cp == '-'))
        return;
    int n = 0;
    for (unsigned char ch_ : g_saisie_tampon) n += (ch_ & 0xC0) != 0x80;
    if (n >= d.courant) return;   // max_chars, ou la place du tampon
    char u8[5] = {};
    if (cp < 0x80) u8[0] = (char)cp;
    else if (cp < 0x800) u8[0] = (char)(0xC0 | cp >> 6), u8[1] = (char)(0x80 | (cp & 63));
    else if (cp < 0x10000) u8[0] = (char)(0xE0 | cp >> 12), u8[1] = (char)(0x80 | ((cp >> 6) & 63)), u8[2] = (char)(0x80 | (cp & 63));
    else u8[0] = (char)(0xF0 | cp >> 18), u8[1] = (char)(0x80 | ((cp >> 12) & 63)), u8[2] = (char)(0x80 | ((cp >> 6) & 63)), u8[3] = (char)(0x80 | (cp & 63));
    if (g_saisie_tampon.size() + strlen(u8) > 255) return;
    g_saisie_tampon += u8;
}
int caracteres(const std::string& t) {
    int n = 0;
    for (unsigned char ch_ : t) n += (ch_ & 0xC0) != 0x80;
    return n;
}
// le texte saisi devient la valeur de la ligne (rendue au build suivant) ; faux tant que min_chars n'est pas atteint
bool saisie_finir(Surface& s) {
    const int f = index_focus(s);
    if (f < 0) {
        g_saisie = false;
        return true;
    }
    Desc& d = s.descs[f];
    if (caracteres(g_saisie_tampon) < d.badge) return false;   // min_chars
    Valeur v;
    v.s = g_saisie_tampon;
    changer(s, d, v);
    g_saisie = false;
    return true;
}

// Le clavier à l'écran : en bas de l'image tant qu'une ligne de texte est saisie, ses touches d'après les drapeaux de
// la ligne (des chiffres seuls pour DIGITS, des capitales pour CODE, lettres chiffres _ - pour NAME, sinon tout, avec
// Maj et une page de signes). Le clavier du PC tape en même temps ; Entrée valide, Échap annule.
bool g_clavier_maj = false;   // Maj : capitales (une lettre puis retour en minuscules, comme un téléphone)
int g_clavier_page = 0;       // 0 lettres, 1 signes
int g_clavier_x = 0, g_clavier_y = 0;
std::vector<std::vector<Touche>> touches_de(uint32_t drapeaux) {
    std::vector<std::vector<Touche>> r;
    auto ligne = [&](const char* cars) {
        std::vector<Touche> l;
        for (const char* p = cars; *p;) {
            size_t n = 1;   // un caractère UTF-8 entier
            while (((unsigned char)p[n] & 0xC0) == 0x80) n++;
            l.push_back({TG_CAR, std::string(p, n)});
            p += n;
        }
        r.push_back(std::move(l));
    };
    const bool chiffres = drapeaux & SAR_INPUT_DIGITS, code = drapeaux & SAR_INPUT_CODE, nom = drapeaux & SAR_INPUT_NAME;
    if (chiffres) {
        ligne("123"), ligne("456"), ligne("789"), ligne("0");
    } else if (code) {
        ligne("1234567890"), ligne("QWERTYUIOP"), ligne("ASDFGHJKL"), ligne("ZXCVBNM");
    } else if (g_clavier_page == 1 && !nom) {
        ligne("1234567890"), ligne("!@#$%&*()+"), ligne("-_=/\\:;\"'?"), ligne("[]{}<>|~,.");
    } else {
        const bool maj = g_clavier_maj;
        ligne("1234567890");
        ligne(maj ? "QWERTYUIOP" : "qwertyuiop");
        ligne(maj ? "ASDFGHJKL" : "asdfghjkl");
        ligne(nom ? (maj ? "ZXCVBNM_-" : "zxcvbnm_-") : maj ? "ZXCVBNM,." : "zxcvbnm,.");
    }
    std::vector<Touche> bas;
    if (!chiffres && !code && (g_clavier_page == 0 || nom)) bas.push_back({TG_MAJ, T("Shift", "Maj"), 1.5f});
    if (!chiffres && !code && !nom) bas.push_back({TG_PAGE, g_clavier_page ? "ABC" : "?123", 1.5f});
    if (!chiffres && !code && !nom) bas.push_back({TG_ESPACE, T("Space", "Espace"), 4});
    bas.push_back({TG_EFFACER, T("Delete", "Effacer"), 2});
    bas.push_back({TG_OK, T("OK", "OK"), 2});
    r.push_back(std::move(bas));
    return r;
}
void clavier_presser(Surface& s, const Touche& t) {
    const int f = index_focus(s);
    if (f < 0) return;
    const Desc& d = s.descs[f];
    switch (t.genre) {
    case TG_CAR: {
        uint32_t cp = (unsigned char)t.t[0];   // un caractère d'ici : ASCII
        inserer(d, cp);
        if (g_clavier_maj && cp >= 'A' && cp <= 'Z') g_clavier_maj = false;
        break;
    }
    case TG_MAJ: g_clavier_maj = !g_clavier_maj; break;
    case TG_PAGE: g_clavier_page = 1 - g_clavier_page; break;
    case TG_ESPACE: inserer(d, ' '); break;
    case TG_EFFACER: inserer(d, 8); break;
    case TG_OK: saisie_finir(s); break;
    }
}
void agir_clavier(Surface& s, Act a) {
    const int f = index_focus(s);
    if (f < 0) {
        g_saisie = false;
        return;
    }
    const auto t = touches_de(s.descs[f].drapeaux);
    g_clavier_y = std::clamp(g_clavier_y, 0, (int)t.size() - 1);
    g_clavier_x = std::clamp(g_clavier_x, 0, (int)t[g_clavier_y].size() - 1);
    // d'une ligne à l'autre : la touche à la même place, en proportion de la largeur
    auto changer_ligne = [&](int y) {
        auto centre = [&](int yy, int x) {
            float avant = 0, total = 0;
            for (int k = 0; k < (int)t[yy].size(); k++) total += t[yy][k].poids;
            for (int k = 0; k < x; k++) avant += t[yy][k].poids;
            return (avant + t[yy][x].poids * 0.5f) / total;
        };
        const float c0 = centre(g_clavier_y, g_clavier_x);
        int meilleur = 0;
        for (int k = 0; k < (int)t[y].size(); k++)
            if (std::fabs(centre(y, k) - c0) < std::fabs(centre(y, meilleur) - c0)) meilleur = k;
        g_clavier_y = y, g_clavier_x = meilleur;
    };
    switch (a) {
    case Act::HAUT: changer_ligne((g_clavier_y + (int)t.size() - 1) % (int)t.size()); break;
    case Act::BAS: changer_ligne((g_clavier_y + 1) % (int)t.size()); break;
    case Act::GAUCHE: g_clavier_x = (g_clavier_x + (int)t[g_clavier_y].size() - 1) % (int)t[g_clavier_y].size(); break;
    case Act::DROITE: g_clavier_x = (g_clavier_x + 1) % (int)t[g_clavier_y].size(); break;
    case Act::VALIDER: clavier_presser(s, t[g_clavier_y][g_clavier_x]); break;
    case Act::RETOUR: g_saisie = false; break;
    }
}
// la saisie commence : le clavier à l'écran repart de ses lettres, la touche OK choisie quand le texte est déjà là
void saisie_debut(const Desc& d) {
    g_saisie = true;
    g_saisie_tampon = d.valeur;
    g_clavier_maj = false;
    g_clavier_page = 0;
    const auto t = touches_de(d.drapeaux);
    g_clavier_y = d.valeur.empty() ? 1 % (int)t.size() : (int)t.size() - 1;
    g_clavier_x = d.valeur.empty() ? 0 : (int)t.back().size() - 1;
}

// ---- entrées dans une surface ; faux : Retour sans rien à défaire (la surface se ferme)
bool agir_surface(Surface& s, Act a) {
    if (g_saisie) {   // le clavier à l'écran : les directions choisissent une touche, Valider la presse, Retour annule
        agir_clavier(s, a);
        return true;
    }
    if (s.etat.question) {   // la question d'un build
        const int n = (int)s.etat.q_reponses.size() + 1;
        switch (a) {
        case Act::HAUT:
        case Act::GAUCHE: s.etat.q_choix = (s.etat.q_choix + n - 1) % n; break;
        case Act::BAS:
        case Act::DROITE: s.etat.q_choix = (s.etat.q_choix + 1) % n; break;
        case Act::VALIDER:
            s.etat.reponses[s.etat.q_id] = s.etat.q_choix < n - 1 ? 1 + s.etat.q_choix : -1;
            s.etat.question = false;
            g_change = true;
            break;
        case Act::RETOUR:
            s.etat.reponses[s.etat.q_id] = -1;
            s.etat.question = false;
            g_change = true;
            break;
        }
        return true;
    }
    const bool nav = !s.nav_ids.empty() && s.present == SAR_UI_PRESENT_PAGE;
    if (nav && s.etat.dans_nav) {
        int k = (int)(std::find(s.nav_ids.begin(), s.nav_ids.end(), s.etat.nav) - s.nav_ids.begin());
        switch (a) {
        case Act::HAUT:
        case Act::BAS:
            k = std::clamp(k + (a == Act::BAS ? 1 : -1), 0, (int)s.nav_ids.size() - 1);
            if (s.nav_ids[k] != s.etat.nav) {
                s.etat.nav = s.nav_ids[k];
                s.etat.focus.clear();
                s.etat.defil = 0;
            }
            return true;
        case Act::DROITE:
        case Act::VALIDER:
            if (!focalisables(s).empty()) s.etat.dans_nav = false;
            return true;
        case Act::GAUCHE: return true;
        case Act::RETOUR: return false;
        }
    }
    const int f = index_focus(s);
    Desc* d = f >= 0 ? &s.descs[f] : nullptr;
    switch (a) {
    case Act::HAUT:
    case Act::BAS: deplacer_focus(s, a == Act::BAS ? 1 : -1); return true;
    case Act::GAUCHE:
    case Act::DROITE: {
        const int sens = a == Act::DROITE ? 1 : -1;
        if (d && (d->g == D_CHOIX || d->g == D_PLAGE || d->g == D_BASCULE)) {
            if (d->g != D_BASCULE || (d->courant != 0) != (sens > 0)) valider(s, *d, sens);
        } else if (d && d->g == D_ELEMENT && !d->noms.empty()) {
            s.etat.sous_focus = std::clamp(s.etat.sous_focus + sens, 0, (int)d->noms.size());
        } else if (changer_colonne(s, sens)) {
        } else if (nav && a == Act::GAUCHE) {
            s.etat.dans_nav = true;
        }
        return true;
    }
    case Act::VALIDER:
        if (d) valider(s, *d, 1);
        return true;
    case Act::RETOUR:
        if (nav) {
            s.etat.dans_nav = true;
            return true;
        }
        return false;
    }
    return true;
}

bool notification_vivante(NotifR& n, Horloge::time_point t) {
    if (!n.montree) n.montree = true, n.debut = t;
    return std::chrono::duration<double>(t - n.debut).count() < n.secondes;
}
// presse la notification numéro i (dans l'ordre de g_notifs) : elle s'en va, sa page s'ouvre, puis activate
bool presser(size_t i) {
    NotifR n;
    {
        std::lock_guard<std::mutex> lk(g_mx);
        if (i >= g_notifs.size()) return false;
        if (g_notifs[i].page.empty() && !g_notifs[i].activer) return false;
        n = g_notifs[i];
        g_notifs.erase(g_notifs.begin() + (long)i);
    }
    if (!n.page.empty()) {
        std::lock_guard<std::mutex> lk(g_mx);
        g_ouvertures.push_back({n.g, n.page});
    }
    if (n.activer) sous_garde(n.g, "toast activate", [&] { n.activer(n.user); });
    return true;
}

bool presser_num(uint64_t num) {
    NotifR n;
    {
        std::lock_guard<std::mutex> lk(g_mx);
        auto it = std::find_if(g_notifs.begin(), g_notifs.end(), [num](const NotifR& e) { return e.num == num; });
        if (it == g_notifs.end()) return false;
        n = *it;
        g_notifs.erase(it);
        if (!n.page.empty()) g_ouvertures.push_back({n.g, n.page});
    }
    if (n.activer) sous_garde(n.g, "toast activate", [&] { n.activer(n.user); });
    return true;
}

// ---- notifications écartées (dismissed)
std::vector<NotifR> g_ecartees;   // sous g_mx
void ecarter_sous_verrou(const NotifR& n) {
    if (n.ecartee && n.g >= 0 && n.g < kMax && !g_gr[n.g].panne) g_ecartees.push_back(n);
}
bool ecarter_num(uint64_t num) {
    std::lock_guard<std::mutex> lk(g_mx);
    for (auto it = g_notifs.begin(); it != g_notifs.end(); ++it)
        if (it->num == num) {
            ecarter_sous_verrou(*it);
            g_notifs.erase(it);
            return true;
        }
    return false;
}
void ecartees_traiter() {
    std::vector<NotifR> v;
    {
        std::lock_guard<std::mutex> lk(g_mx);
        v.swap(g_ecartees);
    }
    for (const NotifR& n : v) {
        bool panne;
        {
            std::lock_guard<std::mutex> lk(g_mx);
            panne = g_gr[n.g].panne;
        }
        if (!panne) sous_garde(n.g, "toast dismissed", [&] { n.ecartee(n.user); });
    }
}

// la question de la file en cours : (greffon, titre…) copiés ; faux s'il n'y en a pas
bool question_file(QuestionR* q) {
    std::lock_guard<std::mutex> lk(g_mx);
    if (g_questions.empty()) return false;
    *q = g_questions.front();
    return true;
}
void repondre_file(int choix) {
    QuestionR q;
    {
        std::lock_guard<std::mutex> lk(g_mx);
        if (g_questions.empty()) return;
        q = g_questions.front();
        g_questions.pop_front();
    }
    g_q_choix = 0;
    g_q_actif = false;
    if (q.repondre) sous_garde(q.g, "ask answer", [&] { q.repondre(q.user, q.id.c_str(), choix); });
}


// relit la page (ou l'onglet sans page) du greffon s.g d'après le registre et la construit (fil de l'interface)
void rafraichir_greffon(Surface& s) {
    s.descs.clear();
    s.nav_ids.clear();
    s.nav_labels.clear();
    if (s.g < 0 || s.g >= kMax) return;
    SarUiBuildFn fn = nullptr, fn_nav = nullptr;
    void *user = nullptr, *user_nav = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_mx);
        Greffe& gr = g_gr[s.g];
        if (!s.page.empty()) {
            auto it = gr.pages.find(s.page);
            if (it == gr.pages.end()) return;
            const PageR& p = it->second;
            fn = p.build, user = p.user;
            s.titre = titre_de(s.g, p.titre, p.titre_cle);
            s.sous = titre_de(s.g, p.sous, p.sous_cle);
            s.disposition = p.disposition;
            if (s.present != SAR_UI_PRESENT_POPUP) s.present = p.present;   // popup() : surgissante quoi que dise la page
            if (p.disposition == SAR_UI_LAYOUT_SIDEBAR_CONTENT) {
                std::vector<const NavR*> v;
                for (auto& n : gr.navs)
                    if (n.page == s.page && !(n.drapeaux & SAR_UI_HIDDEN)) v.push_back(&n);
                std::stable_sort(v.begin(), v.end(), [](const NavR* a, const NavR* b) { return a->ordre != b->ordre ? a->ordre < b->ordre : a->seq < b->seq; });
                const NavR* choisie = nullptr;
                // open_entry : l'entrée demandée, une fois, à la première construction de la page qui suit
                if (auto w = g_entrees_voulues.find({s.g, s.page}); w != g_entrees_voulues.end()) {
                    s.etat.nav = w->second;
                    g_entrees_voulues.erase(w);
                }
                for (const NavR* n : v) {
                    s.nav_ids.push_back(n->id);
                    s.nav_labels.push_back(titre_de(s.g, n->label, n->label_cle));
                    if (n->id == s.etat.nav) choisie = n;
                }
                if (!choisie && !v.empty()) {
                    for (const NavR* n : v)
                        if (n->id == p.depart) choisie = n;
                    if (!choisie) choisie = v[0];
                    s.etat.nav = choisie->id;
                }
                if (choisie) fn_nav = choisie->build, user_nav = choisie->user;
            }
        } else {
            auto it = g_onglets.find({s.g, s.onglet});
            if (it == g_onglets.end()) return;
            fn = it->second.build, user = it->second.user;
            s.titre = titre_de(s.g, it->second.titre, it->second.titre_cle);
        }
    }
    s.etat.question = false;
    construire(s.g, fn, user, s.etat, s.descs);
    construire(s.g, fn_nav, user_nav, s.etat, s.descs);
    s.etat.premier = false;
}

bool g_saisie = false;
std::string g_saisie_tampon;
bool g_q_actif = false;
int g_q_choix = 0;

}  // namespace uic

// ======================================================================== interface pour l'hôte
using namespace uic;
// ======================================================================== interface pour plugin.cpp
const void* ui_extension(int g, const char* nom, uint32_t version) {
    if (!nom || strcmp(nom, SAR_UI_EXT_NAME) || version != SAR_UI_VERSION || g < 0 || g >= kMax) return nullptr;
    std::lock_guard<std::mutex> lk(g_mx);
    Greffe& gr = g_gr[g];
    if (gr.ferme) return nullptr;
    if (!gr.ui) {
        remplir_table(g);
        gr.ui = true;
    }
    return &gr.api;
}
void ui_oublier(int g) {
    if (g < 0 || g >= kMax) return;
    {
        std::lock_guard<std::mutex> lk(g_mx);
        g_gr[g].ferme = true;
        effacer_inscriptions(g);
    }
    detruire_textures(g);
}
void ui_fermer(int g) {
    if (g < 0 || g >= kMax) return;
    struct R {
        void (*f)(void*);
        void* u;
    } r{nullptr, nullptr};
    {
        std::lock_guard<std::mutex> lk(g_mx);
        Greffe& gr = g_gr[g];
        if (!gr.ui || gr.ferme) return;
        r = {gr.a_la_fermeture, gr.fermeture_user};
        gr.a_la_fermeture = nullptr;
        gr.en_faute = nullptr;
        gr.ferme = true;   // plus rien n'est inscrit ; ce qui l'est s'en va quand on_close a rendu la main (sar_ui.h)
    }
    if (r.f) {
        FauteGardee f;
        if (!garde_executer([](void* p) { ((R*)p)->f(((R*)p)->u); }, &r, &f))
            journal(g, "ui: %s at %s in its on_close callback", nom_faute(f.code), lieu_hote(f.adresse).c_str());
    }
    {
        std::lock_guard<std::mutex> lk(g_mx);
        effacer_inscriptions(g);
    }
    detruire_textures(g);
}
void ui_liberer(int g) {
    if (g < 0 || g >= kMax) return;
    std::lock_guard<std::mutex> lk(g_mx);
    if (g_gr[g].ui && !g_gr[g].ferme) return;   // ui_fermer d'abord
    effacer_inscriptions(g);
    g_gr[g] = Greffe{};
}
void ui_fermer_tout() {
    struct R {
        int g;
        void (*f)(void*);
        void* u;
    };
    std::vector<R> rappels;
    {
        std::lock_guard<std::mutex> lk(g_mx);
        for (int g = 0; g < kMax; g++) {
            Greffe& gr = g_gr[g];
            if (gr.ui && !gr.ferme && gr.a_la_fermeture) rappels.push_back({g, gr.a_la_fermeture, gr.fermeture_user});
            gr.a_la_fermeture = nullptr;
            gr.ferme = gr.ui ? true : gr.ferme;
        }
    }
    for (R& r : rappels) {   // sous garde, sans les suites d'une panne : le jeu se termine
        FauteGardee f;
        if (!garde_executer([](void* p) { ((R*)p)->f(((R*)p)->u); }, &r, &f))
            journal(r.g, "ui: %s at %s in its on_close callback", nom_faute(f.code), lieu_hote(f.adresse).c_str());
    }
}

}  // namespace hos
