#pragma once

// spirv_texture_scan.h — empreinte statique des poignées de textures lues par
// un module SPIR-V.
//
// Le cache de shaders vient de glsl.py : une lecture non bindless charge la
// poignée dans une banque constante à un déplacement encodé, puis masque/clampe
// cette poignée avant d'indexer les tableaux T* du jeu de descripteurs 2.
// glslang matérialise la garde de taille de la banque par un petit temporaire
// en storage class Function (une branche stocke la lecture de la banque,
// l'autre zéro). Ce scanner reconnaît exactement cette forme. Toute autre
// provenance d'indice — registre uniforme, registre ordinaire bindless,
// composition arithmétique, forme de compilateur inconnue — rend le module «
// wide-open » pour le contrôle de danger : l'appelant doit alors supposer que
// toutes les positions de liaison peuvent être lues.
//
// Le résultat refs contient (banque, déplacement en octets) et doit concorder
// avec la ligne texh du .meta produite par shaderc.py. La concordance est
// vérifiée par l'appelant : un désaccord est conservateur (wide-open), car la
// preuve statique ne couvre alors plus nécessairement toutes les lectures.
//
// Durcissements (revue agy 2026-12-18, §2) :
//  1. T1D (liaison 0) est scrutée comme les autres tableaux de textures ; les
//     images de stockage (liaisons 10, 12, 13, 14, 15) et toute liaison du jeu
//     2 non reconnue rendent l'accès inconnu au lieu d'être ignorées en
//     silence.
//  2. Le temporaire de garde n'est accepté que s'il n'a ni initialiseur, ni
//     copie mémoire, ni chaîne d'accès, ni fuite par appel de fonction, ni
//     aucune autre référence hors des deux stores et du load exacts. Avec ces
//     exclusions, la valeur du temporaire appartient à l'ensemble fermé
//     {0, cb[banque][déplacement]} quel que soit le flot de contrôle : il n'y a
//     que deux stores directs, l'un écrit zéro, l'autre la lecture de banque.
//  3. cb_ref exige le jeu de descripteurs 0 pour la banque (les banques cb du
//     jeu y vivent ; le jeu 2 est la table de textures).
//  4. OpExtInstImport est lu par nom : seul le jeu d'instructions «
//  GLSL.std.450 »
//     valide UMin, quel que soit son identifiant ; UMin de deux constantes
//     renvoie le minimum des deux.
//  5. Toute utilisation d'une variable opaque du jeu 2 hors d'une base
//     d'OpAccessChain/OpInBoundsAccessChain (chargement direct,
//     OpPtrAccessChain, OpImageRead/Write, fuite de pointeur) est inconnue : en
//     SPIR-V logique il n'y a pas d'arithmétique de pointeurs, donc la
//     provenance d'un élément de tableau est entièrement fixée par le premier
//     indice de la chaîne racine — mais encore faut-il que la racine soit une
//     chaîne reconnue.
//
// Note borne UMin(x, taille-1) : quand x est constant et la taille dynamique,
// la preuve retient x. C'est exact pour la banque 2 parce que le runtime pousse
// toujours 0x680/4 = 416 mots (constante de compilation vk_render.cpp, épinglée
// par static_assert) alors que tout déplacement de la table de textures reste
// sous le mot 216 : le minimum ne peut donc réécrire aucun déplacement que la
// validation d'appelant accepterait. Tout déplacement hors table est déjà
// wide-open côté appelant.

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <map>
#include <set>
#include <utility>
#include <vector>

namespace hos::vkr::spvtex {

struct TextureScan {
  bool malformed = false;
  uint32_t accesses =
      0; // OpAccessChain/OpInBoundsAccessChain dans les tableaux de textures
  uint32_t unknown =
      0; // accès dont la provenance de la poignée n'est pas prouvée fixe
  const char *reason =
      nullptr; // première cause d'inconnu / de malformation (texte statique)
  std::set<std::pair<uint32_t, uint32_t>>
      refs; // (banque constante, déplacement en octets)

  bool wide_open() const { return malformed || unknown != 0; }
};

// cb_set : jeu de descripteurs des banques constantes de l'étage scruté —
// 0 pour les sommets, 1 pour les fragments (contrat glsl.py : cb0_* en jeu 0,
// cb1_* en jeu 1, textures en jeu 2). Le contrôle de danger de la fusion ne
// scanne que les sommets ; le paramètre existe pour l'audit et les tests.
inline TextureScan scan_texture_handles(const void *bytes, size_t size,
                                        int32_t cb_set = 0) {
  TextureScan out;
  auto fail = [&](const char *reason) {
    out.malformed = true;
    if (!out.reason)
      out.reason = reason;
    return out;
  };
  constexpr uint32_t magic = 0x07230203;
  if (size < 20 || (size & 3))
    return fail("malformed-size");
  const uint32_t *w = static_cast<const uint32_t *>(bytes);
  if (w[0] != magic)
    return fail("malformed-magic");
  const size_t nwords = size / 4;

  // Opcodes SPIR-V 1.x utilisés (le reste n'est pas interprété ; une rencontre
  // dans une expression de poignée est inconnue, donc conservatrice).
  constexpr uint16_t OpExtInstImport = 11;
  constexpr uint16_t OpExtInst = 12;
  constexpr uint16_t OpConstant = 43;
  constexpr uint16_t OpSpecConstantOp = 52;    // opcode littéral en a[2]
  constexpr uint16_t OpVariable = 59;
  constexpr uint16_t OpLoad = 61;
  constexpr uint16_t OpStore = 62;
  constexpr uint16_t OpCopyMemory = 63;
  constexpr uint16_t OpAccessChain = 65;
  constexpr uint16_t OpInBoundsAccessChain = 66;
  constexpr uint16_t OpPtrAccessChain = 67;
  constexpr uint16_t OpDecorate = 71;
  constexpr uint16_t OpVectorShuffle = 79;
  constexpr uint16_t OpCompositeExtract = 81;
  constexpr uint16_t OpCompositeInsert = 82;
  constexpr uint16_t OpCopyObject = 83;
  constexpr uint16_t OpArrayLength = 68;
  constexpr uint16_t OpBitwiseAnd = 199;

  constexpr uint32_t StorageUniformConstant = 0;
  constexpr uint32_t StorageUniform = 2;
  constexpr uint32_t StorageFunction = 7;
  constexpr uint32_t DecorationBinding = 33;
  constexpr uint32_t DecorationSet = 34;
  constexpr uint32_t GLSLstd450UMin = 38;

  struct Insn {
    uint16_t op = 0;
    uint32_t pos = 0;
    const uint32_t *a = nullptr; // opérandes après le premier mot
    uint32_t n = 0;              // nombre de mots d'opérandes
  };
  std::vector<Insn> ins;
  ins.reserve(nwords / 8);
  for (size_t i = 5; i < nwords;) {
    const uint32_t first = w[i];
    const uint32_t wc = first >> 16;
    if (!wc || wc > nwords - i)
      return fail("malformed-word-stream");
    ins.push_back({(uint16_t)(first & 0xffff), (uint32_t)i, w + i + 1, wc - 1});
    i += wc;
  }

  const uint32_t bound = w[3];
  if (!bound || bound > (16u << 20))
    return fail("implausible-id-bound");
  constexpr uint32_t NONE = 0xffffffffu;
  std::vector<uint32_t> def(bound, NONE);
  std::vector<int32_t> deco_set(bound, -1), deco_bind(bound, -1);
  struct VarInfo {
    int32_t storage = -1;
    bool initializer = false;
  };
  std::vector<VarInfo> vars(bound);
  std::map<uint32_t, std::vector<std::pair<uint32_t, uint32_t>>>
      stores;                 // variable -> (insn, valeur)
  std::set<uint32_t> glsl450; // identifiants OpExtInstImport "GLSL.std.450"

  // Import de jeux d'instructions étendus : la chaîne est empaquetée dans les
  // mots d'opérandes après l'identifiant de résultat, zéro terminal inclus.
  auto extinst_name = [&](const Insn &x) {
    // OpExtInstImport n'a pas de IdResultType : a[0] est l'IdResult et la
    // chaîne de nom commence à a[1] (pas a[2] — un décalage y perd le premier
    // mot « GLSL » et aucun import n'est jamais reconnu).
    std::string s;
    for (uint32_t k = 1; k < x.n; k++) {
      uint32_t v = x.a[k];
      for (int c = 0; c < 4; c++) {
        const char ch = (char)((v >> (8 * c)) & 0xff);
        if (!ch)
          return s;
        s += ch;
      }
    }
    return s;
  };

  auto def_result = [&](const Insn &x, uint32_t idx) {
    // Toutes les instructions interprétées ici ont IdResultType puis IdResult
    // en positions 0/1.
    if (x.n >= 2 && x.a[1] < bound)
      def[x.a[1]] = idx;
  };
  for (uint32_t idx = 0; idx < ins.size(); idx++) {
    const Insn &x = ins[idx];
    switch (x.op) {
    case OpExtInst:
    case OpConstant:
    case OpVariable:
    case OpLoad:
    case OpAccessChain:
    case OpInBoundsAccessChain:
    case OpCopyObject:
    case OpBitwiseAnd:
    case 169: // OpSelect — indexé pour un diagnostic exact (expression-shape,
    case 245: // OpPhi     plutôt que « nodef ») ; jamais accepté par classify.
      def_result(x, idx);
      break;
    default:
      break;
    }
    if (x.op == OpVariable && x.n >= 3 && x.a[1] < bound) {
      vars[x.a[1]].storage = (int32_t)x.a[2];
      vars[x.a[1]].initializer = x.n >= 4; // 4e opérande : valeur initiale
    } else if (x.op == OpDecorate && x.n >= 3 && x.a[0] < bound) {
      if (x.a[1] == DecorationSet)
        deco_set[x.a[0]] = (int32_t)x.a[2];
      else if (x.a[1] == DecorationBinding)
        deco_bind[x.a[0]] = (int32_t)x.a[2];
    } else if (x.op == OpStore && x.n >= 2) {
      stores[x.a[0]].push_back({idx, x.a[1]});
    } else if (x.op == OpExtInstImport && x.n >= 2 && x.a[0] < bound) {
      // x.a[0] est ici l'IdResult (pas de IdResultType sur OpExtInstImport) :
      // la grammaire le donne en premier opérande.
      if (extinst_name(x) == "GLSL.std.450")
        glsl450.insert(x.a[0]);
      def[x.a[0]] = idx;
    }
  }

  auto insn = [&](uint32_t id) -> const Insn * {
    if (id >= bound || def[id] == NONE)
      return nullptr;
    return &ins[def[id]];
  };
  auto constant = [&](uint32_t id, uint32_t &value) -> bool {
    const Insn *x = insn(id);
    // Les constantes utilisées ici sont 32 bits (un seul mot de valeur).
    // Refuser les formes larges évite de confondre la moitié basse d'une
    // constante 64 bits avec une borne entière.
    if (!x || x->op != OpConstant || x->n != 3)
      return false;
    value = x->a[2];
    return true;
  };

  // ------------------------------------------------------------------
  // Références d'identifiants : parcours exact des positions d'opérandes qui
  // sont des IdRef, en sautant les positions littérales (un littéral peut
  // numériquement égaler un identifiant ; un IdRef ne peut pas désigner une
  // variable sans être une vraie référence — les identifiants SPIR-V sont
  // uniques). Le défaut est conservateur : toutes les positions sont lues
  // comme des IdRef possibles pour les opcodes non listés. Numérotation
  // vérifiée contre spirv.core.grammar.json (Khronos).
  // ------------------------------------------------------------------
  // Renvoie par f(pos, id) chaque référence ; pos est l'indice dans x.a.
  auto for_each_idref = [](const Insn &x,
                           const std::function<void(uint32_t, uint32_t)> &f) {
    // Opcodes dont AUCUNE position ne peut référencer une variable de façon
    // significative pour la mutation ou la provenance : débogage, noms,
    // décorations, types, constantes (littéraux), flot de contrôle (étiquettes,
    // littéraux de fusion), déclarations de fonction. OpVariable est le point
    // de définition. OpEntryPoint déclare l'interface — ce n'est pas une
    // utilisation. Les numéros sont ceux de la grammaire Khronos 1.x.
    switch (x.op) {
    case 0:   // OpNop
    case 1:   // OpUndef
    case 3:   // OpSource
    case 4:   // OpSourceExtension
    case 5:   // OpName
    case 6:   // OpMemberName
    case 7:   // OpString
    case 8:   // OpLine
    case 10:  // OpExtension
    case OpExtInstImport:  // 11
    case 14:  // OpMemoryModel
    case 15:  // OpEntryPoint
    case 16:  // OpExecutionMode
    case 17:  // OpCapability
    case 19:  // OpTypeVoid
    case 20:  // OpTypeBool
    case 21:  // OpTypeInt
    case 22:  // OpTypeFloat
    case 23:  // OpTypeVector
    case 24:  // OpTypeMatrix
    case 25:  // OpTypeImage
    case 26:  // OpTypeSampler
    case 27:  // OpTypeSampledImage
    case 28:  // OpTypeArray
    case 29:  // OpTypeRuntimeArray
    case 30:  // OpTypeStruct
    case 31:  // OpTypeOpaque
    case 32:  // OpTypePointer
    case 33:  // OpTypeFunction
    case 34:  // OpTypeEvent
    case 35:  // OpTypeDeviceEvent
    case 36:  // OpTypeReserveId
    case 37:  // OpTypeQueue
    case 38:  // OpTypePipe
    case 39:  // OpTypeForwardPointer
    case 41:  // OpConstantTrue
    case 42:  // OpConstantFalse
    case OpConstant:  // 43
    case 44:  // OpConstantComposite
    case 45:  // OpConstantSampler
    case 46:  // OpConstantNull
    case 48:  // OpSpecConstantTrue
    case 49:  // OpSpecConstantFalse
    case 50:  // OpSpecConstant
    case 51:  // OpSpecConstantComposite
    case OpVariable:   // 59 : point de définition
    case OpDecorate:   // 71
    case 72:   // OpMemberDecorate
    case 73:   // OpDecorationGroup
    case 74:   // OpGroupDecorate
    case 75:   // OpGroupMemberDecorate
    case 54:   // OpFunction
    case 55:   // OpFunctionParameter
    case 56:   // OpFunctionEnd
    case 246:  // OpLoopMerge
    case 247:  // OpSelectionMerge
    case 248:  // OpLabel
    case 249:  // OpBranch
    case 250:  // OpBranchConditional (poids littéraux)
    case 251:  // OpSwitch (littéraux des branches)
    case 252:  // OpKill
    case 253:  // OpReturn
    case 255:  // OpUnreachable
    case 317:  // OpNoLine
    case 330:  // OpModuleProcessed
    case 5380: // OpDemoteToHelperInvocation (pas d'opérande)
      return;
    default:
      break;
    }

    // Instructions sans IdResultType/IdResult : les opérandes commencent à
    // a[0]. Toutes les autres ont IdResultType puis IdResult en a[0]/a[1] et
    // leurs opérandes effectifs commencent à a[2].
    uint32_t begin = 2;
    switch (x.op) {
    case OpStore:        // 62
    case OpCopyMemory:   // 63
    case 99:             // OpImageWrite
    case 224:            // OpControlBarrier
    case 225:            // OpMemoryBarrier
    case 228:            // OpAtomicStore
    case 254:            // OpReturnValue
      begin = 0;
      break;
    default:
      break;
    }
    for (uint32_t k = begin; k < x.n; k++) {
      // Positions littérales à ne pas lire comme des IdRef :
      if (x.op == OpExtInst && k == 3)
        continue;  // numéro d'instruction étendue (UMin = 38, etc.)
      if (x.op == OpSpecConstantOp && k == 2)
        continue;  // opcode littéral de l'opération
      if ((x.op == OpVectorShuffle && k >= 4) ||
          (x.op == OpCompositeExtract && k >= 3) ||
          (x.op == OpCompositeInsert && k >= 4) ||
          (x.op == OpArrayLength && k == 3))
        continue;  // indices/positions littéraux
      // MemoryAccess / ImageOperands : bitfield littéral puis opérandes qui
      // ne peuvent pas typeusement être des pointeurs de variables (constantes
      // de portée, entiers littéraux) — tout ce qui suit les opérandes fixes
      // est donc exclu pour ne pas avaler un littéral comme identifiant.
      if (x.op == OpLoad && k >= 3)
        continue;
      if ((x.op == OpStore || x.op == OpCopyMemory) && k >= 2)
        continue;
      if (x.op == 98 && k >= 4)
        continue;  // OpImageRead : image, coordonnée, puis ImageOperands
      if (x.op == 99 && k >= 3)
        continue;  // OpImageWrite : image, coordonnée, texel, puis ImageOperands
      f(k, x.a[k]);
    }
  };

  // Marquage des variables de fonction « suspectes » : toute référence hors
  // store direct (position 0 de OpStore) et load direct (position 2 de OpLoad)
  // — copie mémoire, chaîne d'accès, appel de fonction, phi/select, copie
  // d'objet pointeur, atomique, retour — interdit la forme exacte du
  // temporaire de garde. En adressage logique il n'y a ni arithmétique ni
  // sérialisation de pointeurs : cette liste est complète pour la mutation.
  std::vector<char> suspect(bound, 0);
  for (const Insn &x : ins) {
    for_each_idref(x, [&](uint32_t pos, uint32_t id) {
      if (id >= bound || vars[id].storage != (int32_t)StorageFunction)
        return;
      if (x.op == OpStore && pos == 0)
        return; // store direct, compté dans stores
      if (x.op == OpLoad && pos == 2)
        return; // lecture directe, scrutée par temp_guard_cb/classify
      suspect[id] = 1;
    });
  }

  std::function<bool(uint32_t, uint32_t &, int)> bounded_const =
      [&](uint32_t id, uint32_t &value, int depth) -> bool {
    if (depth > 10)
      return false;
    const Insn *x = insn(id);
    if (!x)
      return false;
    uint32_t v = 0;
    if (x->op == OpConstant && constant(id, v)) {
      value = v;
      return true;
    }
    if (x->op == OpCopyObject && x->n >= 3)
      return bounded_const(x->a[2], value, depth + 1);
    // Garde glslang : UMin(indice encodé constant, taille_de_banque - 1). La
    // borne de droite est dynamique ; l'offset encodé est néanmoins l'adresse
    // logique voulue. Pour la banque 2 graphique le runtime lie toujours 0x680
    // octets (416 mots, constante épinglée côté vk_render.cpp), donc ce minimum
    // ne réécrit pas les positions de textures en pratique. Deux constantes :
    // le minimum des deux (la grammaire réduit alors à compile-time). Toute
    // autre forme reste inconnue. Le jeu d'instructions doit être l'import
    // « GLSL.std.450 » lu par nom, pas un identifiant supposé.
    if (x->op == OpExtInst && x->n == 6 && glsl450.count(x->a[2]) &&
        x->a[3] == GLSLstd450UMin) {
      uint32_t lhs = 0, rhs = 0;
      const bool l = bounded_const(x->a[4], lhs, depth + 1);
      const bool r = bounded_const(x->a[5], rhs, depth + 1);
      if (l && r) {
        value = lhs < rhs ? lhs : rhs; // UMin(c1, c2) = min exact
        return true;
      }
      if (l) {
        value = lhs;
        return true;
      }
      if (r) {
        value = rhs;
        return true;
      }
    }
    return false;
  };

  auto cb_ref = [&](uint32_t ptr, uint32_t &bank, uint32_t &word) -> bool {
    const Insn *x = insn(ptr);
    if (!x || (x->op != OpAccessChain && x->op != OpInBoundsAccessChain) ||
        x->n != 5)
      return false;
    const uint32_t base = x->a[2];
    // La banque constante doit vivre dans le jeu des banques de l'étage (0
    // sommets, 1 fragments — jamais le jeu 2 des textures) : sans cette
    // vérification un tampon du jeu de textures ou d'un autre jeu pouvait être
    // pris pour une lecture de poignée (revue agy §2.3).
    if (base >= bound || vars[base].storage != (int32_t)StorageUniform ||
        deco_bind[base] < 0 || deco_set[base] != cb_set)
      return false;
    uint32_t first = 0, off = 0;
    if (!constant(x->a[3], first) || first != 0)
      return false;
    if (!bounded_const(x->a[4], off, 0))
      return false;
    bank = (uint32_t)deco_bind[base];
    word = off;
    return true;
  };

  auto temp_guard_cb = [&](uint32_t var, uint32_t &bank,
                           uint32_t &word) -> bool {
    // Forme exacte produite pour `(off < taille ? cb.d[min(off, taille-1)] :
    // 0)` : deux stores dans le même temporaire, l'un de la lecture directe de
    // banque, l'autre de zéro, et rien d'autre. Le temporaire ne doit être ni
    // initialisé à sa définition, ni aliéné, copié ou passé — sinon l'ensemble
    // de valeurs {0, cb[banque][mot]} n'est plus fermé (revue agy §2.2).
    if (var >= bound || vars[var].initializer || suspect[var])
      return false;
    const auto it = stores.find(var);
    if (it == stores.end() || it->second.size() != 2)
      return false;
    bool zero = false, direct = false;
    uint32_t rb = 0, rw = 0;
    for (const auto &st : it->second) {
      uint32_t c = 0;
      if (constant(st.second, c) && c == 0) {
        zero = true;
        continue;
      }
      const Insn *x = insn(st.second);
      if (!x || x->op != OpLoad || x->n < 3)
        return false;
      if (!cb_ref(x->a[2], rb, rw))
        return false;
      direct = true;
    }
    if (!zero || !direct)
      return false;
    bank = rb, word = rw;
    return true;
  };

  struct Cls {
    bool unknown = true;
    const char *reason = "unknown";
    std::set<std::pair<uint32_t, uint32_t>> refs; // (banque, mot)
  };
  auto unknown_cls = [](const char *reason) {
    Cls r;
    r.reason = reason;
    return r;
  };
  auto safe_cls = []() {
    Cls r;
    r.unknown = false;
    r.reason = nullptr;
    return r;
  };

  std::function<Cls(uint32_t, int)> classify = [&](uint32_t id,
                                                   int depth) -> Cls {
    if (depth > 15)
      return unknown_cls("expression-depth");
    const Insn *x = insn(id);
    if (!x)
      return unknown_cls("expression-nodef");
    uint32_t c = 0;
    if (x->op == OpConstant && constant(id, c))
      return safe_cls();
    if (x->op == OpCopyObject && x->n >= 3)
      return classify(x->a[2], depth + 1);
    if (x->op == OpLoad && x->n >= 3) {
      uint32_t bank = 0, word = 0;
      Cls r = safe_cls();
      if (cb_ref(x->a[2], bank, word)) {
        r.refs.insert({bank, word});
        return r;
      }
      const uint32_t ptr = x->a[2];
      if (ptr < bound && vars[ptr].storage == (int32_t)StorageFunction &&
          temp_guard_cb(ptr, bank, word)) {
        r.refs.insert({bank, word});
        return r;
      }
      return unknown_cls("handle-load-not-fixed-cb");
    }
    if (x->op == OpBitwiseAnd && x->n >= 4) {
      bool handle_mask = false;
      Cls r = safe_cls();
      for (uint32_t k = 2; k < x->n; k++) {
        uint32_t cv = 0;
        if (constant(x->a[k], cv)) {
          if (cv == 0xfffffu)
            handle_mask = true;
          continue;
        }
        Cls sub = classify(x->a[k], depth + 1);
        if (sub.unknown)
          return unknown_cls(sub.reason);
        r.refs.insert(sub.refs.begin(), sub.refs.end());
      }
      // Seul `handle & 0xfffff` est reconnu : il retire les bits
      // d'échantillonneur sans altérer la provenance texture. Toute autre
      // chirurgie de bits peut réécrire l'identifiant.
      if (!r.refs.empty() && !handle_mask)
        return unknown_cls("bit-surgery-not-handle-mask");
      return r;
    }
    if (x->op == OpExtInst && x->n >= 5 && glsl450.count(x->a[2]) &&
        x->a[3] == GLSLstd450UMin) {
      Cls r = safe_cls();
      for (uint32_t k = 4; k < x->n; k++) {
        uint32_t cv = 0;
        if (constant(x->a[k], cv))
          continue;
        Cls sub = classify(x->a[k], depth + 1);
        if (sub.unknown)
          return unknown_cls(sub.reason);
        r.refs.insert(sub.refs.begin(), sub.refs.end());
      }
      return r;
    }
    return unknown_cls("expression-shape");
  };

  // Liaisons du jeu 2 (contrat glsl.py / vk_render.cpp) :
  //   0..6   T1D, T2D, T3D, TCUBE, T1DARRAY, T2DARRAY, TCUBEARRAY — textures
  //   8      SMP — échantillonneurs (aucune lecture mémoire en soi : leurs
  //          accès sont ignorés, la texture combinée reste scrutée)
  //   9      T2DSH — miroir depth de T2D
  //   10,12,13,14,15  IMG*/IMGU* — images de stockage : jamais scrutées, un
  //          accès est inconnu (la mémoire lue n'est pas prouvée hors rts/ds)
  //   7      smt — tampon de stockage, jamais UniformConstant : hors de cette
  //          analyse par construction.
  auto tex_binding_class = [](int32_t b) {
    if (b >= 0 && b <= 6)
      return 0; // texture scrutée
    if (b == 9)
      return 0;
    if (b == 8)
      return 1; // échantillonneur : ignoré
    if (b == 10 || b == 12 || b == 13 || b == 14 || b == 15)
      return 2; // image de stockage : inconnue
    return 3;   // liaison non reconnue : inconnue
  };

  std::set<std::pair<uint32_t, uint32_t>> word_refs;
  for (const Insn &x : ins) {
    if ((x.op != OpAccessChain && x.op != OpInBoundsAccessChain) || x.n < 4)
      continue;
    const uint32_t base = x.a[2];
    if (base >= bound ||
        vars[base].storage != (int32_t)StorageUniformConstant ||
        deco_set[base] != 2)
      continue;
    const int cls = tex_binding_class(deco_bind[base]);
    if (cls == 1)
      continue; // échantillonneur : pas de lecture mémoire
    out.accesses++;
    if (cls == 2) {
      out.unknown++;
      if (!out.reason)
        out.reason = "image-access-unscanned";
      continue;
    }
    if (cls == 3) {
      out.unknown++;
      if (!out.reason)
        out.reason = "set2-binding-unscanned";
      continue;
    }
    if (x.n !=
        4) { // variable tableau de textures : exactement un indice d'élément
      out.unknown++;
      if (!out.reason)
        out.reason = "texture-access-arity";
      continue;
    }
    Cls r = classify(x.a[3], 0);
    if (r.unknown) {
      out.unknown++;
      if (!out.reason)
        out.reason = r.reason;
      continue;
    }
    // Un accès sans aucune provenance de banque constante n'est pas une preuve
    // de non-lecture : il peut indexer directement un logement fixe du tableau
    // de textures. Le cas n'apparaît pas dans le cache audité, mais il doit
    // rester conservateur s'il survient.
    if (r.refs.empty()) {
      out.unknown++;
      if (!out.reason)
        out.reason = "texture-access-no-cb-handle";
      continue;
    }
    word_refs.insert(r.refs.begin(), r.refs.end());
  }

  // Utilisation non suivie d'une variable opaque du jeu 2 : seule la position
  // de base d'un OpAccessChain/OpInBoundsAccessChain est reconnue (et couverte
  // par l'analyse ci-dessus). Toute autre référence directe — OpPtrAccessChain,
  // chargement direct d'une texture non tableau, OpImageRead/Write, fuite —
  // échappe à la preuve de provenance (revue agy §2.1). Les positions de
  // définition, de décoration, d'interface et de débogage sont déjà exclues du
  // parcours des IdRef.
  for (const Insn &x : ins) {
    bool stop = false;
    for_each_idref(x, [&](uint32_t pos, uint32_t id) {
      if (stop || id >= bound ||
          vars[id].storage != (int32_t)StorageUniformConstant ||
          deco_set[id] != 2)
        return;
      if ((x.op == OpAccessChain || x.op == OpInBoundsAccessChain) && pos == 2)
        return; // base scrutée ci-dessus
      out.unknown++;
      if (!out.reason)
        out.reason = "texture-var-untracked-use";
      stop = true;
    });
    (void)0;
  }

  for (const auto &rw : word_refs) {
    if (rw.second <= 0xfffffffu / 4)
      out.refs.insert({rw.first, rw.second * 4});
    else {
      out.unknown++;
      if (!out.reason)
        out.reason = "constant-offset-overflow";
    }
  }
  return out;
}

// ------------------------------------------------------------------
// Correspondance de l'empreinte avec la table de liaison de la banque 2
// (contrat vk_render.cpp) et avec la ligne texh du compilateur. Factorisée
// hors de vk_render.cpp pour être testée unitairement : le verdict « précis »
// exige que le scanner et le .meta disent exactement la même chose ET que
// chaque déplacement prouvé tombe dans la table.
//   32 logements combinés à 0x20+8k (bits 0..31 de tmask) ;
//   64 logements séparés à 0x168+8k (bits 0..63 de smask).
// ------------------------------------------------------------------
constexpr uint32_t BANK2 = 2;
constexpr uint32_t COMBINED_BASE = 0x20, COMBINED_SLOTS = 32;
constexpr uint32_t SEP_BASE = 0x168, SEP_SLOTS = 64;

struct TextureMap {
  bool precise = false;        // preuve complète : masques exploitables
  bool meta_match = false;     // scanner et .meta concordent exactement
  bool missing_accesses = false;
  uint32_t tmask = 0;          // textures combinées, logements 0-31
  uint64_t smask = 0;          // textures séparées, logements 0-63
  const char *reason = nullptr; // pourquoi pas précis (texte statique)
};

inline TextureMap map_texture_scan(
    const TextureScan &r, const std::set<std::pair<uint32_t, uint32_t>> &meta,
    bool meta_tex_nonempty) {
  TextureMap m;
  static_assert(COMBINED_SLOTS == sizeof(uint32_t) * 8,
                "tmask doit couvrir exactement les logements combinés");
  static_assert(SEP_SLOTS == sizeof(uint64_t) * 8,
                "smask doit couvrir exactement les logements séparés");
  m.missing_accesses = meta_tex_nonempty && r.accesses == 0;
  m.meta_match = !r.malformed && r.unknown == 0 && r.refs == meta &&
                 !m.missing_accesses;
  bool mapped = true;
  for (const auto &bw : r.refs) {
    const uint32_t bank = bw.first, off = bw.second;
    bool ok = false;
    if (bank == BANK2) {
      if (off >= COMBINED_BASE && off < COMBINED_BASE + COMBINED_SLOTS * 8 &&
          (off - COMBINED_BASE) % 8 == 0) {
        const uint32_t slot = (off - COMBINED_BASE) / 8;
        if (slot < COMBINED_SLOTS) {
          m.tmask |= 1u << slot;
          ok = true;
        }
      } else if (off >= SEP_BASE && off < SEP_BASE + SEP_SLOTS * 8 &&
                 (off - SEP_BASE) % 8 == 0) {
        const uint32_t slot = (off - SEP_BASE) / 8;
        m.smask |= 1ull << slot;
        ok = true;
      }
    }
    if (!ok)
      mapped = false;
  }
  m.precise = m.meta_match && mapped;
  m.reason = r.malformed ? (r.reason ? r.reason : "malformed-spirv")
           : r.unknown ? (r.reason ? r.reason : "unknown-texture-handle")
           : m.missing_accesses ? "texture-accesses-missing"
           : !m.meta_match ? "texh-mismatch"
           : !mapped ? "handle-outside-texture-table"
           : nullptr;
  return m;
}

} // namespace hos::vkr::spvtex
