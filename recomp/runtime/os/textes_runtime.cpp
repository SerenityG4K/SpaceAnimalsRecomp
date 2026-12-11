// Tables des textes du runtime dans 23 langues : voir textes_runtime.h. Pour corriger une traduction : la ligne de la
// clé dans langues/<code>.inc (garder chaque %d, %s, %% et \n).
#include "textes_runtime.h"

#include <cstring>
#include <map>
#include <mutex>
#include <unordered_map>

namespace hos {
namespace textes {
namespace {

struct Paire {
    const char* cle;
    const char* texte;
};

const Paire JA[] = {
#include "langues/ja.inc"
};
const Paire DE[] = {
#include "langues/de.inc"
};
const Paire IT[] = {
#include "langues/it.inc"
};
const Paire ES[] = {
#include "langues/es.inc"
};
const Paire NL[] = {
#include "langues/nl.inc"
};
const Paire PT[] = {
#include "langues/pt.inc"
};
const Paire PT_BR[] = {
#include "langues/pt-BR.inc"
};
const Paire RU[] = {
#include "langues/ru.inc"
};
const Paire ZH_HANS[] = {
#include "langues/zh-Hans.inc"
};
const Paire ZH_HANT[] = {
#include "langues/zh-Hant.inc"
};
const Paire KO[] = {
#include "langues/ko.inc"
};
const Paire ES_419[] = {
#include "langues/es-419.inc"
};
const Paire CA[] = {
#include "langues/ca.inc"
};
const Paire GL[] = {
#include "langues/gl.inc"
};
const Paire EU[] = {
#include "langues/eu.inc"
};
const Paire PL[] = {
#include "langues/pl.inc"
};
const Paire TR[] = {
#include "langues/tr.inc"
};
const Paire UK[] = {
#include "langues/uk.inc"
};
const Paire TH[] = {
#include "langues/th.inc"
};
const Paire VI[] = {
#include "langues/vi.inc"
};
const Paire ID[] = {
#include "langues/id.inc"
};
const Paire AR[] = {
#include "langues/ar.inc"
};
const Paire HI[] = {
#include "langues/hi.inc"
};

struct Table {
    const char* code;
    const Paire* p;
    size_t n;
};
#define TABLE(code, t) {code, t, sizeof t / sizeof t[0]}
const Table TABLES[] = {
    TABLE("ja", JA),        TABLE("de", DE),         TABLE("it", IT),   TABLE("es", ES),           TABLE("nl", NL),
    TABLE("pt", PT),        TABLE("pt-BR", PT_BR),   TABLE("ru", RU),   TABLE("zh-Hans", ZH_HANS), TABLE("zh-Hant", ZH_HANT),
    TABLE("ko", KO),        TABLE("es-419", ES_419), TABLE("ca", CA),   TABLE("gl", GL),           TABLE("eu", EU),
    TABLE("pl", PL),        TABLE("tr", TR),         TABLE("uk", UK),   TABLE("th", TH),           TABLE("vi", VI),
    TABLE("id", ID),        TABLE("ar", AR),         TABLE("hi", HI),
};
#undef TABLE

bool a_table(const std::string& code) {
    for (const Table& t : TABLES)
        if (code == t.code) return true;
    return false;
}

}  // namespace

std::string catalogue(const std::string& code) {
    const std::string base = code.substr(0, code.find('-'));
    if (base == "fr") return "fr";   // fr, fr-CA
    if (base == "en") return "en";   // en-US, en-GB
    if (a_table(code)) return code;
    if (a_table(base)) return base;
    return "en";
}

const char* chercher(const std::string& cat, const char* cle) {
    // index clé → texte de chaque langue, fait à sa première demande (le menu demande ses textes à chaque image)
    static std::mutex mx;
    static std::map<std::string, std::unordered_map<std::string, const char*>> index;
    std::lock_guard<std::mutex> lk(mx);
    auto it = index.find(cat);
    if (it == index.end()) {
        std::unordered_map<std::string, const char*> m;
        for (const Table& t : TABLES)
            if (cat == t.code)
                for (size_t i = 0; i < t.n; i++) m[t.p[i].cle] = t.p[i].texte;
        it = index.emplace(cat, std::move(m)).first;
    }
    const auto t = it->second.find(cle);
    return t == it->second.end() ? nullptr : t->second;
}

}  // namespace textes
}  // namespace hos
