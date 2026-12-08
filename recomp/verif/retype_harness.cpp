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
