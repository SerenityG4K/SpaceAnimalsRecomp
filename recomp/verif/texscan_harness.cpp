// texscan_harness.cpp — harnais de test pour spirv_texture_scan.h.
//
// usage: texscan_harness <fichier.spv> [--meta b:off,b:off,...]
// [--tex-nonempty]
//
// Imprime des lignes cle=valeur analysables :
//   malformed=0|1 accesses=N unknown=N reason=... | reason=-
//   ref=bank:offbytes (une par référence, triées)
//   model=vertex|fragment|compute|other|none
//   avec --meta : precise=0|1 meta_match=0|1 missing=0|1 tmask=hex smask=hex
//   mapreason=...
//
// Sert aux tests unitaires synthétiques et à l'audit de parité du cache :
// le même binaire scanne n'importe quel module, la sortie est comparée en
// python.

#include "../runtime/os/spirv_texture_scan.h"

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <string>
#include <vector>

#ifdef TEXSCAN_HAVE_MAP
using hos::vkr::spvtex::map_texture_scan;
#endif
using hos::vkr::spvtex::scan_texture_handles;
#ifdef TEXSCAN_HAVE_MAP
using hos::vkr::spvtex::TextureMap;
#endif
using hos::vkr::spvtex::TextureScan;

static const char *model_of(const std::vector<uint32_t> &w) {
  // Premier OpEntryPoint : mot 2 = modèle d'exécution (0 Vertex, 4 Fragment, 5
  // GLCompute).
  if (w.size() < 5)
    return "none";
  size_t i = 5;
  while (i < w.size()) {
    const uint32_t first = w[i];
    const uint16_t wc = first >> 16, op = first & 0xffff;
    if (wc == 0 || i + wc > w.size())
      break;
    if (op == 15 && wc >= 2) { // OpEntryPoint
      switch (w[i + 1]) {
      case 0:
        return "vertex";
      case 1:
        return "tesscontrol";
      case 2:
        return "tesseval";
      case 3:
        return "geometry";
      case 4:
        return "fragment";
      case 5:
        return "compute";
      default:
        return "other";
      }
    }
    if (op == 54) // OpFunction : fin de la section des déclarations
      break;
    i += wc;
  }
  return "none";
}

  int main(int argc, char **argv) {
    if (argc < 2) {
      std::fprintf(
          stderr,
          "usage: %s <fichier.spv> [--meta b:off,b:off] [--tex-nonempty]\n",
          argv[0]);
      return 2;
    }
    std::ifstream f(argv[1], std::ios::binary);
    if (!f) {
      std::fprintf(stderr, "cannot open %s\n", argv[1]);
      return 2;
    }
    std::vector<char> buf((std::istreambuf_iterator<char>(f)),
                          std::istreambuf_iterator<char>());

    std::set<std::pair<uint32_t, uint32_t>> meta;
    int32_t cb_set = 0;
    bool tex_nonempty = false;
    bool have_meta = false;
    for (int i = 2; i < argc; i++) {
      const std::string a = argv[i];
      if (a == "--tex-nonempty") {
        tex_nonempty = true;
      } else if (a.rfind("--cb-set", 0) == 0) {
        if (i + 1 < argc)
          cb_set = (int32_t)std::stoi(argv[++i]);
      } else if (a.rfind("--meta", 0) == 0) {
        have_meta = true;
        std::string v = (i + 1 < argc) ? argv[++i] : "";
        size_t p = 0;
        while (p < v.size()) {
          size_t comma = v.find(',', p);
          const std::string tok =
              v.substr(p, comma == std::string::npos ? comma : comma - p);
          const size_t colon = tok.find(':');
          if (colon != std::string::npos)
            meta.insert(
                {(uint32_t)std::stoul(tok.substr(0, colon)),
                 (uint32_t)std::stoul(tok.substr(colon + 1), nullptr, 0)});
          if (comma == std::string::npos)
            break;
          p = comma + 1;
        }
      }
    }

  #ifdef TEXSCAN_CBSET
  const TextureScan r = scan_texture_handles(buf.data(), buf.size(), cb_set);
#else
  const TextureScan r = scan_texture_handles(buf.data(), buf.size());
  (void)cb_set;
#endif
    std::printf("malformed=%d\n", r.malformed ? 1 : 0);
    std::printf("accesses=%u\n", r.accesses);
    std::printf("unknown=%u\n", r.unknown);
    std::printf("reason=%s\n", r.reason ? r.reason : "-");
    for (const auto &bw : r.refs)
      std::printf("ref=%u:0x%x\n", bw.first, bw.second);

    // modèle d'exécution si le module est assez sain pour être parcouru
    if (buf.size() >= 20 && buf.size() % 4 == 0) {
      std::vector<uint32_t> w(buf.size() / 4);
      std::memcpy(w.data(), buf.data(), buf.size());
      if (w[0] == 0x07230203u)
        std::printf("model=%s\n", model_of(w));
    }

    if (have_meta) {
#ifdef TEXSCAN_HAVE_MAP
      const TextureMap m = map_texture_scan(r, meta, tex_nonempty);
#else
      struct {
        bool precise = false, meta_match = false, missing_accesses = false;
        uint32_t tmask = 0; uint64_t smask = 0; const char *reason = nullptr;
      } m;
#endif
      std::printf("precise=%d\n", m.precise ? 1 : 0);
      std::printf("meta_match=%d\n", m.meta_match ? 1 : 0);
      std::printf("missing=%d\n", m.missing_accesses ? 1 : 0);
      std::printf("tmask=%x\n", m.tmask);
      std::printf("smask=%llx\n", (unsigned long long)m.smask);
      std::printf("mapreason=%s\n", m.reason ? m.reason : "-");
    }
    return 0;
  }
