// vk_retype.h — retypage SPIR-V des entrées de sommets entières (MoltenVK exige la correspondance
// exacte entre le type de l'attribut MSL et le format du tampon ; spirv-cross jette sinon
// « Vertex attribute type mismatch between host and shader »). Les shaders du jeu déclarent leurs
// entrées en vec4 flottant et bitcdent les indices d'os ; les formats entiers (R8G8B8A8_UINT et
// compagnie) ne passent donc pas sous Metal. Comme un même module sert plusieurs dispositions,
// aucune déclaration statique ne convient : on retype les entrées des emplacements entiers en
// uvec4/ivec4, à la volée, par variante de module gardée en mémoire.
//
// Méthode (aucune réécriture d'usage : les littéraux ne sont jamais touchés) :
//   - chaque OpLoad retypé reçoit un identifiant résultat FRAIS ; juste après lui on insère un
//     OpBitcast vers le type flottant d'origine qui reprend l'identifiant résultat D'ORIGINE du
//     chargement. Tous les consommateurs en aval, OpPhi, OpName et OpDecorate restent inchangés et
//     typés juste par construction.
//   - seules les variables décorées Location sont ciblées (les BuiltIn n'en ont pas) ;
//   - les formats signés (*_SINT) retypent en ivec4 / int32, les non signés en uvec4 / uint32 ;
//   - les types nouveaux sont insérés après la dernière déclaration de type ou de constante, et
//     les OpVariable ciblées sont déplacées juste après eux (jamais de référence de type en avant).
//
// Renvoie un module vide si la structure ne s'y prête pas (le pipeline échouera comme avant).
#pragma once
#include <vulkan/vulkan.h>
#include <cstdint>
#include <cstring>
#include <algorithm>
#include <map>
#include <set>
#include <vector>

// 0 : pas entier ; 1 : entier non signé ; 2 : entier signé. Les formats tassés (A2B10G10R10)
// n'y sont pas : leur donnée n'est pas un vecteur d'entiers machine et MoltenVK les refuse de
// toute façon pour les tampons de sommets.
inline int format_entier_signe(VkFormat f) {
    switch (f) {
    case VK_FORMAT_R8_UINT: case VK_FORMAT_R8G8_UINT: case VK_FORMAT_R8G8B8_UINT:
    case VK_FORMAT_B8G8R8_UINT: case VK_FORMAT_R8G8B8A8_UINT: case VK_FORMAT_B8G8R8A8_UINT:
    case VK_FORMAT_A8B8G8R8_UINT_PACK32:
    case VK_FORMAT_R16_UINT: case VK_FORMAT_R16G16_UINT: case VK_FORMAT_R16G16B16_UINT:
    case VK_FORMAT_R16G16B16A16_UINT:
    case VK_FORMAT_R32_UINT: case VK_FORMAT_R32G32_UINT: case VK_FORMAT_R32G32B32_UINT:
    case VK_FORMAT_R32G32B32A32_UINT:
        return 1;
    case VK_FORMAT_R8_SINT: case VK_FORMAT_R8G8_SINT: case VK_FORMAT_R8G8B8_SINT:
    case VK_FORMAT_B8G8R8_SINT: case VK_FORMAT_R8G8B8A8_SINT: case VK_FORMAT_B8G8R8A8_SINT:
    case VK_FORMAT_A8B8G8R8_SINT_PACK32:
    case VK_FORMAT_R16_SINT: case VK_FORMAT_R16G16_SINT: case VK_FORMAT_R16G16B16_SINT:
    case VK_FORMAT_R16G16B16A16_SINT:
    case VK_FORMAT_R32_SINT: case VK_FORMAT_R32G32_SINT: case VK_FORMAT_R32G32B32_SINT:
    case VK_FORMAT_R32G32B32A32_SINT:
        return 2;
    default:
        return 0;
    }
}

inline bool format_entier(VkFormat f) { return format_entier_signe(f) != 0; }

// Déclarations de types et constantes de la section 9 du module (pour le point d'insertion).
inline bool op_type_ou_constante(uint16_t op) {
    if (op >= 17 && op <= 33) return true;    // OpTypeVoid .. OpTypePipe
    if (op == 39) return true;                // OpTypeForwardPointer
    if (op >= 41 && op <= 46) return true;    // OpConstantTrue .. OpConstantNull
    if (op >= 48 && op <= 52) return true;    // OpSpecConstantTrue .. OpSpecConstantOp
    return false;
}

inline std::vector<char> retype_entrees_entieres(const std::vector<char>& spv,
                                                 const std::set<uint32_t>& locs_ns,
                                                 const std::set<uint32_t>& locs_sg) {
    if (spv.size() < 24 || spv.size() % 4) return {};
    const uint32_t* mots0 = (const uint32_t*)spv.data();
    if (mots0[0] != 0x07230203) return {};
    struct Ins { uint16_t op; std::vector<uint32_t> ops; };
    std::vector<Ins> ins;
    std::vector<uint32_t> tete(mots0, mots0 + 5);
    size_t i = 5, total = spv.size() / 4;
    while (i < total) {
        uint32_t w = mots0[i];
        uint16_t op = w & 0xFFFF, cnt = w >> 16;
        if (!cnt || i + cnt > total) return {};
        Ins x{op, {}};
        x.ops.assign(mots0 + i + 1, mots0 + i + cnt);
        ins.push_back(std::move(x));
        i += cnt;
    }
    // cartes : emplacements décorés, variables d'entrée, types
    std::map<uint32_t, uint32_t> loc_de;
    std::map<uint32_t, uint32_t> var_ptrtype;
    std::map<uint32_t, std::pair<uint32_t, uint32_t>> ptr_de;   // id -> (stockage, pointé)
    std::map<uint32_t, std::pair<uint32_t, uint32_t>> vec_de;   // id -> (élément, nombre)
    uint32_t uint32_t_id = 0, int32_t_id = 0, float32_id = 0, borne = tete[3];
    for (const Ins& x : ins) {
        if (x.op == 71 && x.ops.size() >= 3 && x.ops[1] == 30) loc_de[x.ops[0]] = x.ops[2];
        else if (x.op == 21 && x.ops.size() >= 3 && x.ops[1] == 32) {
            if (x.ops[2] == 0) uint32_t_id = x.ops[0];
            else int32_t_id = x.ops[0];
        } else if (x.op == 22 && x.ops.size() >= 2 && x.ops[1] == 32) float32_id = x.ops[0];
        else if (x.op == 23 && x.ops.size() >= 3) vec_de[x.ops[0]] = {x.ops[1], x.ops[2]};
        else if (x.op == 32 && x.ops.size() >= 3) ptr_de[x.ops[0]] = {x.ops[1], x.ops[2]};
        else if (x.op == 59 && x.ops.size() >= 3 && x.ops[2] == 1) var_ptrtype[x.ops[1]] = x.ops[0];
    }
    uint32_t vec4uint = 0, vec4int = 0, vec4float = 0;
    for (auto& [id, v] : vec_de) {
        if (uint32_t_id && v.first == uint32_t_id && v.second == 4) vec4uint = id;
        if (int32_t_id && v.first == int32_t_id && v.second == 4) vec4int = id;
        if (float32_id && v.first == float32_id && v.second == 4) vec4float = id;
    }
    if (!float32_id || !vec4float) return {};
    // variables à retyper — uniquement celles décorées Location (les BuiltIn n'ont pas de
    // décoration Location ; un accès loc_de[v] par défaut les aurait prises à tort pour l'emplacement 0)
    std::map<uint32_t, bool> cibles;   // variable -> signée
    for (auto& [v, pt] : var_ptrtype) {
        auto it = loc_de.find(v);
        if (it == loc_de.end()) continue;
        if (locs_ns.count(it->second)) cibles[v] = false;
        else if (locs_sg.count(it->second)) cibles[v] = true;
    }
    if (cibles.empty()) return {};
    // le pointé de chaque cible doit être exactement vec4float : glsl.py émet toujours des entrées
    // vec4 ; toute autre forme (scalaire, vec2/3, matrice, tableau) ne saurait être retypée en silence
    for (auto& [v, sg] : cibles) {
        auto pt = ptr_de.find(var_ptrtype[v]);
        if (pt == ptr_de.end() || pt->second.second != vec4float) return {};
    }
    // types à créer, dans l'ordre interne de dépendance
    uint32_t nid = borne;
    auto frais = [&]() { return nid++; };
    const bool uint32_neuf = !uint32_t_id;
    if (uint32_neuf) uint32_t_id = frais();
    const bool vec4uint_neuf = !vec4uint;
    if (vec4uint_neuf) vec4uint = frais();
    bool int32_neuf = false, vec4int_neuf = false;
    if (!locs_sg.empty()) {
        int32_neuf = !int32_t_id;
        if (int32_neuf) int32_t_id = frais();
        vec4int_neuf = !vec4int;
        if (vec4int_neuf) vec4int = frais();
    }
    uint32_t ptrvec4uint = frais(), ptruint = frais();
    uint32_t ptrvec4int = 0, ptrint = 0;
    if (!locs_sg.empty()) { ptrvec4int = frais(); ptrint = frais(); }
    uint32_t stockage = 1;
    for (auto& [v, sg] : cibles) {
        auto it = ptr_de.find(var_ptrtype[v]);
        if (it != ptr_de.end()) stockage = it->second.first;
    }
    // retire d'abord les OpVariable ciblées : le point d'insertion et les décalages se calculent
    // ensuite dans un flux stable, sans inversion possible
    std::vector<Ins> vars;
    for (size_t k = ins.size(); k-- > 0;)
        if (ins[k].op == 59 && ins[k].ops.size() >= 3 && cibles.count(ins[k].ops[1])) {
            vars.push_back(ins[k]);
            ins.erase(ins.begin() + k);
        }
    // insertion après la dernière déclaration de type ou de constante — jamais avant une variable
    // qui s'en servirait en avant
    size_t insertion = 0;
    for (size_t k = 0; k < ins.size(); k++)
        if (op_type_ou_constante(ins[k].op)) insertion = k + 1;
    if (!insertion) return {};
    std::vector<Ins> nouveaux;
    if (uint32_neuf) nouveaux.push_back({21, {uint32_t_id, 32, 0}});
    if (vec4uint_neuf) nouveaux.push_back({23, {vec4uint, uint32_t_id, 4}});
    if (!locs_sg.empty()) {
        if (int32_neuf) nouveaux.push_back({21, {int32_t_id, 32, 1}});
        if (vec4int_neuf) nouveaux.push_back({23, {vec4int, int32_t_id, 4}});
    }
    nouveaux.push_back({32, {ptrvec4uint, stockage, vec4uint}});
    nouveaux.push_back({32, {ptruint, stockage, uint32_t_id}});
    if (!locs_sg.empty()) {
        nouveaux.push_back({32, {ptrvec4int, stockage, vec4int}});
        nouveaux.push_back({32, {ptrint, stockage, int32_t_id}});
    }
    ins.insert(ins.begin() + insertion, nouveaux.begin(), nouveaux.end());
    // les variables ciblées reviennent juste après les types nouveaux : elles les référencent, et ne
    // précèdent donc jamais le type qu'elles utilisent (ordre des variables sans incidence)
    ins.insert(ins.begin() + insertion + (ptrdiff_t)nouveaux.size(), vars.begin(), vars.end());
    // retypage en place : variables, chaînes d'accès, chargements. Chaque chargement retypé reçoit un
    // identifiant résultat frais ; le bitcast inséré juste après reprend l'identifiant d'origine —
    // aucun usage n'est réécrit, aucun littéral n'est touché.
    struct Charge { size_t k; uint32_t res, brut; bool scalaire; };
    std::vector<Charge> charges;
    std::map<uint32_t, bool> chaine_signe;   // résultat de chaîne retypée -> signée (SSA : la chaîne
                                             // précède toujours ses chargements dans le flux)
    for (size_t k = 0; k < ins.size(); k++) {
        Ins& x = ins[k];
        if (x.op == 59 && x.ops.size() >= 3 && cibles.count(x.ops[1])) {
            x.ops[0] = cibles[x.ops[1]] ? ptrvec4int : ptrvec4uint;
        } else if (x.op == 65 && x.ops.size() >= 3 && cibles.count(x.ops[2])) {
            const bool sg = cibles[x.ops[2]];
            x.ops[0] = sg ? ptrint : ptruint;
            chaine_signe[x.ops[1]] = sg;
        } else if (x.op == 61 && x.ops.size() >= 3 && chaine_signe.count(x.ops[2])) {
            x.ops[0] = chaine_signe[x.ops[2]] ? int32_t_id : uint32_t_id;
            charges.push_back({k, x.ops[1], frais(), true});
            x.ops[1] = charges.back().brut;
        } else if (x.op == 61 && x.ops.size() >= 3 && cibles.count(x.ops[2])) {
            x.ops[0] = cibles[x.ops[2]] ? vec4int : vec4uint;
            charges.push_back({k, x.ops[1], frais(), false});
            x.ops[1] = charges.back().brut;
        }
    }
    // insertion des bitcasts juste après leur chargement, en ordre inverse pour conserver les index.
    // Le bitcast reprend l'identifiant résultat d'origine du chargement : l'aval est inchangé.
    std::sort(charges.begin(), charges.end(), [](const Charge& a, const Charge& b) { return a.k > b.k; });
    for (const Charge& c : charges)
        ins.insert(ins.begin() + c.k + 1,
                   Ins{124, {c.scalaire ? float32_id : vec4float, c.res, c.brut}});
    // sérialisation
    tete[3] = nid;
    std::vector<uint32_t> sortie(tete.begin(), tete.end());
    for (const Ins& x : ins) {
        sortie.push_back((uint32_t)(x.ops.size() + 1) << 16 | x.op);
        sortie.insert(sortie.end(), x.ops.begin(), x.ops.end());
    }
    std::vector<char> octets(sortie.size() * 4);
    memcpy(octets.data(), sortie.data(), octets.size());
    return octets;
}
