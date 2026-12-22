// Exécution des listes de commandes NVN : suivi de l'état graphique, compteurs,
// et analyse d'une image (RECOMP_FRAME_STATS=N : chaque commande et chaque
// dessin de l'image N dans le journal). Le moteur de rendu Vulkan
// (vk_render.cpp) se branche sur ce suivi d'état.
#include "nvn_exec.h"
#include "vk_render.h"

#include <algorithm>
#include <chrono>
#ifdef _WIN32
#include <direct.h>
#else
#include "plat_linux.h"
#endif

namespace hos {
namespace nvn {

Table<ProgramInfo> g_prog;
Table<ViewInfo> g_view;
Table<SamplerInfo> g_samplerb, g_sampler;
Table<TexPool> g_texpool;
Table<SampPool> g_samppool;
std::mutex g_desc_lk;

namespace {

GfxState g_st;
std::mutex g_exec_lk;

const char *opname(OpType t) {
  static const char *n[] = {"BlendState",
                            "ChannelMaskState",
                            "ColorState",
                            "DepthStencilState",
                            "MultisampleState",
                            "PolygonState",
                            "VertexAttribState",
                            "VertexStreamState",
                            "StencilValueMask",
                            "StencilMask",
                            "StencilRef",
                            "BlendColor",
                            "PointSize",
                            "LineWidth",
                            "PolygonOffset",
                            "DepthClamp",
                            "PrimitiveRestart",
                            "AlphaRef",
                            "Viewport",
                            "Viewports",
                            "Scissor",
                            "Scissors",
                            "DepthRange",
                            "DepthRanges",
                            "RenderTargets",
                            "ClearColor",
                            "ClearDepthStencil",
                            "Program",
                            "UniformBuffer",
                            "UniformBuffers",
                            "StorageBuffer",
                            "StorageBuffers",
                            "Texture",
                            "Textures",
                            "Image",
                            "Images",
                            "TexturePool",
                            "SamplerPool",
                            "VertexBuffer",
                            "VertexBuffers",
                            "PushConstants",
                            "DrawArrays",
                            "DrawElements",
                            "DrawArraysInstanced",
                            "DrawElementsInstanced",
                            "DrawIndirect",
                            "Dispatch",
                            "DispatchIndirect",
                            "CopyBufferToTexture",
                            "CopyTextureToBuffer",
                            "CopyTextureToTexture",
                            "CopyBufferToBuffer",
                            "ClearBuffer",
                            "ClearTexture",
                            "UpdateUniformBuffer",
                            "Barrier",
                            "FenceSync",
                            "WaitSync",
                            "ReportCounter",
                            "ReportValue",
                            "RenderEnable",
                            "EvaluateDlss",
                            "SepTextures",
                            "SepSamplers"};
  size_t i = (size_t)t;
  return i < sizeof n / sizeof *n ? n[i] : "?";
}

std::string texdesc(uint64_t texobj) {
  if (!texobj)
    return "-";
  Tex t;
  if (!g_tex.find_key(texobj, &t))
    return "?";
  char b[96];
  snprintf(b, sizeof b, "%dx%d fmt %u", t.b.w, t.b.h, t.b.format);
  return b;
}

void log_draw(const GfxState &s, const Op &o, int idx) {
  ProgramInfo p;
  g_prog.find_key(s.program, &p);
  std::string st;
  for (auto &x : p.stages)
    st += std::to_string(x.stage) + ":" + x.hash + " ";
  HLOG("frame",
       "  #%d %s prim %llu n %llu | prog '%s' %s| rt0 %s (%d targets) | vp "
       "%d,%d %dx%d | ds %02x %02x %02x %02x %02x %02x %02x %02x poly %08x",
       idx, opname(o.t), (unsigned long long)o.a[0],
       (unsigned long long)(o.t == OpType::DrawArrays ? o.a[2] : o.a[2]),
       p.label.c_str(), st.c_str(), texdesc(s.rt[0]).c_str(), s.nrt, s.vp[0],
       s.vp[1], s.vp[2], s.vp[3], s.ds[0], s.ds[1], s.ds[2], s.ds[3], s.ds[4],
       s.ds[5], s.ds[6], s.ds[7], s.poly);
  for (int stg = 0; stg < 6; stg++) {
    std::string u, t;
    for (int k = 0; k < 32; k++)
      if (s.ubo[stg][k].addr) {
        char b[64];
        snprintf(b, sizeof b, " u%d=%llx+%llx", k,
                 (unsigned long long)s.ubo[stg][k].addr,
                 (unsigned long long)s.ubo[stg][k].size);
        u += b;
      }
    for (int k = 0; k < 64; k++)
      if (s.tex[stg][k]) {
        char b[48];
        snprintf(b, sizeof b, " t%d=%llx", k,
                 (unsigned long long)s.tex[stg][k]);
        t += b;
      }
    for (int k = 0; k < 64; k++)
      if (s.septex[stg][k]) {
        char b[48];
        snprintf(b, sizeof b, " st%d=%llx", k,
                 (unsigned long long)s.septex[stg][k]);
        t += b;
      }
    for (int k = 0; k < 64; k++)
      if (s.sepsamp[stg][k]) {
        char b[48];
        snprintf(b, sizeof b, " ss%d=%llx", k,
                 (unsigned long long)(s.sepsamp[stg][k] >> 20));
        t += b;
      }
    if (!u.empty() || !t.empty())
      HLOG("frame", "      stage %d:%s%s", stg, u.c_str(), t.c_str());
  }
  std::string va;
  for (int k = 0; k < s.nattr; k++) {
    uint32_t a = s.attribs[k];
    char b[48];
    snprintf(b, sizeof b, " a%d(fmt %u, stream %u, +%u)", k, a & 0x3ff,
             (a >> 10) & 0x1f, a >> 15);
    va += b;
  }
  for (int k = 0; k < s.nstream; k++) {
    char b[48];
    snprintf(b, sizeof b, " s%d(stride %u, vb %llx)", k, s.streams[k][0],
             (unsigned long long)s.vb[k].addr);
    va += b;
  }
  if (!va.empty())
    HLOG("frame", "      vertices:%s", va.c_str());
}

// Diagnostic (RECOMP_DRAW_DUMP=image:n) : écrit dans build/full/drawdump/ les
// tampons uniformes de l'étage des sommets, les 256 premiers sommets de chaque
// flux et les 256 premiers indices du n-ième dessin de l'image (pour recalculer
// le shader de sommets hors ligne).
void draw_dump(const GfxState &s, const Op &o, int nth) {
  _mkdir("drawdump");
  char p[160];
  snprintf(p, sizeof p, "drawdump/info_%d.txt", nth);
  FILE *f = fopen(p, "w");
  if (!f)
    return;
  ProgramInfo pi;
  g_prog.find_key(s.program, &pi);
  fprintf(f, "programme %s\n", pi.label.c_str());
  for (auto &x : pi.stages)
    fprintf(f, "étage %d %s\n", x.stage, x.hash.c_str());
  fprintf(f, "op %s a %llx %llx %llx %llx %llx %llx\n", opname(o.t),
          (unsigned long long)o.a[0], (unsigned long long)o.a[1],
          (unsigned long long)o.a[2], (unsigned long long)o.a[3],
          (unsigned long long)o.a[4], (unsigned long long)o.a[5]);
  fprintf(f, "viewport %d %d %d %d profondeur %g %g\n", s.vp[0], s.vp[1],
          s.vp[2], s.vp[3], s.dr[0], s.dr[1]);
  for (int k = 0; k < s.nattr; k++)
    fprintf(f, "attribut %d fmt %u flux %u décalage %u\n", k,
            s.attribs[k] & 0x3ff, (s.attribs[k] >> 10) & 0x1f,
            s.attribs[k] >> 15);
  for (int k = 0; k < s.nstream; k++) {
    fprintf(f, "flux %d pas %u div %u vb %llx taille %llx\n", k,
            s.streams[k][0], s.streams[k][1], (unsigned long long)s.vb[k].addr,
            (unsigned long long)s.vb[k].size);
    uint64_t n =
        std::min<uint64_t>(s.vb[k].size, (uint64_t)s.streams[k][0] * 256);
    if (s.vb[k].addr && n && mem_valid(s.vb[k].addr, n)) {
      snprintf(p, sizeof p, "drawdump/vb%d_%d.bin", k, nth);
      if (FILE *g = fopen(p, "wb"))
        fwrite(P<const void>(s.vb[k].addr), 1, n, g), fclose(g);
      snprintf(p, sizeof p, "drawdump/vb%d_%d", k, nth);
      vkr::gpu_peek(s.vb[k].addr, n, p);
    }
  }
  for (int stg = 0; stg < 2; stg++)
    for (int k = 0; k < 32; k++)
      if (s.ubo[stg][k].addr &&
          mem_valid(s.ubo[stg][k].addr,
                    std::min<uint64_t>(s.ubo[stg][k].size, 0x10000))) {
        fprintf(f, "ubo étage %d emplacement %d %llx taille %llx\n", stg, k,
                (unsigned long long)s.ubo[stg][k].addr,
                (unsigned long long)s.ubo[stg][k].size);
        snprintf(p, sizeof p, "drawdump/ubo%d_%d_%d.bin", stg, k, nth);
        if (FILE *g = fopen(p, "wb"))
          fwrite(P<const void>(s.ubo[stg][k].addr), 1,
                 std::min<uint64_t>(s.ubo[stg][k].size, 0x10000), g),
              fclose(g);
        snprintf(p, sizeof p, "drawdump/ubo%d_%d_%d", stg, k, nth);
        vkr::gpu_peek(s.ubo[stg][k].addr,
                      std::min<uint64_t>(s.ubo[stg][k].size, 0x10000), p);
      }
  if (o.t == OpType::DrawElements || o.t == OpType::DrawElementsInstanced) {
    uint64_t isz = (o.a[1] == 0 ? 1 : o.a[1] == 1 ? 2 : 4) * 256;
    if (o.a[3] && mem_valid(o.a[3], isz)) {
      snprintf(p, sizeof p, "drawdump/ib_%d.bin", nth);
      if (FILE *g = fopen(p, "wb"))
        fwrite(P<const void>(o.a[3]), 1, isz, g), fclose(g);
      snprintf(p, sizeof p, "drawdump/ib_%d", nth);
      vkr::gpu_peek(o.a[3], isz, p);
    }
  }
  fclose(f);
}

// Horodatage « GPU » des compteurs : même base que
// nvnDeviceGetCurrentTimestampInNanoseconds (horloge du jeu, compteur invité à
// 31,25 MHz) ; le moteur compare les deux pour régler sa cadence.
uint64_t gpu_ns() {
  return (uint64_t)((unsigned __int128)rt_cntvct() * 1000000000ull /
                    rt_cntfrq());
}

} // namespace

std::atomic<uint64_t> g_exec_ns{0};
std::atomic<uint64_t> g_op_ns[96],
    g_op_n[96]; // RECOMP_PERF : temps par type d'opération
void perf_report_ops() {
  std::vector<std::pair<uint64_t, int>> v;
  for (int i = 0; i < 96; i++)
    v.push_back({g_op_ns[i].load(), i});
  std::sort(v.rbegin(), v.rend());
  std::string o;
  for (int k = 0; k < 6 && v[k].first; k++) {
    char b[80];
    snprintf(b, sizeof b, " %s %.3f (%.0f)", opname((OpType)v[k].second),
             v[k].first / 120e6, g_op_n[v[k].second].load() / 120.0);
    o += b;
  }
  for (int i = 0; i < 96; i++)
    g_op_ns[i] = 0, g_op_n[i] = 0;
  HLOG("perf", "operations (ms/frame, count):%s", o.c_str());
}
void nvn_execute(const std::vector<Op> &ops, uint64_t frame_ord) {
  auto t_exec = std::chrono::steady_clock::now();
  struct Acc {
    std::chrono::steady_clock::time_point t;
    ~Acc() {
      g_exec_ns +=
          (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(
              std::chrono::steady_clock::now() - t)
              .count();
    }
  } acc{t_exec};
  // RECOMP_FRAME_STATS=N (image N) ou N+K (images N à N+K-1)
  static const long stats_frame =
      getenv("RECOMP_FRAME_STATS") ? atol(getenv("RECOMP_FRAME_STATS")) : -1;
  static const long stats_count = [] {
    const char *e = getenv("RECOMP_FRAME_STATS");
    const char *p = e ? strchr(e, '+') : nullptr;
    return p ? std::max(1L, atol(p + 1)) : 1L;
  }();
  std::lock_guard<std::mutex> lk(g_exec_lk);
  vkr::Phase ph_exec("translating and recording NVN commands");
  GfxState &s = g_st;
  bool log = stats_frame >= 0 && frame_ord >= (uint64_t)stats_frame &&
             frame_ord < (uint64_t)(stats_frame + stats_count);
  if (log)
    HLOG("frame", "--- submitting %zu commands (frame %llu)", ops.size(),
         (unsigned long long)frame_ord);
  // RECOMP_RT_SNAPSHOT=N : captures de toutes les soumissions de l'image N.
  // frame_ord est exact (attribution structurelle du fil GPU — voir
  // nvn_gpu.cpp) : la capture couvre précisément les passes de l'image
  // demandée, sans fuite inter-images ni gigue de comptage (revue agy, oracle
  // T10 ; avant, le compteur de présentations lu ici avançait sur le fil du jeu
  // en cours de soumission, étiquetant des images voisines du même numéro ou
  // scindant les passes d'une même image).
  static const char *rt_env = getenv("RECOMP_RT_SNAPSHOT");
  static const long rt_snap = rt_env ? atol(rt_env) : -1;
  static const long rt_count = rt_env && strchr(rt_env, '+')
                                   ? std::max(1L, atol(strchr(rt_env, '+') + 1))
                                   : 1L; // N+K
  vkr::note_submit_frame(
      frame_ord); // injections fenêtrées (RECOMP_MUTATE_WINDOW, T13) : même
                  // ordinal que les captures
  vkr::pin_submit_frame_tls(
      (long)frame_ord); // ce fil traduit les commandes de frame_ord : les hooks
                        // fenêtrés lisent l'ordinal de la frame traduite, pas
                        // l'instant mural
  // Génération de soumission §8.3 (oracle T5c) : une incrémentation par lot
  // Cmds exécuté sur ce fil GPU, avant pré-analyse ou exécution de la moindre
  // opération. Les présentations ne l'incrémentent pas ; meta.log rattache
  // chaque passe consommée au numéro rendu ici.
  (void)vkr::meta_begin_submission(frame_ord);
  const uint64_t snap_frame = frame_ord;
  const bool snap_sub = rt_snap >= 0 && snap_frame >= (uint64_t)rt_snap &&
                        snap_frame < (uint64_t)(rt_snap + rt_count);
  int idx = 0;
  static const bool perf = getenv("RECOMP_PERF") != nullptr;

  // RECOMP_BARRIER_ELIDE=1 (attaque du coût fixe par passe, inactif par défaut)
  // : pré-analyse du lot. Pour chaque op Barrier pendant qu'une passe
  // profondeur-seule est ouverte, balayage en avant dans le lot : si rien ne
  // vient lire une cible écrite, copier, calculer ou vider avant le prochain
  // changement de cibles (ou la fin du lot), la barrière ne commande rien que
  // l'ordre de rastérisation interne de la passe ne couvre déjà — vkr::barrier
  // ne fait alors rien du tout (la passe se poursuit, sans fin ni barrière,
  // donc sans les allers-retours de mémoire de tuiles qu'ils imposent).
  // Représentations : les cibles (s.rt/s.depth) sont des clés d'objets ; les
  // liaisons tex/img/septex sont des poignées NVN résolues en clés d'objet par
  // la table de pool (id = poignée & 0xfffff, comme dans bind_tex_id de
  // vk_render.cpp). La comparaison de cibles inclut niveau et couche de la vue
  // : deux passes sur des couches distinctes d'une même texture ne fusionnent
  // jamais. Limité aux passes profondeur-seule (nrt == 0) : surface de risque
  // minimale (pas de fusion, pas de couleur), cible = les cascades d'ombre
  // fragmentées par les barrières du jeu. Conservateur : toute liaison d'image
  // de stockage (insoluble en écriture), toute résolution de poignée
  // introuvable, tout calcul/copie/effacement de mémoire dans la fenêtre, toute
  // lecture de la cible profondeur — danger. Risque résiduel documenté : une
  // écriture de SSBO en passe graphique ne serait pas vue par le balayage —
  // aucun shader profondeur-seule n'en produit. RECOMP_ELIDE_LOG=N : journalise
  // chaque décision de la fenêtre de l'image N ([elide]).
  static const bool elide_barriers = getenv("RECOMP_BARRIER_ELIDE") != nullptr;
  static const long elide_log =
      getenv("RECOMP_ELIDE_LOG") ? atol(getenv("RECOMP_ELIDE_LOG")) : -1;
  std::vector<uint8_t> bar_elide;
  if (elide_barriers) {
    bar_elide.assign(ops.size() + 1, 0);
    const bool elog = elide_log >= 0 && (long)frame_ord == elide_log;
    // état simulé du flux : cibles courantes (clés + vues), pool de textures,
    // liaisons (poignées)
    uint64_t c_rt[8] = {}, c_depth = 0;
    uint32_t c_rt_level[8] = {}, c_rt_layer[8] = {}, c_dlevel = 0, c_dlayer = 0;
    int c_nrt = 0;
    uint64_t c_pool = s.texpool;
    uint64_t c_tex[6][64] = {}, c_img[6][64] = {}, c_sep[6][64] = {};
    memcpy(c_rt, s.rt, sizeof c_rt);
    memcpy(c_rt_level, s.rt_level, sizeof c_rt_level);
    memcpy(c_rt_layer, s.rt_layer, sizeof c_rt_layer);
    c_nrt = s.nrt;
    c_depth = s.depth;
    c_dlevel = s.depth_level;
    c_dlayer = s.depth_layer;
    memcpy(c_tex, s.tex, sizeof c_tex);
    memcpy(c_img, s.img, sizeof c_img);
    memcpy(c_sep, s.septex, sizeof c_sep);
    bool pass_open = false; // une passe ne franchit jamais une soumission :
                            // fermée à l'entrée du lot
    // cache de résolution poignée → clé d'objet, vidé au changement de pool
    // (les poignées se répètent massivement d'un dessin à l'autre)
    std::unordered_map<uint64_t, uint64_t> rcache;
    auto resolve = [&](uint64_t handle, uint64_t poolkey) -> uint64_t {
      if (!handle)
        return 0;
      auto it = rcache.find(handle);
      if (it != rcache.end())
        return it->second;
      const uint32_t tid = (uint32_t)(handle & 0xfffff);
      uint64_t key =
          UINT64_MAX; // insoluble : poignée absente du pool (conservateur)
      {
        std::lock_guard<std::mutex> dl(g_desc_lk);
        g_texpool.with_key(poolkey, [&](const TexPool &p) {
          auto pi = p.desc.find(tid);
          if (pi != p.desc.end())
            key = pi->second.tex;
        });
      }
      rcache[handle] = key;
      return key;
    };
    auto any_img = [&](uint64_t img[6][64]) {
      for (int st2 = 0; st2 < 6; st2++)
        for (int sl = 0; sl < 64; sl++)
          if (img[st2][sl])
            return true;
      return false;
    };
    for (size_t i = 0; i < ops.size(); i++) {
      const Op &o = ops[i];
      const uint64_t *a = o.a;
      switch (o.t) {
      case OpType::RenderTargets: {
        const uint64_t *b = (const uint64_t *)o.blob.data();
        const uint32_t *ll = o.blob.size() >= 8 * 2 * 9 + 8 * 9
                                 ? (const uint32_t *)(o.blob.data() + 8 * 2 * 9)
                                 : nullptr;
        c_nrt = 0;
        for (int k = 0; k < 8; k++) {
          c_rt[k] = obj_key(b[k]);
          c_rt_level[k] = ll ? ll[2 * k] : 0;
          c_rt_layer[k] = ll ? ll[2 * k + 1] : 0;
          if (b[k])
            c_nrt = k + 1;
        }
        c_depth = obj_key(b[8]);
        c_dlevel = ll ? ll[16] : 0;
        c_dlayer = ll ? ll[17] : 0;
        pass_open = false;
        break;
      }
      case OpType::DrawArrays:
      case OpType::DrawArraysInstanced:
      case OpType::DrawElements:
      case OpType::DrawElementsInstanced:
      case OpType::DrawIndirect:
      case OpType::ClearColor:
      case OpType::ClearDepthStencil:
        if (c_depth || c_nrt)
          pass_open = true;
        break;
      case OpType::TexturePool:
        c_pool = a[0];
        rcache.clear();
        break;
      case OpType::Texture:
        if (a[0] < 6 && a[1] < 64)
          c_tex[a[0]][a[1]] = a[2];
        break;
      case OpType::Textures:
        for (uint64_t k = 0; k < a[2] && a[0] < 6 && a[1] + k < 64 &&
                             8 * (k + 1) <= o.blob.size();
             k++)
          c_tex[a[0]][a[1] + k] = ((const uint64_t *)o.blob.data())[k];
        break;
      case OpType::Image:
        if (a[0] < 6 && a[1] < 64)
          c_img[a[0]][a[1]] = a[2];
        break;
      case OpType::Images:
        for (uint64_t k = 0; k < a[2] && a[0] < 6 && a[1] + k < 64 &&
                             8 * (k + 1) <= o.blob.size();
             k++)
          c_img[a[0]][a[1] + k] = ((const uint64_t *)o.blob.data())[k];
        break;
      case OpType::SepTextures:
        for (uint64_t k = 0; k < a[2] && a[0] < 6 && a[1] + k < 64 &&
                             8 * (k + 1) <= o.blob.size();
             k++)
          c_sep[a[0]][a[1] + k] = ((const uint64_t *)o.blob.data())[k];
        break;
      case OpType::Dispatch:
      case OpType::DispatchIndirect:
      case OpType::CopyBufferToTexture:
      case OpType::CopyTextureToBuffer:
      case OpType::CopyTextureToTexture:
      case OpType::CopyBufferToBuffer:
      case OpType::ClearBuffer:
      case OpType::ClearTexture:
      case OpType::FenceSync:
        pass_open = false;
        break;
      case OpType::Barrier: {
        if (!pass_open || c_nrt != 0 || !c_depth) {
          if (elog)
            HLOG("elide",
                 "op %zu: non (pas de passe profondeur-seule ouverte : open %d "
                 "nrt %d depth %llx)",
                 i, (int)pass_open, c_nrt, (unsigned long long)c_depth);
          break;
        }
        if (any_img(c_img)) {
          if (elog)
            HLOG("elide",
                 "op %zu: non (liaisons d'images de stockage actives avant la "
                 "barrière)",
                 i);
          break;
        }
        // balayage en avant : danger si une lecture d'une cible, un calcul, une
        // copie ou une liaison insoluble intervient avant la fin de la fenêtre
        // (changement de cibles, vidage ou fin du lot)
        uint64_t f_tex[6][64], f_img[6][64], f_sep[6][64];
        memcpy(f_tex, c_tex, sizeof f_tex);
        memcpy(f_img, c_img, sizeof f_img);
        memcpy(f_sep, c_sep, sizeof f_sep);
        uint64_t f_pool = c_pool;
        std::unordered_map<uint64_t, uint64_t> fcache;
        auto fresolve = [&](uint64_t handle) -> uint64_t {
          if (!handle)
            return 0;
          auto it = fcache.find(handle);
          if (it != fcache.end())
            return it->second;
          const uint32_t tid = (uint32_t)(handle & 0xfffff);
          uint64_t key = UINT64_MAX;
          {
            std::lock_guard<std::mutex> dl(g_desc_lk);
            g_texpool.with_key(f_pool, [&](const TexPool &p) {
              auto pi = p.desc.find(tid);
              if (pi != p.desc.end())
                key = pi->second.tex;
            });
          }
          fcache[handle] = key;
          return key;
        };
        bool hazard = false, stop = false;
        const char *why_not = nullptr;
        size_t j = i + 1;
        for (; j < ops.size() && !stop && !hazard; j++) {
          const Op &q = ops[j];
          const uint64_t *qa = q.a;
          switch (q.t) {
          case OpType::RenderTargets: {
            const uint64_t *b = (const uint64_t *)q.blob.data();
            const uint32_t *ll =
                q.blob.size() >= 8 * 2 * 9 + 8 * 9
                    ? (const uint32_t *)(q.blob.data() + 8 * 2 * 9)
                    : nullptr;
            bool same = obj_key(b[8]) == c_depth &&
                        (ll ? ll[16] : 0) == c_dlevel &&
                        (ll ? ll[17] : 0) == c_dlayer;
            if (same)
              for (int k = 0; k < 8; k++)
                if (obj_key(b[k]) != 0) {
                  same = false;
                  break;
                } // passe profondeur-seule : aucune cible couleur
            if (!same)
              stop = true; // les cibles changent : la passe finit là de toute
                           // façon
            break;
          }
          case OpType::DrawArrays:
          case OpType::DrawArraysInstanced:
          case OpType::DrawElements:
          case OpType::DrawElementsInstanced:
          case OpType::DrawIndirect: {
            for (int st2 = 0; st2 < 6 && !hazard; st2++)
              for (int sl = 0; sl < 64; sl++) {
                if (f_tex[st2][sl] && fresolve(f_tex[st2][sl]) != 0) {
                  const uint64_t k2 = fresolve(f_tex[st2][sl]);
                  if (k2 == c_depth) {
                    hazard = true;
                    why_not = "lecture de la cible (texture)";
                    break;
                  }
                  if (k2 == UINT64_MAX) {
                    hazard = true;
                    why_not = "poignée de texture insoluble";
                    break;
                  }
                }
                if (f_sep[st2][sl]) {
                  const uint64_t k2 = fresolve(f_sep[st2][sl]);
                  if (k2 == c_depth) {
                    hazard = true;
                    why_not = "lecture de la cible (texture séparée)";
                    break;
                  }
                  if (k2 == UINT64_MAX) {
                    hazard = true;
                    why_not = "poignée séparée insoluble";
                    break;
                  }
                }
                if (f_img[st2][sl]) {
                  hazard = true;
                  why_not = "liaison d'image de stockage";
                  break;
                }
              }
            break;
          }
          case OpType::TexturePool:
            f_pool = qa[0];
            fcache.clear();
            break;
          case OpType::Texture:
            if (qa[0] < 6 && qa[1] < 64)
              f_tex[qa[0]][qa[1]] = qa[2];
            break;
          case OpType::Textures:
            for (uint64_t k = 0; k < qa[2] && qa[0] < 6 && qa[1] + k < 64 &&
                                 8 * (k + 1) <= q.blob.size();
                 k++)
              f_tex[qa[0]][qa[1] + k] = ((const uint64_t *)q.blob.data())[k];
            break;
          case OpType::Image:
            if (qa[0] < 6 && qa[1] < 64)
              f_img[qa[0]][qa[1]] = qa[2];
            break;
          case OpType::Images:
            for (uint64_t k = 0; k < qa[2] && qa[0] < 6 && qa[1] + k < 64 &&
                                 8 * (k + 1) <= q.blob.size();
                 k++)
              f_img[qa[0]][qa[1] + k] = ((const uint64_t *)q.blob.data())[k];
            break;
          case OpType::SepTextures:
            for (uint64_t k = 0; k < qa[2] && qa[0] < 6 && qa[1] + k < 64 &&
                                 8 * (k + 1) <= q.blob.size();
                 k++)
              f_sep[qa[0]][qa[1] + k] = ((const uint64_t *)q.blob.data())[k];
            break;
          case OpType::Dispatch:
          case OpType::DispatchIndirect:
            hazard = true;
            why_not = "calcul";
            break;
          case OpType::CopyBufferToTexture:
          case OpType::CopyTextureToBuffer:
          case OpType::CopyTextureToTexture:
          case OpType::CopyBufferToBuffer:
          case OpType::ClearBuffer:
          case OpType::ClearTexture:
          case OpType::UpdateUniformBuffer:
            hazard = true;
            why_not = "copie/effacement mémoire";
            break;
          case OpType::ReportCounter:
          case OpType::ReportValue:
            hazard = true;
            why_not = "compteur";
            break;
          case OpType::FenceSync:
          case OpType::WaitSync:
            stop = true; // fin de soumission / synchronisation : fin de fenêtre
            break;
          default:
            break; // état sans effet mémoire, dessins couverts, effacements de
                   // cibles : sûrs
          }
        }
        if (!hazard) {
          bar_elide[i] = 1;
          if (elog)
            HLOG("elide",
                 "op %zu: OUI depth %llx niv %u couche %u (fenêtre %zu ops%s)",
                 i, (unsigned long long)c_depth, c_dlevel, c_dlayer, j - i - 1,
                 stop ? ", fin de fenêtre" : ", fin du lot");
        } else if (elog)
          HLOG("elide", "op %zu: non (%s, op %zu)", i, why_not ? why_not : "?",
               j);
        break;
      }
      default:
        break;
      }
    }
  }

  for (const Op &o : ops) {
    idx++;
    auto t_op = perf ? std::chrono::steady_clock::now()
                     : std::chrono::steady_clock::time_point{};
    struct OpAcc {
      bool on;
      OpType t;
      std::chrono::steady_clock::time_point t0;
      ~OpAcc() {
        if (on) {
          g_op_ns[(int)t % 96] +=
              (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(
                  std::chrono::steady_clock::now() - t0)
                  .count();
          g_op_n[(int)t % 96]++;
        }
      }
    } opacc{perf, o.t, t_op};
    const uint64_t *a = o.a;
    switch (o.t) {
    case OpType::RenderTargets: {
      if (snap_sub) { // cibles de la passe qui se termine
        static int nsub = 0;
        static const void *last_ops = nullptr;
        if (last_ops != (const void *)&ops)
          last_ops = &ops, nsub++;
        for (int i = 0; i < s.nrt && i < 8; i++)
          if (s.rt[i]) {
            char lab[32];
            snprintf(lab, sizeof lab, "s%02d_op%d_rt%d", nsub, idx, i);
            vkr::capture(s.rt[i], snap_frame, lab);
          }
        if (s.depth) {
          char lab[32];
          snprintf(lab, sizeof lab, "s%02d_op%d_prof", nsub, idx);
          vkr::capture(s.depth, snap_frame, lab);
        }
      }
      const uint64_t *b = (const uint64_t *)o.blob.data();
      const uint32_t *ll = o.blob.size() >= 8 * 2 * 9 + 8 * 9
                               ? (const uint32_t *)(o.blob.data() + 8 * 2 * 9)
                               : nullptr;
      s.nrt = 0;
      for (int i = 0; i < 8; i++) {
        s.rt[i] = obj_key(b[i]);
        s.rt_view[i] = b[9 + i];
        s.rt_level[i] = ll ? ll[2 * i] : 0;
        s.rt_layer[i] = ll ? ll[2 * i + 1] : 0;
        if (b[i])
          s.nrt = i + 1;
      }
      s.depth = obj_key(b[8]);
      s.depth_view = b[17];
      s.depth_level = ll ? ll[16] : 0;
      s.depth_layer = ll ? ll[17] : 0;
      break;
    }
    case OpType::ClearColor: {
      int i = (int)a[0];
      if (i >= 0 && i < 8 && s.rt[i] && o.blob.size() >= 16) {
        std::lock_guard<std::mutex> tl(g_tex.m);
        auto it = g_tex.map.find(s.rt[i]);
        if (it != g_tex.map.end())
          memcpy(it->second.clear, o.blob.data(), 16);
      }
      if (i >= 0 && i < 8 && o.blob.size() >= 16) {
        vkr::DrawCall d;
        d.kind = vkr::DrawCall::ClearColor;
        d.st = &s;
        d.index = i;
        memcpy(d.color, o.blob.data(), 16);
        vkr::draw(d);
      }
      break;
    }
    case OpType::Viewport:
      for (int k = 0; k < 4; k++)
        s.vp[k] = (int)a[k];
      break;
    case OpType::Scissor:
      for (int k = 0; k < 4; k++)
        s.sc[k] = (int)a[k];
      break;
    case OpType::DepthRange:
      s.dr[0] = o.f[0], s.dr[1] = o.f[1];
      break;
    case OpType::BlendState:
      if (o.blob.size() >= 8)
        memcpy(s.blend[o.blob[0] & 7], o.blob.data(), 8);
      break;
    case OpType::ChannelMaskState:
      if (o.blob.size() >= 4)
        memcpy(&s.chmask, o.blob.data(), 4);
      break;
    case OpType::ColorState:
      if (o.blob.size() >= 4)
        memcpy(&s.color, o.blob.data(), 4);
      break;
    case OpType::DepthStencilState:
      if (o.blob.size() >= 8)
        memcpy(s.ds, o.blob.data(), 8);
      break;
    case OpType::MultisampleState:
      if (o.blob.size() >= 4)
        memcpy(s.ms, o.blob.data(), 4);
      break;
    case OpType::PolygonState:
      if (o.blob.size() >= 4)
        memcpy(&s.poly, o.blob.data(), 4);
      break;
    case OpType::VertexAttribState:
      s.nattr = (int)std::min<uint64_t>(a[0], 32);
      if (o.blob.size() >= 4u * s.nattr)
        memcpy(s.attribs, o.blob.data(), 4 * s.nattr);
      break;
    case OpType::VertexStreamState:
      s.nstream = (int)std::min<uint64_t>(a[0], 32);
      if (o.blob.size() >= 8u * s.nstream)
        memcpy(s.streams, o.blob.data(), 8 * s.nstream);
      break;
    case OpType::VertexBuffer:
      if (a[0] < 32)
        s.vb[a[0]] = {a[1], a[2]};
      break;
    case OpType::VertexBuffers:
      for (uint64_t k = 0;
           k < a[1] && a[0] + k < 32 && 16 * (k + 1) <= o.blob.size(); k++)
        s.vb[a[0] + k] = {((const uint64_t *)o.blob.data())[2 * k],
                          ((const uint64_t *)o.blob.data())[2 * k + 1]};
      break;
    case OpType::Program:
      s.program = a[0];
      break;
    case OpType::UniformBuffer:
      if (a[0] < 6 && a[1] < 32)
        s.ubo[a[0]][a[1]] = {a[2], a[3]};
      break;
    case OpType::UniformBuffers:
      for (uint64_t k = 0; k < a[2] && a[0] < 6 && a[1] + k < 32 &&
                           16 * (k + 1) <= o.blob.size();
           k++)
        s.ubo[a[0]][a[1] + k] = {((const uint64_t *)o.blob.data())[2 * k],
                                 ((const uint64_t *)o.blob.data())[2 * k + 1]};
      break;
    case OpType::StorageBuffer:
      if (a[0] < 6 && a[1] < 32)
        s.ssbo[a[0]][a[1]] = {a[2], a[3]};
      break;
    case OpType::PushConstants:
      if (a[6] < sizeof s.pushc && !o.blob.empty())
        memcpy(s.pushc + a[6], o.blob.data(),
               std::min<size_t>(o.blob.size(), sizeof s.pushc - a[6]));
      break;
    case OpType::StorageBuffers:
      for (uint64_t k = 0; k < a[2] && a[0] < 6 && a[1] + k < 32 &&
                           16 * (k + 1) <= o.blob.size();
           k++)
        s.ssbo[a[0]][a[1] + k] = {((const uint64_t *)o.blob.data())[2 * k],
                                  ((const uint64_t *)o.blob.data())[2 * k + 1]};
      break;
    case OpType::Texture:
      if (a[0] < 6 && a[1] < 64)
        s.tex[a[0]][a[1]] = a[2];
      break;
    case OpType::Textures:
      for (uint64_t k = 0; k < a[2] && a[0] < 6 && a[1] + k < 64 &&
                           8 * (k + 1) <= o.blob.size();
           k++)
        s.tex[a[0]][a[1] + k] = ((const uint64_t *)o.blob.data())[k];
      break;
    case OpType::Image:
      if (a[0] < 6 && a[1] < 64)
        s.img[a[0]][a[1]] = a[2];
      break;
    case OpType::TexturePool:
      s.texpool = a[0];
      break;
    case OpType::SepTextures: // (étage, premier, nombre) + poignées
      for (uint64_t k = 0; k < a[2] && a[0] < 6 && a[1] + k < 64 &&
                           8 * (k + 1) <= o.blob.size();
           k++)
        s.septex[a[0]][a[1] + k] = ((const uint64_t *)o.blob.data())[k];
      break;
    case OpType::SepSamplers:
      for (uint64_t k = 0; k < a[2] && a[0] < 6 && a[1] + k < 64 &&
                           8 * (k + 1) <= o.blob.size();
           k++)
        s.sepsamp[a[0]][a[1] + k] = ((const uint64_t *)o.blob.data())[k];
      break;
    case OpType::Images: // (étage, premier, nombre) + poignées
      for (uint64_t k = 0; k < a[2] && a[0] < 6 && a[1] + k < 64 &&
                           8 * (k + 1) <= o.blob.size();
           k++)
        s.img[a[0]][a[1] + k] = ((const uint64_t *)o.blob.data())[k];
      break;
    case OpType::Dispatch:
      vkr::dispatch(s, (uint32_t)a[0], (uint32_t)a[1], (uint32_t)a[2]);
      break;
    case OpType::StencilRef:
      s.stencil_ref = (uint32_t)a[1];
      break;
    case OpType::StencilValueMask:
      s.stencil_vmask = (uint32_t)a[1];
      break;
    case OpType::StencilMask:
      s.stencil_wmask = (uint32_t)a[1];
      break;
    case OpType::BlendColor:
      if (o.blob.size() >= 16)
        memcpy(s.blend_color, o.blob.data(), 16);
      break;
    case OpType::PolygonOffset:
      s.poly_offset[0] = o.f[0], s.poly_offset[1] = o.f[1],
      s.poly_offset[2] = o.f[2];
      break;
    case OpType::Barrier:
      vkr::barrier(!bar_elide.empty() && (size_t)(idx - 1) < bar_elide.size() &&
                   bar_elide[idx - 1] != 0);
      break;
    case OpType::FenceSync: { // (sync, condition, flags) : signalé quand le GPU
                              // a fini le travail précédent
      // soumission sans attente : le sync est signalé par le fil de complétion
      // (vk_render.cpp)
      const uint64_t v = vkr::flush_async();
      if (a[0]) {
        const uint64_t sy = a[0];
        if (g_svc_timing.load(std::memory_order_relaxed))
          HLOG("gsync", "embedded FenceSync sync %llx flush serial %llu",
               (unsigned long long)sy, (unsigned long long)v);
        vkr::when_done(v, [sy] { sync_fence_executed(sy); });
      }
      break;
    }
    case OpType::WaitSync: // (sync) : attente bornée (le signal peut venir du
                           // processeur)
      if (a[0])
        sync_wait(a[0], 50000000);
      break;
    case OpType::DrawArrays:
    case OpType::DrawArraysInstanced: {
      vkr::DrawCall d;
      d.kind = vkr::DrawCall::Arrays;
      d.st = &s;
      d.prim = a[0], d.first = (uint32_t)a[1], d.count = (uint32_t)a[2];
      if (o.t == OpType::DrawArraysInstanced)
        d.base_instance = (uint32_t)a[3], d.instances = (uint32_t)a[4];
      vkr::draw(d);
      break;
    }
    case OpType::DrawElements:
    case OpType::DrawElementsInstanced: {
      { // RECOMP_DRAW_DUMP=image:n : vidage du n-ième dessin indexé de l'image
        static const char *dd = getenv("RECOMP_DRAW_DUMP");
        static long dd_frame = dd ? atol(dd) : -1,
                    dd_n =
                        dd && strchr(dd, ':') ? atol(strchr(dd, ':') + 1) : 0;
        static long count = 0;
        static uint64_t cur_frame = ~0ull;
        if (dd_frame >= 0 && frame_ord == (uint64_t)dd_frame) {
          if (cur_frame != frame_ord)
            cur_frame = frame_ord, count = 0;
          if (count++ == dd_n)
            draw_dump(s, o, (int)dd_n);
        }
      }
      vkr::DrawCall d;
      d.kind = vkr::DrawCall::Elements;
      d.st = &s;
      d.prim = a[0], d.index_type = (uint32_t)a[1], d.count = (uint32_t)a[2],
      d.index_addr = a[3];
      d.base_vertex = (int32_t)a[4];
      if (o.t == OpType::DrawElementsInstanced)
        d.base_instance = (uint32_t)a[5], d.instances = (uint32_t)a[6];
      vkr::draw(d);
      break;
    }
    case OpType::ClearDepthStencil: { // (profondeur s0, masque profondeur,
                                      // stencil, masque stencil)
      vkr::DrawCall d;
      d.kind = vkr::DrawCall::ClearDepth;
      d.st = &s;
      d.depth = o.f[0], d.depth_mask = a[0] != 0, d.stencil = (int)a[1],
      d.stencil_mask = (uint32_t)a[2];
      vkr::draw(d);
      break;
    }
    case OpType::SamplerPool:
      s.samppool = a[0];
      break;
    case OpType::ReportCounter: // (type, adresse) : { u64 compteur, u64
                                // horodatage }
    {
      static const long tl =
          getenv("RECOMP_TS_LOG") ? atol(getenv("RECOMP_TS_LOG")) : 0;
      if (tl && frame_ord >= (uint64_t)tl && frame_ord < (uint64_t)tl + 4)
        HLOG("ts", "  ReportCounter type %llu → %llx at %.3f ms",
             (unsigned long long)a[0], (unsigned long long)a[1],
             gpu_ns() / 1e6);
    }
      if (a[1] && mem_valid(a[1], 16)) {
        auto *report = P<uint64_t>(a[1]);
        report[0] = 0;
        report[1] = gpu_ns();
      }
      break;
    case OpType::ReportValue: // (adresse, valeur 32 bits)
      if (a[0] && mem_valid(a[0], 4))
        *P<uint32_t>(a[0]) = (uint32_t)a[1];
      break;
    case OpType::CopyBufferToTexture: // (src, dst, dstView, region, flags) ;
                                      // région dans le blob
    case OpType::ClearTexture: { // (dst, dstView, region, color, mask) ; région
                                 // + couleur dans le blob
      const bool copy = o.t == OpType::CopyBufferToTexture;
      if (o.blob.size() >= (copy ? 40u : 56u)) {
        int32_t r[6];
        memcpy(r, o.blob.data(), 24);
        uint32_t ll[2]; // niveau et couche de la vue, lus à l'enregistrement
        memcpy(ll, o.blob.data() + (copy ? 24 : 40), 8);
        uint64_t key; // clé de la texture, lue à l'enregistrement
        memcpy(&key, o.blob.data() + (copy ? 32 : 48), 8);
        if (key && copy) {
          vkr::copy_buffer_to_texture(a[0], key, ll[0], ll[1], r);
        } else if (key) {
          float c[4];
          memcpy(c, o.blob.data() + 24, 16);
          vkr::clear_texture(key, ll[0], ll[1], r, c);
        }
      }
      break;
    }
    case OpType::CopyTextureToTexture: // blob : régions, niveaux / couches,
                                       // clés (nvn_cmd.cpp)
      if (o.blob.size() >= 80) {
        int32_t rs[6], rd[6];
        uint32_t ls[2], ld[2];
        uint64_t ks, kd;
        memcpy(rs, o.blob.data(), 24);
        memcpy(rd, o.blob.data() + 24, 24);
        memcpy(ls, o.blob.data() + 48, 8);
        memcpy(ld, o.blob.data() + 56, 8);
        memcpy(&ks, o.blob.data() + 64, 8);
        memcpy(&kd, o.blob.data() + 72, 8);
        if (ks && kd)
          vkr::copy_texture_to_texture(ks, ls[0], ls[1], rs, kd, ld[0], ld[1],
                                       rd, (uint32_t)a[6]);
      }
      break;
    case OpType::CopyBufferToBuffer: // (src, dst, size) : les deux adresses
                                     // sont dans la mémoire invitée
      // dans l'ordre du GPU (après les calculs qui écrivent la source) ;
      // processeur à défaut
      if (a[0] && a[1] && a[2] && mem_valid(a[0], a[2]) &&
          mem_valid(a[1], a[2])) {
        static const bool cpu_copy =
            getenv("RECOMP_CPU_BUFFER_COPY") != nullptr; // ancien comportement
        if (cpu_copy || !vkr::copy_buffer(a[0], a[1], a[2]))
          memmove(P<void>(a[1]), P<const void>(a[0]), a[2]);
      }
      break;
    case OpType::ClearBuffer: // (addr, size, value u32)
      if (a[0] && a[1] && mem_valid(a[0], a[1]))
        for (uint64_t k = 0; k + 4 <= a[1]; k += 4)
          *P<uint32_t>(a[0] + k) = (uint32_t)a[2];
      break;
    case OpType::UpdateUniformBuffer: { // (addr, size, offset, dataSize, data)
      static int nlog = 0;
      if (nlog++ < 8)
        HLOG("nvn",
             "UpdateUniformBuffer 0x%llx (size 0x%llx) + 0x%llx: %zu bytes",
             (unsigned long long)a[0], (unsigned long long)a[1],
             (unsigned long long)a[2], o.blob.size());
      if (a[0] && !o.blob.empty() && a[2] + o.blob.size() <= a[1] &&
          mem_valid(a[0] + a[2], o.blob.size()))
        memcpy(P<void>(a[0] + a[2]), o.blob.data(), o.blob.size());
      break;
    }
    case OpType::CopyTextureToBuffer: { // (src, srcView, region, dst, flags) :
                                        // PAS exécutée ; notée (diagnostic)
      static int nctb = 0;
      if (nctb++ < 60) {
        int32_t r[6] = {};
        if (o.blob.size() >= 24)
          memcpy(r, o.blob.data(), 24);
        HLOG("nvn",
             "CopyTextureToBuffer NOT EXECUTED (frame %llu): texture %llx view "
             "%llx -> buffer 0x%llx, region "
             "%d,%d,%d %dx%dx%d, flags %llx",
             (unsigned long long)frame_ord, (unsigned long long)a[0],
             (unsigned long long)a[1], (unsigned long long)a[3], r[0], r[1],
             r[2], r[3], r[4], r[5], (unsigned long long)a[4]);
      }
      break;
    }
    default:
      break;
    }
    if (log) {
      switch (o.t) {
      case OpType::DrawArrays:
      case OpType::DrawElements:
      case OpType::DrawArraysInstanced:
      case OpType::DrawElementsInstanced:
      case OpType::DrawIndirect:
      case OpType::Dispatch:
        log_draw(s, o, idx);
        break;
      case OpType::RenderTargets:
        HLOG("frame", "  #%d targets: %s | %s | %s, depth %s", idx,
             texdesc(s.rt[0]).c_str(), texdesc(s.rt[1]).c_str(),
             texdesc(s.rt[2]).c_str(), texdesc(s.depth).c_str());
        break;
      case OpType::SepTextures:
      case OpType::SepSamplers: {
        std::string v;
        for (size_t k = 0; k < o.blob.size() / 8 && k < 16; k++) {
          char b[24];
          snprintf(b, sizeof b, " %llx",
                   (unsigned long long)((const uint64_t *)o.blob.data())[k]);
          v += b;
        }
        HLOG("frame", "  #%d %s stage %llu, first %llu, count %llu:%s", idx,
             opname(o.t), (unsigned long long)a[0], (unsigned long long)a[1],
             (unsigned long long)a[2], v.c_str());
        break;
      }
      case OpType::Texture:
      case OpType::UniformBuffer:
      case OpType::Program:
      case OpType::BlendState:
      case OpType::VertexAttribState:
      case OpType::VertexStreamState:
      case OpType::VertexBuffers:
      case OpType::ColorState:
      case OpType::ChannelMaskState:
      case OpType::DepthStencilState:
      case OpType::PolygonState:
      case OpType::Viewport:
      case OpType::Scissor:
        break;                   // résumés dans les dessins
      case OpType::ClearColor: { // valeurs réelles (copiées dans le blob)
        float c[4] = {};
        if (o.blob.size() >= 16)
          memcpy(c, o.blob.data(), 16);
        HLOG("frame",
             "  #%d ClearColor target %llu mask %llx color %g %g %g %g", idx,
             (unsigned long long)a[0], (unsigned long long)a[2], c[0], c[1],
             c[2], c[3]);
        break;
      }
      default:
        HLOG("frame", "  #%d %s (%llx %llx %llx %llx) f %g %g %g %g, %zu bytes",
             idx, opname(o.t), (unsigned long long)a[0],
             (unsigned long long)a[1], (unsigned long long)a[2],
             (unsigned long long)a[3], o.f[0], o.f[1], o.f[2], o.f[3],
             o.blob.size());
      }
    }
  }
  // RECOMP_FLUSH_SUBMIT=1 : le GPU exécute chaque soumission du jeu avant que
  // celle-ci ne rende la main (diagnostic des courses entre écritures du
  // processeur et lectures différées du GPU)
  static const bool flush_submit = getenv("RECOMP_FLUSH_SUBMIT") != nullptr;
  if (flush_submit)
    vkr::flush();
}

// Pré-balayage des lots Cmds (revue agy) : instantané de g_st sous g_exec_lk,
// puis précompilation hors verrou. gpu_thread est le seul écrivain de g_st : il
// ne change pas pendant precompile_ops, et relâcher g_exec_lk évite toute
// imbrication de verrous (precompile_ops prend g_vk_lk).
size_t
nvn_precompile_batch(const std::vector<const std::vector<Op> *> &batches) {
  vkr::PsoState ps;
  {
    std::lock_guard<std::mutex> lk(g_exec_lk);
    static_assert(sizeof(ps.blend) == sizeof(g_st.blend),
                  "PsoState blend mismatch");
    for (int i = 0; i < 8; i++)
      ps.rt[i] = g_st.rt[i];
    ps.depth = g_st.depth;
    ps.program = g_st.program;
    ps.nrt = g_st.nrt;
    memcpy(ps.blend, g_st.blend, sizeof ps.blend);
    ps.chmask = g_st.chmask, ps.color = g_st.color, ps.poly = g_st.poly;
    memcpy(ps.ds, g_st.ds, sizeof ps.ds);
    memcpy(ps.ms, g_st.ms, sizeof ps.ms);
    memcpy(ps.attribs, g_st.attribs, sizeof ps.attribs);
    ps.nattr = g_st.nattr;
    memcpy(ps.streams, g_st.streams, sizeof ps.streams);
    ps.nstream = g_st.nstream;
  }
  return vkr::precompile_ops(batches, ps);
}

} // namespace nvn
} // namespace hos
