// retype_harness.cpp — coquille de test pour retype_entrees_entieres (vk_retype.h) :
//   retype_harness <entrée.spv> <sortie.spv> <locs_non_signés csv> <locs_signés csv>
// Le code de chirurgie testé est exactement celui du runtime (même en-tête inclus).
#include "../runtime/os/vk_retype.h"
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <set>
#include <string>

static std::set<uint32_t> csv(const char* s) {
    std::set<uint32_t> r;
    if (!s || !*s) return r;
    std::string cur;
    for (const char* p = s;; p++) {
        if (*p == ',' || !*p) {
            if (!cur.empty()) { r.insert((uint32_t)strtoul(cur.c_str(), nullptr, 10)); cur.clear(); }
            if (!*p) break;
        } else cur += *p;
    }
    return r;
}

int main(int argc, char** argv) {
    // Exerce aussi le parcours grammatical indépendamment des exemptions du retypage
    // (notamment OpDecorate, ignoré par la chirurgie mais pas par le parcours).
    if (argc >= 4 && std::string(argv[1]) == "--scan") {
        const auto op = static_cast<uint16_t>(strtoul(argv[2], nullptr, 0));
        const auto largeur = static_cast<uint32_t>(strtoul(argv[3], nullptr, 0));
        std::vector<uint32_t> ops;
        for (int i = 4; i < argc; ++i) ops.push_back(static_cast<uint32_t>(strtoul(argv[i], nullptr, 0)));
        spirv_pour_chaque_idref(op, ops.data(), ops.size(), [](uint32_t id) {
            std::cout << id << '\n';
        }, largeur);
        return 0;
    }
    if (argc < 5) {
        std::cerr << "usage: retype_harness <in.spv> <out.spv> <locs_ns csv> <locs_sg csv>\n";
        return 2;
    }
    std::ifstream f(argv[1], std::ios::binary);
    if (!f) { std::cerr << "entrée illisible\n"; return 2; }
    std::vector<char> code((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    std::vector<char> sortie = retype_entrees_entieres(code, csv(argv[3]), csv(argv[4]));
    if (sortie.empty()) { std::cerr << "chirurgie refusée (structure)\n"; return 3; }
    std::ofstream o(argv[2], std::ios::binary);
    o.write(sortie.data(), sortie.size());
    return 0;
}
