#!/usr/bin/env python3
# spirv_scan_table.py — génère vk_spirv_scan.h : la table des positions d'opérandes qui sont
# des références d'identifiants, dérivée mécaniquement de spirv.core.grammar.json (Khronos).
# La scrutation des références étrangères dans vk_retype.h s'appuie sur cette table au lieu
# de listes d'exemption écrites à la main : les positions littérales (index de composition,
# composantes de shuffle, poids de branche, paramètres de modes...) ne sont jamais scrutées,
# et les positions de références le sont même pour les instructions sans type/identifiant
# résultat (OpReturnValue, OpCopyMemorySized, OpAtomicStore...).
#
# Usage : python3 shaders/spirv_scan_table.py > runtime/os/vk_spirv_scan.h
#
# spirv.core.grammar.json : copie non modifiée de la grammaire Khronos (SPIRV-Headers,
# Copyright 2014-2024 The Khronos Group Inc., licence MIT — voir le champ « copyright » du
# fichier lui-même ; la version normative est à https://www.khronos.org/registry/).
import json
import os
import sys

ICI = os.path.dirname(os.path.abspath(__file__))


def charge_grammaire():
    with open(os.path.join(ICI, 'spirv.core.grammar.json')) as f:
        return json.load(f)


# kinds d'opérandes qui sont des références d'identifiants (un mot)
KINDS_ID = {'IdRef', 'IdScope', 'IdMemorySemantics'}
# kinds littéraux ou énumérés simples — jamais des références
KINDS_LIT = {'LiteralInteger', 'LiteralExtInstInteger', 'LiteralSpecConstantOpInteger',
             'LiteralFloat'}


def classe_kind(kind, enums_avec_params):
    """Renvoie le code d'élément pour un kind d'opérande de la grammaire."""
    if kind in ('IdResultType', 'IdResult'):
        return 'SKP'      # positions de définition : jamais des usages
    if kind in KINDS_ID:
        return 'ID'
    if kind == 'LiteralString':
        return 'STR'
    if kind == 'LiteralContextDependentNumber':
        return 'VAR'    # littéral de largeur dépendante du type (1 ou 2 mots) — toujours final
    if kind == 'PairLiteralIntegerIdRef':
        return 'PLID'
    if kind == 'PairIdRefLiteralInteger':
        return 'PIDL'
    if kind == 'PairIdRefIdRef':
        return 'PIDI'
    if kind in KINDS_LIT:
        return 'SKP'
    if kind in enums_avec_params:
        return ('ENP', kind)
    # tout autre kind (énumérations sans paramètres, littéraux exotiques) : un mot non scruté
    return 'SKP'


def genere():
    g = charge_grammaire()

    # kinds énumérés dont au moins un énumérant a des paramètres : tables de paramètres
    enums_avec_params = {}
    for k in g['operand_kinds']:
        enumerants = [e for e in k.get('enumerants', []) if e.get('parameters')]
        if enumerants:
            enums_avec_params[k['kind']] = k

    # table des paramètres : pour chaque kind énuméré, valeur/bit -> séquence de kinds de paramètres
    enum_tables = {}
    for nom, k in enums_avec_params.items():
        entrees = {}
        for e in k.get('enumerants', []):
            # énumérants SANS paramètres inclus avec une suite vide : sans entrée, leur valeur
            # tomberait sur le repli conservateur (« inconnu ») et les opérandes restants de
            # l'instruction seraient scrutés comme des références — faux positifs massifs
            # (LoopControl::Unroll, MemoryAccess::Volatile, ImageOperands::SignExtend...)
            params = e.get('parameters') or []
            val = e['value']
            if isinstance(val, str):
                val = int(val, 0)
            entrees[val] = [p['kind'] for p in params]
        enum_tables[nom] = {'category': k['category'], 'entrees': entrees}

    # index stable des kinds énumérés à paramètres
    noms_enp = sorted(enum_tables)
    idx_enp = {nom: i for i, nom in enumerate(noms_enp)}

    # motifs par opcode
    lignes_motifs = []     # (opcode, bytes du motif)
    blob = bytearray()
    entrees_table = []
    opcodes_resultat_type = []
    conservateurs = []     # opcodes repliés en scrutin total (structure inattendue)
    for ins in sorted(g['instructions'], key=lambda x: x['opcode']):
        ops = ins.get('operands', [])
        if [o['kind'] for o in ops[:2]] == ['IdResultType', 'IdResult']:
            opcodes_resultat_type.append(ins['opcode'])
        if not ops:
            entrees_table.append((ins['opcode'], 0, 0))   # pas d'opérandes : rien à scruter
            continue
        elements = []
        abandon = False
        for j, o in enumerate(ops):
            c = classe_kind(o['kind'], enums_avec_params)
            q = o.get('quantifier', '')
            if isinstance(c, tuple):
                code = 8 + idx_enp[c[1]]
                if code > 63:
                    abandon = True
                    break
            else:
                code = {'SKP': 1, 'ID': 2, 'STR': 3, 'PLID': 4, 'PIDI': 5, 'PIDL': 6, 'VAR': 7}[c]
            if c == 'VAR':
                # largeur dépendante du type (32 bits : 1 mot ; 64 bits : 2) — la répétition finale
                # consomme exactement les mots restants. Non final : alignement impossible.
                if j != len(ops) - 1 or q:
                    abandon = True
                    break
                code |= 0x40
            elif q == '*':
                if j != len(ops) - 1:
                    abandon = True     # '*' non final : alignement impossible — repli conservateur
                    break
                code |= 0x40
            elif q == '?':
                code |= 0x80
            elements.append(code)
        if abandon:
            conservateurs.append((ins['opcode'], ins['opname']))
            continue
        off = len(blob)
        blob.extend(elements)
        blob.append(0)
        entrees_table.append((ins['opcode'], off, len(elements)))

    # blob de paramètres énumérés : pour chaque kind, entrées (valeur, suite de 1=SKP/2=ID terminée par 0)
    pblob = bytearray()
    enum_desc = []   # (nom, category, [(valeur, offset, longueur)])
    for nom in noms_enp:
        t = enum_tables[nom]
        entrees = []
        for val, pkinds in sorted(t['entrees'].items()):
            off = len(pblob)
            n = 0
            for pk in pkinds:
                # 1=mot littéral, 2=mot de référence, 3=chaîne littérale (longueur variable) :
                # LinkageAttributes, UserSemantic et autres décorations à paramètre chaîne
                pblob.append(2 if pk in KINDS_ID else 3 if pk == 'LiteralString' else 1)
                n += 1
            pblob.append(0)
            entrees.append((val, off, n))
        enum_desc.append((nom, t['category'], entrees))

    # émission C++
    out = []
    out.append('// vk_spirv_scan.h — GÉNÉRÉ par shaders/spirv_scan_table.py depuis spirv.core.grammar.json')
    out.append('// (Khronos, rev %s). NE PAS ÉDITER À LA MAIN.' % g.get('revision', '?'))
    out.append('//')
    out.append('// Table des positions d\'opérandes qui sont des références d\'identifiants, pour la')
    out.append('// scrutation des références étrangères du retypage. Éléments de motif :')
    out.append('//   1=SKP un mot non scruté (littéral, énumération, position de définition)')
    out.append('//   2=ID  un mot de référence (scruté)')
    out.append('//   3=STR chaîne littérale (longueur variable, terminée par un mot à octet nul)')
    out.append('//   4=PLID paire littéral+identifiant (OpSwitch) ; 5=PIDI paire identifiant+identifiant (OpPhi)')
    out.append('//   6=PIDL paire identifiant+littéral (OpGroupMemberDecorate) ; 7=VAR littéral à largeur de type, final')
    out.append('//   8+n enum à paramètres, table n ; 0x40=répétition finale ; 0x80=optionnel (informatif)')
    out.append('// Opcode absent de la table (extension inconnue) ou motif épuisé avant la fin des opérandes :')
    out.append('// repli conservateur — tous les mots restants sont scrutés comme des références.')
    out.append('#pragma once')
    out.append('#include <algorithm>')
    out.append('#include <cstdint>')
    out.append('#include <cstddef>')
    out.append('')
    out.append('namespace vkrscan {')
    out.append('')
    out.append('// Instructions dont les deux premiers opérandes sont IdResultType et IdResult.')
    out.append('inline bool a_resultat_type(uint16_t op) {')
    out.append('    static constexpr uint16_t opcodes[] = {')
    for i in range(0, len(opcodes_resultat_type), 12):
        out.append('        ' + ', '.join(map(str, opcodes_resultat_type[i:i + 12])) + ',')
    out.append('    };')
    out.append('    return std::binary_search(opcodes, opcodes + sizeof(opcodes) / sizeof(opcodes[0]), op);')
    out.append('}')
    out.append('')
    out.append('// (opcode, décalage dans motifs, nombre d\'éléments) — trié par opcode')
    out.append('struct EntreeMotif { uint16_t opcode; uint16_t n; uint32_t off; };')
    out.append('static const EntreeMotif table_motifs[] = {')
    for opcode, off, n in entrees_table:
        out.append('    { %d, %d, %u },' % (opcode, n, off))
    out.append('};')
    out.append('')
    out.append('static const uint8_t motifs[] = {')
    for i in range(0, len(blob), 20):
        out.append('    ' + ','.join(str(b) for b in blob[i:i + 20]) + ',')
    out.append('};')
    out.append('')
    out.append('// paramètres des énumérations : 1=mot littéral, 2=mot de référence, 3=chaîne littérale, 0=fin')
    out.append('static const uint8_t params_blob[] = {')
    for i in range(0, len(pblob), 20):
        out.append('    ' + ','.join(str(b) for b in pblob[i:i + 20]) + ',')
    out.append('};')
    out.append('')
    out.append('struct EntreeEnum { uint32_t valeur; uint32_t off; };')
    for idx, (nom, cat, entrees) in enumerate(enum_desc):
        out.append('// table %d : %s (%s)' % (idx, nom, cat))
        out.append('static const EntreeEnum enum_%d[] = {' % idx)
        for val, off, n in entrees:
            out.append('    { %uu, %u },' % (val, off))
        out.append('};')
        out.append('static const EntreeEnum* fin_enum_%d = enum_%d + %d;' % (idx, idx, len(entrees)))
    out.append('')
    out.append('struct TableEnum { const EntreeEnum* debut; const EntreeEnum* fin; bool bits; };')
    out.append('static const TableEnum tables_enums[] = {')
    for idx, (nom, cat, entrees) in enumerate(enum_desc):
        out.append('    { enum_%d, fin_enum_%d, %s },' % (idx, idx, 'true' if cat == 'BitEnum' else 'false'))
    out.append('};')
    out.append('')
    out.append('inline const EntreeMotif* trouve_motif(uint16_t op) {')
    out.append('    // recherche dichotomique — la table est triée par opcode')
    out.append('    size_t lo = 0, hi = sizeof(table_motifs) / sizeof(table_motifs[0]);')
    out.append('    while (lo < hi) {')
    out.append('        size_t mid = (lo + hi) / 2;')
    out.append('        if (table_motifs[mid].opcode < op) lo = mid + 1;')
    out.append('        else hi = mid;')
    out.append('    }')
    out.append('    if (lo < sizeof(table_motifs) / sizeof(table_motifs[0]) && table_motifs[lo].opcode == op)')
    out.append('        return &table_motifs[lo];')
    out.append('    return nullptr;')
    out.append('}')
    out.append('')
    out.append('}  // namespace vkrscan')
    out.append('')
    out.append('// Appelle visiteur(id) pour chaque position d\'opérande qui est une référence d\'identifiant.')
    out.append('// Les positions littérales et énumérées ne sont jamais rapportées ; les positions de définition')
    out.append('// (type et identifiant résultat) non plus, par construction de la table.')
    out.append('// largeur_lit : largeur en mots des littéraux des paires d\'OpSwitch — celle du type du')
    out.append('// sélecteur (1 jusqu\'à 32 bits, 2 pour 64 bits). Le seul élément dont la largeur dépend du')
    out.append('// type ; l\'appelant la déduit d\'OpTypeInt s\'il veut scruter les étiquettes exactement.')
    out.append('template <typename F>')
    out.append('inline void spirv_pour_chaque_idref(uint16_t op, const uint32_t* ops, size_t n, F&& visiteur,')
    out.append('                                    uint32_t largeur_lit = 1) {')
    out.append('    using namespace vkrscan;')
    out.append('    const EntreeMotif* e = trouve_motif(op);')
    out.append('    size_t pos = 0, el = 0;')
    out.append('    // OpSpecConstantOp : les trois opérations composites ont des indices littéraux.')
    out.append('    // Le motif imbriqué décrit déjà ces opérandes, après le couple type/résultat.')
    out.append('    if (op == 52 && n >= 3 && (ops[2] == 79 || ops[2] == 81 || ops[2] == 82)) {')
    out.append('        e = trouve_motif((uint16_t)ops[2]);')
    out.append('        pos = 3;')
    out.append('        el = 2;')
    out.append('    }')
    out.append('    if (!e) {')
    out.append('        for (; pos < n; pos++) visiteur(ops[pos]);   // opcode inconnu : scrutin total')
    out.append('        return;')
    out.append('    }')
    out.append('    const uint8_t* motif = motifs + e->off;')
    out.append('    size_t nel = e->n;')
    out.append('    while (pos < n) {')
    out.append('        if (el >= nel) {')
    out.append('            for (; pos < n; pos++) visiteur(ops[pos]);   // queue inattendue : conservateur')
    out.append('            return;')
    out.append('        }')
    out.append('        uint8_t code = motif[el];')
    out.append('        uint8_t kind = code & 0x3F;')
    out.append('        bool star = (code & 0x40) != 0;')
    out.append('        // un élément se consomme au moins une fois si des opérandes restent ; la répétition')
    out.append('        // finale le fait tourner jusqu\'à épuisement')
    out.append('        bool suite = false;')
    out.append('        do {')
    out.append('            suite = false;')
    out.append('            if (pos >= n) return;')
    out.append('            switch (kind) {')
    out.append('            case 1:   // SKP')
    out.append('            case 7:   // VAR : littéral à largeur de type — la répétition finale épuise les mots')
    out.append('                pos++;')
    out.append('                break;')
    out.append('            case 2:   // ID')
    out.append('                visiteur(ops[pos++]);')
    out.append('                break;')
    out.append('            case 3: { // STR : mots jusqu\'à celui qui porte un octet nul (terminaison bourrée)')
    out.append('                while (pos < n) {')
    out.append('                    uint32_t w = ops[pos++];')
    out.append('                    if ((w & 0xFF000000u) == 0 || (w & 0x00FF0000u) == 0 ||')
    out.append('                        (w & 0x0000FF00u) == 0 || (w & 0x000000FFu) == 0)')
    out.append('                        break;')
    out.append('                }')
    out.append('                break;')
    out.append('            }')
    out.append('            case 4: { // PLID : littéral (largeur_lit mots, type du sélecteur) puis référence')
    out.append('                for (uint32_t w = 0; w < largeur_lit && pos < n; w++) pos++;')
    out.append('                if (pos < n) visiteur(ops[pos++]);')
    out.append('                break;')
    out.append('            }')
    out.append('            case 5:   // PIDI : deux références')
    out.append('                if (pos < n) visiteur(ops[pos++]);')
    out.append('                if (pos < n) visiteur(ops[pos++]);')
    out.append('                break;')
    out.append('            case 6:   // PIDL : référence puis littéral (OpGroupMemberDecorate)')
    out.append('                if (pos < n) visiteur(ops[pos++]);')
    out.append('                if (pos < n) pos++;')
    out.append('                break;')
    out.append('            default: {  // 8+n : énumération à paramètres')
    out.append('                if (kind < 8) { pos++; break; }')
    out.append('                const TableEnum& te = tables_enums[kind - 8];')
    out.append('                uint32_t valeur = ops[pos++];')
    out.append('                if (te.bits) {')
    out.append('                    // masque de bits : chaque bit levé consomme ses paramètres dans l\'ordre croissant')
    out.append('                    bool inconnu = false;')
    out.append('                    for (uint32_t b = 0; b < 32 && !inconnu; b++) {')
    out.append('                        if (!(valeur & (1u << b))) continue;')
    out.append('                        const EntreeEnum* it = te.debut;')
    out.append('                        for (; it != te.fin; ++it)')
    out.append('                            if (it->valeur == (1u << b)) break;')
    out.append('                        if (it == te.fin) { inconnu = true; break; }')
    out.append('                        for (const uint8_t* pp = params_blob + it->off; *pp && pos < n; pp++) {')
    out.append('                            if (*pp == 3) {   // chaîne littérale : jusqu\'au mot qui porte un octet nul')
    out.append('                                while (pos < n) {')
    out.append('                                    uint32_t w = ops[pos++];')
    out.append('                                    if ((w & 0xFF000000u) == 0 || (w & 0x00FF0000u) == 0 ||')
    out.append('                                        (w & 0x0000FF00u) == 0 || (w & 0x000000FFu) == 0)')
    out.append('                                        break;')
    out.append('                                }')
    out.append('                                continue;')
    out.append('                            }')
    out.append('                            if (*pp == 2) visiteur(ops[pos]);')
    out.append('                            pos++;')
    out.append('                        }')
    out.append('                    }')
    out.append('                    if (inconnu) {')
    out.append('                        for (; pos < n; pos++) visiteur(ops[pos]);   // bit inconnu : conservateur')
    out.append('                        return;')
    out.append('                    }')
    out.append('                } else {')
    out.append('                    const EntreeEnum* it = te.debut;')
    out.append('                    for (; it != te.fin; ++it)')
    out.append('                        if (it->valeur == valeur) break;')
    out.append('                    if (it == te.fin) {')
    out.append('                        for (; pos < n; pos++) visiteur(ops[pos]);   // valeur inconnue : conservateur')
    out.append('                        return;')
    out.append('                    }')
    out.append('                    for (const uint8_t* pp = params_blob + it->off; *pp && pos < n; pp++) {')
    out.append('                        if (*pp == 3) {   // chaîne littérale : jusqu\'au mot qui porte un octet nul')
    out.append('                            while (pos < n) {')
    out.append('                                uint32_t w = ops[pos++];')
    out.append('                                if ((w & 0xFF000000u) == 0 || (w & 0x00FF0000u) == 0 ||')
    out.append('                                    (w & 0x0000FF00u) == 0 || (w & 0x000000FFu) == 0)')
    out.append('                                    break;')
    out.append('                            }')
    out.append('                            continue;')
    out.append('                        }')
    out.append('                        if (*pp == 2) visiteur(ops[pos]);')
    out.append('                        pos++;')
    out.append('                    }')
    out.append('                }')
    out.append('                break;')
    out.append('            }')
    out.append('            }')
    out.append('            suite = star && pos < n;')
    out.append('        } while (suite);')
    out.append('        if (!star) el++;')
    out.append('        else return;   // l\'élément répété est toujours le dernier : le motif est épuisé')
    out.append('    }')
    out.append('}')
    out.append('')
    while out and not out[-1]:
        out.pop()   # pas de lignes vides en fin de fichier (git diff --check)
    sys.stdout.write('\n'.join(out) + '\n')
    if conservateurs:
        sys.stderr.write('opcodes en repli conservateur (structure inattendue) : %r\n' % conservateurs)
    sys.stderr.write('motifs: %d opcodes, blob %d octets ; enums à paramètres: %s\n'
                     % (len(entrees_table), len(blob), noms_enp))


if __name__ == '__main__':
    genere()
