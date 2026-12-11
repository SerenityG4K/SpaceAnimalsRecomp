// Arabe et devanagari pour Dear ImGui : voir ecritures.h. Les règles de l'ordre des lignes sont celles du menu de
// mkw-recomp (runtime/ui/menu/ui_bidi.cpp, même auteur) : une ligne de droite à gauche, les suites de lettres
// latines et de chiffres gardées de gauche à droite, ce qui est entre deux d'entre elles les joint, les parenthèses
// retournées ailleurs.
#include "ecritures.h"

#include <cstdint>
#include <cstring>
#include <vector>

namespace hos {
namespace ecritures {
namespace {

// ---------------------------------------------------------------- UTF-8
uint32_t lire(const char*& p, const char* fin) {
    const unsigned char c = (unsigned char)*p;
    int n = c < 0x80 ? 1 : c < 0xE0 ? 2 : c < 0xF0 ? 3 : 4;
    if (c >= 0x80 && c < 0xC0) n = 1;   // octet de suite isolé : pris tel quel
    if (p + n > fin) n = 1;
    uint32_t v = n == 1 ? c : n == 2 ? c & 0x1F : n == 3 ? c & 0x0F : c & 0x07;
    for (int k = 1; k < n; k++) v = v << 6 | ((unsigned char)p[k] & 0x3F);
    p += n;
    return v;
}
void ecrire(std::string& s, uint32_t c) {
    if (c < 0x80) {
        s += (char)c;
    } else if (c < 0x800) {
        s += (char)(0xC0 | c >> 6);
        s += (char)(0x80 | (c & 0x3F));
    } else if (c < 0x10000) {
        s += (char)(0xE0 | c >> 12);
        s += (char)(0x80 | (c >> 6 & 0x3F));
        s += (char)(0x80 | (c & 0x3F));
    } else {
        s += (char)(0xF0 | c >> 18);
        s += (char)(0x80 | (c >> 12 & 0x3F));
        s += (char)(0x80 | (c >> 6 & 0x3F));
        s += (char)(0x80 | (c & 0x3F));
    }
}
std::vector<uint32_t> points(const char* t, const char* fin) {
    std::vector<uint32_t> v;
    v.reserve(fin - t);
    while (t < fin) v.push_back(lire(t, fin));
    return v;
}

bool marque(uint32_t c) {   // invisibles ôtés : liants, marques et enchâssements de direction
    return (c >= 0x200B && c <= 0x200F) || (c >= 0x202A && c <= 0x202E) || (c >= 0x2066 && c <= 0x2069);
}
bool arabe_a_lier(uint32_t c) { return (c >= 0x0620 && c <= 0x06FF) || (c >= 0x0750 && c <= 0x077F); }
bool devanagari(uint32_t c) { return c >= 0x0900 && c <= 0x097F; }
bool droite_gauche(uint32_t c) {
    return (c >= 0x0590 && c <= 0x08FF) || (c >= 0xFB1D && c <= 0xFDFF) || (c >= 0xFE70 && c <= 0xFEFF);
}

// ---------------------------------------------------------------- arabe : formes liées
// Données Unicode 15.1 (décompositions <isolated> <final> <initial> <medial> des Arabic Presentation Forms-A et B),
// relevées par un script de Python (unicodedata), pas écrites à la main.
struct Lettre {
    uint16_t base, isolee, finale, initiale, mediane;   // 0 : pas de cette forme
};
const Lettre kLettres[] = {
    {0x0621, 0xFE80, 0x0000, 0x0000, 0x0000}, {0x0622, 0xFE81, 0xFE82, 0x0000, 0x0000}, {0x0623, 0xFE83, 0xFE84, 0x0000, 0x0000}, {0x0624, 0xFE85, 0xFE86, 0x0000, 0x0000},
    {0x0625, 0xFE87, 0xFE88, 0x0000, 0x0000}, {0x0626, 0xFE89, 0xFE8A, 0xFE8B, 0xFE8C}, {0x0627, 0xFE8D, 0xFE8E, 0x0000, 0x0000}, {0x0628, 0xFE8F, 0xFE90, 0xFE91, 0xFE92},
    {0x0629, 0xFE93, 0xFE94, 0x0000, 0x0000}, {0x062A, 0xFE95, 0xFE96, 0xFE97, 0xFE98}, {0x062B, 0xFE99, 0xFE9A, 0xFE9B, 0xFE9C}, {0x062C, 0xFE9D, 0xFE9E, 0xFE9F, 0xFEA0},
    {0x062D, 0xFEA1, 0xFEA2, 0xFEA3, 0xFEA4}, {0x062E, 0xFEA5, 0xFEA6, 0xFEA7, 0xFEA8}, {0x062F, 0xFEA9, 0xFEAA, 0x0000, 0x0000}, {0x0630, 0xFEAB, 0xFEAC, 0x0000, 0x0000},
    {0x0631, 0xFEAD, 0xFEAE, 0x0000, 0x0000}, {0x0632, 0xFEAF, 0xFEB0, 0x0000, 0x0000}, {0x0633, 0xFEB1, 0xFEB2, 0xFEB3, 0xFEB4}, {0x0634, 0xFEB5, 0xFEB6, 0xFEB7, 0xFEB8},
    {0x0635, 0xFEB9, 0xFEBA, 0xFEBB, 0xFEBC}, {0x0636, 0xFEBD, 0xFEBE, 0xFEBF, 0xFEC0}, {0x0637, 0xFEC1, 0xFEC2, 0xFEC3, 0xFEC4}, {0x0638, 0xFEC5, 0xFEC6, 0xFEC7, 0xFEC8},
    {0x0639, 0xFEC9, 0xFECA, 0xFECB, 0xFECC}, {0x063A, 0xFECD, 0xFECE, 0xFECF, 0xFED0}, {0x0641, 0xFED1, 0xFED2, 0xFED3, 0xFED4}, {0x0642, 0xFED5, 0xFED6, 0xFED7, 0xFED8},
    {0x0643, 0xFED9, 0xFEDA, 0xFEDB, 0xFEDC}, {0x0644, 0xFEDD, 0xFEDE, 0xFEDF, 0xFEE0}, {0x0645, 0xFEE1, 0xFEE2, 0xFEE3, 0xFEE4}, {0x0646, 0xFEE5, 0xFEE6, 0xFEE7, 0xFEE8},
    {0x0647, 0xFEE9, 0xFEEA, 0xFEEB, 0xFEEC}, {0x0648, 0xFEED, 0xFEEE, 0x0000, 0x0000}, {0x0649, 0xFEEF, 0xFEF0, 0xFBE8, 0xFBE9}, {0x064A, 0xFEF1, 0xFEF2, 0xFEF3, 0xFEF4},
    {0x0671, 0xFB50, 0xFB51, 0x0000, 0x0000}, {0x0677, 0xFBDD, 0x0000, 0x0000, 0x0000}, {0x0679, 0xFB66, 0xFB67, 0xFB68, 0xFB69}, {0x067A, 0xFB5E, 0xFB5F, 0xFB60, 0xFB61},
    {0x067B, 0xFB52, 0xFB53, 0xFB54, 0xFB55}, {0x067E, 0xFB56, 0xFB57, 0xFB58, 0xFB59}, {0x067F, 0xFB62, 0xFB63, 0xFB64, 0xFB65}, {0x0680, 0xFB5A, 0xFB5B, 0xFB5C, 0xFB5D},
    {0x0683, 0xFB76, 0xFB77, 0xFB78, 0xFB79}, {0x0684, 0xFB72, 0xFB73, 0xFB74, 0xFB75}, {0x0686, 0xFB7A, 0xFB7B, 0xFB7C, 0xFB7D}, {0x0687, 0xFB7E, 0xFB7F, 0xFB80, 0xFB81},
    {0x0688, 0xFB88, 0xFB89, 0x0000, 0x0000}, {0x068C, 0xFB84, 0xFB85, 0x0000, 0x0000}, {0x068D, 0xFB82, 0xFB83, 0x0000, 0x0000}, {0x068E, 0xFB86, 0xFB87, 0x0000, 0x0000},
    {0x0691, 0xFB8C, 0xFB8D, 0x0000, 0x0000}, {0x0698, 0xFB8A, 0xFB8B, 0x0000, 0x0000}, {0x06A4, 0xFB6A, 0xFB6B, 0xFB6C, 0xFB6D}, {0x06A6, 0xFB6E, 0xFB6F, 0xFB70, 0xFB71},
    {0x06A9, 0xFB8E, 0xFB8F, 0xFB90, 0xFB91}, {0x06AD, 0xFBD3, 0xFBD4, 0xFBD5, 0xFBD6}, {0x06AF, 0xFB92, 0xFB93, 0xFB94, 0xFB95}, {0x06B1, 0xFB9A, 0xFB9B, 0xFB9C, 0xFB9D},
    {0x06B3, 0xFB96, 0xFB97, 0xFB98, 0xFB99}, {0x06BA, 0xFB9E, 0xFB9F, 0x0000, 0x0000}, {0x06BB, 0xFBA0, 0xFBA1, 0xFBA2, 0xFBA3}, {0x06BE, 0xFBAA, 0xFBAB, 0xFBAC, 0xFBAD},
    {0x06C0, 0xFBA4, 0xFBA5, 0x0000, 0x0000}, {0x06C1, 0xFBA6, 0xFBA7, 0xFBA8, 0xFBA9}, {0x06C5, 0xFBE0, 0xFBE1, 0x0000, 0x0000}, {0x06C6, 0xFBD9, 0xFBDA, 0x0000, 0x0000},
    {0x06C7, 0xFBD7, 0xFBD8, 0x0000, 0x0000}, {0x06C8, 0xFBDB, 0xFBDC, 0x0000, 0x0000}, {0x06C9, 0xFBE2, 0xFBE3, 0x0000, 0x0000}, {0x06CB, 0xFBDE, 0xFBDF, 0x0000, 0x0000},
    {0x06CC, 0xFBFC, 0xFBFD, 0xFBFE, 0xFBFF}, {0x06D0, 0xFBE4, 0xFBE5, 0xFBE6, 0xFBE7}, {0x06D2, 0xFBAE, 0xFBAF, 0x0000, 0x0000}, {0x06D3, 0xFBB0, 0xFBB1, 0x0000, 0x0000},
};
constexpr uint32_t kTatwil = 0x0640, kLam = 0x0644;

const Lettre* lettre(uint32_t c) {
    size_t a = 0, b = sizeof kLettres / sizeof kLettres[0];
    while (a < b) {
        const size_t m = (a + b) / 2;
        if (kLettres[m].base == c) return &kLettres[m];
        if (kLettres[m].base < c) a = m + 1;
        else b = m;
    }
    return nullptr;
}
// signes posés sur une lettre (voyelles brèves, chadda…) : transparents pour la liaison
bool signe(uint32_t c) {
    return (c >= 0x0610 && c <= 0x061A) || (c >= 0x064B && c <= 0x065F) || c == 0x0670 || (c >= 0x06D6 && c <= 0x06DC) ||
           (c >= 0x06DF && c <= 0x06E4) || c == 0x06E7 || c == 0x06E8 || (c >= 0x06EA && c <= 0x06ED);
}
enum Liaison { kAucune, kDroite, kDouble };   // ne se lie pas, à la lettre d'avant seulement, des deux côtés
Liaison liaison(uint32_t c) {
    if (c == kTatwil) return kDouble;
    const Lettre* l = lettre(c);
    if (!l) return kAucune;
    if (l->initiale || l->mediane) return kDouble;
    return l->finale ? kDroite : kAucune;
}
uint32_t lam_alif(uint32_t alif, bool finale) {
    switch (alif) {
    case 0x0622: return finale ? 0xFEF6 : 0xFEF5;
    case 0x0623: return finale ? 0xFEF8 : 0xFEF7;
    case 0x0625: return finale ? 0xFEFA : 0xFEF9;
    case 0x0627: return finale ? 0xFEFC : 0xFEFB;
    default: return 0;
    }
}

void lier_arabe(std::vector<uint32_t>& v) {
    std::vector<uint32_t> out;
    out.reserve(v.size());
    const int n = (int)v.size();
    for (int i = 0; i < n; i++) {
        const uint32_t c = v[i];
        const Liaison moi = liaison(c);
        if (moi == kAucune) {   // hamza : sa forme isolée ; tout autre caractère tel quel
            const Lettre* l = lettre(c);
            out.push_back(l && l->isolee ? l->isolee : c);
            continue;
        }
        int a = i - 1, b = i + 1;
        while (a >= 0 && signe(v[a])) a--;
        while (b < n && signe(v[b])) b++;
        const bool avant = a >= 0 && liaison(v[a]) == kDouble;
        if (c == kLam && b < n && lam_alif(v[b], false)) {   // lam-alif : une seule forme, les signes du lam après elle
            out.push_back(lam_alif(v[b], avant));
            for (int k = i + 1; k < b; k++) out.push_back(v[k]);
            i = b;
            continue;
        }
        const bool apres = moi == kDouble && b < n && liaison(v[b]) != kAucune;
        if (c == kTatwil) {
            out.push_back(c);
            continue;
        }
        const Lettre* l = lettre(c);
        uint32_t f = 0;
        if (avant && apres) f = l->mediane;
        if (!f && avant) f = l->finale;
        if (!f && apres) f = l->initiale;
        if (!f) f = l->isolee;
        out.push_back(f ? f : c);
    }
    v.swap(out);
}

// ---------------------------------------------------------------- devanagari : ि devant sa consonne
bool consonne(uint32_t c) { return (c >= 0x0915 && c <= 0x0939) || (c >= 0x0958 && c <= 0x095F) || (c >= 0x0978 && c <= 0x097F); }
constexpr uint32_t kI = 0x093F, kNukta = 0x093C, kVirama = 0x094D;

void placer_i(std::vector<uint32_t>& v) {
    for (size_t i = 1; i < v.size(); i++) {
        if (v[i] != kI) continue;
        long k = (long)i - 1;
        if (k >= 0 && v[k] == kNukta) k--;
        if (k < 0 || !consonne(v[k])) continue;
        long debut = k;   // le groupe : consonnes reliées par un virama (क्त, स्त्र…)
        for (;;) {
            long p = debut - 1;
            if (p < 0 || v[p] != kVirama) break;
            long q = p - 1;
            if (q >= 0 && v[q] == kNukta) q--;
            if (q < 0 || !consonne(v[q])) break;
            debut = q;
        }
        // un र् en tête (le reph, dessiné au-dessus de la syllabe) n'est pas de la syllabe visible : ि après lui (सर्विस)
        if (debut + 2 <= k && v[debut] == 0x0930 && v[debut + 1] == kVirama) debut += 2;
        for (long j = (long)i; j > debut; j--) v[j] = v[j - 1];
        v[debut] = kI;
    }
}

// ---------------------------------------------------------------- l'ordre où une ligne se voit
enum Sorte : uint8_t { kNeutre, kDG, kGD, kChiffre };
Sorte sorte(uint32_t c) {
    if ((c >= '0' && c <= '9') || (c >= 0x0660 && c <= 0x0669) || (c >= 0x06F0 && c <= 0x06F9)) return kChiffre;
    if (droite_gauche(c)) return kDG;
    if ((c | 0x20) >= 'a' && (c | 0x20) <= 'z') return kGD;
    if (c >= 0xC0 && !(c >= 0x2000 && c <= 0x2BFF) && c != 0xD7 && c != 0xF7 && !(c >= 0x3000 && c <= 0x303F)) return kGD;
    return kNeutre;
}
uint32_t miroir(uint32_t c) {
    switch (c) {
    case '(': return ')';
    case ')': return '(';
    case '[': return ']';
    case ']': return '[';
    case '{': return '}';
    case '}': return '{';
    case '<': return '>';
    case '>': return '<';
    case 0xAB: return 0xBB;
    case 0xBB: return 0xAB;
    case 0x2039: return 0x203A;
    case 0x203A: return 0x2039;
    default: return c;
    }
}
// une ligne (sans saut) : de droite à gauche si elle a une lettre de droite à gauche
void ligne_visuelle(const std::vector<uint32_t>& v, size_t a, size_t b, std::string& out) {
    bool dg = false;
    for (size_t i = a; i < b && !dg; i++) dg = sorte(v[i]) == kDG;
    if (!dg) {
        for (size_t i = a; i < b; i++) ecrire(out, v[i]);
        return;
    }
    const size_t n = b - a;
    std::vector<uint8_t> niv(n);   // 1 de droite à gauche, 2 de gauche à droite
    for (size_t i = 0; i < n; i++) {
        const Sorte s = sorte(v[a + i]);
        niv[i] = s == kDG ? 1 : s == kNeutre ? 0 : 2;
    }
    for (size_t i = 0; i < n; i++) {   // un neutre entre deux suites de gauche à droite les joint ; sinon de droite à gauche
        if (niv[i]) continue;
        int av = 1, ap = 1;
        for (size_t j = i; j-- > 0;)
            if (niv[j]) {
                av = niv[j];
                break;
            }
        for (size_t j = i + 1; j < n; j++)
            if (niv[j]) {
                ap = niv[j];
                break;
            }
        niv[i] = av == 2 && ap == 2 ? 2 : 1;
    }
    for (size_t i = n; i > 0;) {   // de la fin au début ; une suite de gauche à droite écrite dans son ordre
        size_t j = i - 1;
        if (niv[j] == 2) {
            while (j > 0 && niv[j - 1] == 2) j--;
            for (size_t k = j; k < i; k++) ecrire(out, v[a + k]);
        } else {
            // une lettre et les signes qui la suivent restent ensemble, signes après elle : Dear ImGui pose un signe
            // (sans avance) sur ce qui est dessiné juste avant lui
            while (j > 0 && signe(v[a + j]) && niv[j - 1] == 1) j--;
            for (size_t k = j; k < i; k++) ecrire(out, miroir(v[a + k]));
        }
        i = j;
    }
}

}  // namespace

unsigned besoins(const char* t, const char* fin) {
    unsigned r = 0;
    for (const char* p = t; p < fin;) {
        if ((unsigned char)*p < 0x80) {
            p++;
            continue;
        }
        const uint32_t c = lire(p, fin);
        if (arabe_a_lier(c) || devanagari(c) || marque(c)) r |= kAFormer;
        if (droite_gauche(c)) r |= kDroiteGauche;
    }
    return r;
}

std::string former(const char* t, const char* fin) {
    std::vector<uint32_t> v = points(t, fin);
    std::vector<uint32_t> w;
    w.reserve(v.size());
    for (uint32_t c : v)
        if (!marque(c)) w.push_back(c);
    lier_arabe(w);
    placer_i(w);
    std::string s;
    s.reserve(w.size() * 3);
    for (uint32_t c : w) ecrire(s, c);
    return s;
}

std::string ordre_visuel(const char* t, const char* fin) {
    const std::vector<uint32_t> v = points(t, fin);
    std::string s;
    s.reserve(fin - t);
    size_t a = 0;
    for (size_t i = 0; i <= v.size(); i++) {
        if (i < v.size() && v[i] != '\n') continue;
        ligne_visuelle(v, a, i, s);
        if (i < v.size()) s += '\n';
        a = i + 1;
    }
    return s;
}

}  // namespace ecritures
}  // namespace hos
