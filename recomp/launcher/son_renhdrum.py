#!/usr/bin/env python3
"""Construit la table binaire des sons du jeu pour le haut-parleur de la manette (RenHDrum).

  python -u son_renhdrum.py --nup <jeu.nup> [--out build/full/renhdrum_snd.bin]

Lit uniquement romfs/data.zip de la copie du joueur (via DataZip de recomp/shaders/romfs_shaders.py) :
  - parcourt toutes les banques Wwise (.bnk : BKHD/DIDX/DATA/HIRC v154) et les chaînes VIPR/JSON/STID ;
  - retrouve les noms d'événements et de bus par FNV-1 32 bits en minuscules ;
  - classe chaque événement dans WEAPON / HIT / ENV / UI selon son nom et son bus (le reste est ignoré) ;
  - suit Event -> Action Play -> Switch (player=self ou mp_everyone, split_screen=none, wing_status=not_broken),
    Blend (garde la couche audio la plus volumineuse hors bus motion_master / rumble_* / lfe_*),
    Random/Sequence (toutes les variantes), codecs 0x3041 (Wwise Opus) et 0x8311 (Wwise PTADPCM) seulement ;
  - écrit build/full/renhdrum_snd.bin (RHSND1), jamais suivi dans git.
"""
import argparse
from collections import Counter, defaultdict
import os
import re
import struct
import sys

ICI = os.path.dirname(os.path.abspath(__file__))
RECOMP = os.path.dirname(ICI)
SHADERS = os.path.join(RECOMP, "shaders")
if SHADERS not in sys.path:
    sys.path.insert(0, SHADERS)

import romfs_shaders  # noqa: E402  (fournit DataZip et lz4.block déjà requis par shaders)

# Valeurs numériques des classes RenHDrum (recomp/runtime/renhdrum/renhdrum.h)
CLS_WEAPON = 2
CLS_HIT = 3
CLS_UI = 5
CLS_ENV = 7

CLS_NOMS = {
    CLS_WEAPON: "WEAPON",
    CLS_HIT: "HIT",
    CLS_ENV: "ENV",
    CLS_UI: "UI",
}

CODEC_OPUS = 0x3041
CODEC_PTADPCM = 0x8311
PLUGIN_OPUS = 0x00140001
PLUGIN_PTADPCM = 0x00020001

MOT_CLE_RE = re.compile(rb"[A-Za-z0-9_]{2,96}")


def fnv1_32(s: bytes) -> int:
    """Hachage Wwise FNV-1 32 bits en minuscules."""
    h = 0x811C9DC5
    for b in s:
        if 65 <= b <= 90:
            b += 32
        h = (h * 0x01000193) & 0xFFFFFFFF
        h ^= b
    return h


def fnv1a_64(s: str) -> int:
    """Hachage VFS du jeu (FNV-1a 64 bits en minuscules) pour retrouver les .wem externes."""
    h = 0xCBF29CE484222325
    for b in s.lower().encode("ascii"):
        h ^= b
        h = (h * 0x100000001B3) & 0xFFFFFFFFFFFFFFFF
    return h


ID_PLAYER = fnv1_32(b"player")
ID_SELF = fnv1_32(b"self")
ID_MP_EVERYONE = fnv1_32(b"mp_everyone")
ID_SPLIT_SCREEN = fnv1_32(b"split_screen")
ID_NONE = fnv1_32(b"none")
ID_WING_STATUS = fnv1_32(b"wing_status")
ID_NOT_BROKEN = fnv1_32(b"not_broken")


def parse_node_bus_and_parent(otype: int, body: bytes):
    """Extrait (OverrideBusId, DirectParentId) de NodeBaseParams pour T2/T5/T6/T7/T9 (HIRC v154)."""
    if otype == 2:
        if len(body) < 34:
            return 0, 0
        nfx = body[23]
        if body[22] in (0, 1) and nfx > 0 and 24 + 1 + nfx * 6 + 10 <= len(body):
            return struct.unpack_from("<II", body, 24 + 1 + nfx * 6 + 2)
        return struct.unpack_from("<II", body, 26)
    if otype in (5, 6, 7, 9):
        if len(body) < 16:
            return 0, 0
        nfx = body[5]
        if nfx > 0 and 6 + 1 + nfx * 6 + 10 <= len(body):
            return struct.unpack_from("<II", body, 6 + 1 + nfx * 6 + 2)
        return struct.unpack_from("<II", body, 8)
    return 0, 0


def parse_t6(body: bytes, objs: dict, global_objs: dict):
    """Analyse un Switch Container (T6) et renvoie (grp_id, def_sw, children, switch_packages)."""
    if len(body) < 24:
        return None
    nfx = body[5]
    p = 6 + (1 + nfx * 6 if nfx > 0 else 0) + 10
    for o in range(p, len(body) - 18):
        if body[o] not in (0, 1):
            continue
        grp_id, def_sw = struct.unpack_from("<II", body, o + 1)
        if body[o + 9] not in (0, 1):
            continue
        nch = struct.unpack_from("<I", body, o + 10)[0]
        if nch == 0 or nch > 64 or o + 14 + nch * 4 + 4 > len(body):
            continue
        ch = list(struct.unpack_from(f"<{nch}I", body, o + 14))
        if not all((c in objs or c in global_objs) for c in ch):
            continue
        q = o + 14 + nch * 4
        npkg = struct.unpack_from("<I", body, q)[0]
        if npkg == 0 or npkg > 64:
            continue
        q += 4
        pkgs = []
        ok = True
        for _ in range(npkg):
            if q + 8 > len(body):
                ok = False
                break
            sw_val, nn = struct.unpack_from("<II", body, q)
            q += 8
            if nn > 64 or q + nn * 4 > len(body):
                ok = False
                break
            nodes = list(struct.unpack_from(f"<{nn}I", body, q))
            q += nn * 4
            pkgs.append((sw_val, nodes))
        if ok and q + 4 <= len(body):
            return grp_id, def_sw, ch, pkgs
    return None


def classify_step7(name: str, nbanks: int) -> str:
    """Classement par mots-clés (base) issu de l'analyse des 278 événements joués."""
    if nbanks == 13 or name in ("_stop_vo_am",) or re.match(r"^(co\d+|xx\d+|mb_co_me_\d+)$", name):
        return "giong"
    if name.startswith("mu_"):
        return "nhac"
    if name.startswith("ui_") or name == "menu_holo_table_open":
        return "ui"
    if name.startswith("amb_") or name in (
        "briefing_room_quad_amb", "briefing_room_telemetry_loop_2",
        "briefing_room_scifi_loop_deep_1", "briefing_room_scifi_loop_deep_2",
        "corneria_fire_burning_loop", "corneria_waterfall_loop",
        "corneria_eclipse_morse_code_loop", "corneria_random_explosions_emitter",
        "venom_1_object_pass_by",
    ):
        return "moitruong"
    if name in (
        "arwing_charge_shot_charging_start", "arwing_charge_shot_release",
        "arwing_shoot_laser_level_1", "arwing_shoot_laser_level_2", "arwing_shoot_laser_level_3",
        "arwing_shoot_charge_shot", "arwing_charge_locked_on", "arwing_charge_shot_charged",
        "arwing_shoot_bomb", "arwing_laser_cannon_open", "arwing_laser_cannon_close",
    ):
        return "ban"
    if name in (
        "shot_hit_enemy_shield", "shot_hit_enemy", "shot_hit_teammate",
        "granga_impact_body", "granga_impact_backpack", "corneria_door_impact",
    ):
        return "trungdich"
    if "laser_impact" in name or "beam_impact" in name:
        return "trungdich" if name.startswith("vehicle_") else "khac"
    if any(k in name for k in ("expl", "kill_enemy", "death_blow", "door_destroy", "pillar_fall", "legtakedown", "blastoff_leg")):
        return "no"
    if name in (
        "arwing_takehit", "arwing_left_wing_break", "arwing_right_wing_break",
        "arwing_mute_wing_break_temporarily", "arwing_wing_repaired", "arwing_death_spiral",
    ):
        return "trung"
    if any(k in name for k in ("collision", "ground_contact")):
        return "va"
    if name.startswith("arwing_") and any(k in name for k in ("engine", "boost", "brake", "roll", "somersault", "u_turn")):
        return "dongco"
    return "khac"


def classify_event(name: str, nbanks: int, bus_names: list[str]) -> int:
    """Classement complet nom + bus -> constante RENHDRUM_SND_* (0 si ignoré)."""
    if name.startswith(("stop_", "mute_", "unmute_", "pause_", "resume_", "reset_")):
        return 0
    g7 = classify_step7(name, nbanks)
    if g7 != "khac":
        if name.startswith(("cin_", "mb_")) and g7 in ("ban", "no", "va", "trung", "trungdich", "dongco"):
            return 0
        return {
            "ban": CLS_WEAPON,
            "trungdich": CLS_HIT,
            "trung": CLS_HIT,
            "no": CLS_HIT,
            "va": CLS_HIT,
            "dongco": CLS_ENV,
            "ui": CLS_UI,
        }.get(g7, 0)

    bset = set(bus_names)
    if any(b.startswith("vo_") for b in bset):
        return 0
    if any(b in (
        "music_master", "music_excluded", "cutscene", "cutscene_no_stop_all",
        "cutscene_intros", "cutscene_results", "bosses", "themes",
        "player_down", "menu", "menu_title_screen", "levels",
        "levels_metered", "multi_player", "mp_menus", "mp_levels",
        "mp_intros", "mp_results",
    ) for b in bset):
        return 0
    if any(b in (
        "ui_not_pausable", "ui_pausable", "ui_mp", "hud",
        "hud_challenge_mode", "hud_comms", "collectibles", "mp_collectibles",
    ) for b in bset) and not name.startswith("mb_"):
        return CLS_UI
    if any(b in (
        "amb", "amb_3d", "amb_2d", "amb_2d_quad_loop",
        "amb_3d_generic_explosions", "amb_3d_bolse_mech_structure",
        "briefing_room", "briefing_room_quad", "briefing_room_loops",
        "mp_amb_2d", "mp_amb_3d", "mp_amb_quad",
    ) for b in bset) and not any(k in name for k in ("collide", "impact", "expl", "destroy", "takehit")):
        return 0
    if name.startswith(("cin_", "mb_")):
        return 0

    # Armes du joueur (Arwing, Landmaster, Blue Marine et bonus multijoueur)
    if any(b.startswith(("self_weapon", "mp_everyone_veh_weapons")) for b in bset) or (
        name.startswith(("arwing_", "landmaster_", "blue_marine_"))
        and any(k in name for k in ("shoot", "locked_on", "charge_shot"))
    ):
        return CLS_WEAPON

    # Dégâts et collisions du joueur
    if any(b.startswith("self_collision") for b in bset) or name in (
        "landmaster_takehit", "blue_marine_takehit", "shock_damage_layer",
    ):
        return CLS_HIT

    # Moteur et manœuvres du véhicule du joueur (hors survol / cinématiques de planète)
    if any(b.startswith(("self_moveset", "mp_everyone_veh_moveset", "mp_everyone_veh_core_engine")) for b in bset) or (
        name.startswith(("arwing_", "landmaster_", "blue_marine_"))
        and any(k in name for k in ("engine", "boost", "brake", "roll", "somersault", "u_turn", "lift", "land_from_"))
    ):
        if "flyby" not in name and not name.startswith(("sector_", "titania_", "aquas_", "zoness_", "meteo_")):
            return CLS_ENV

    # Impacts sur ennemis et destructions / explosions
    if "shot_hit_enemy" in name or ("takehit" in name and not name.startswith(("arwing_", "landmaster_", "blue_marine_"))) or (
        "impact" in name and (
            name.startswith(("vehicle_", "landmaster_", "blue_marine_", "granga_", "boss_", "zoness_", "corneria_"))
            or "shot" in name
        )
    ):
        return CLS_HIT
    if any(b == "shot_kill_enemy" for b in bset) and any(k in name for k in ("hit", "damage", "take_hit")):
        return CLS_HIT
    if any(b in ("shot_kill_enemy", "boss_death_blow", "mp_enemy_shot_hit_kill") for b in bset) or any(
        k in name for k in ("_death", "_destroy", "_destroyed", "expl")
    ):
        return CLS_HIT

    return 0


def parse_wem_codec(buf: bytes) -> int:
    """Lit wFormatTag dans le bloc fmt d'un WEM RIFF (0 si invalide)."""
    if len(buf) < 12 or buf[:4] != b"RIFF" or buf[8:12] != b"WAVE":
        return 0
    pos = 12
    while pos + 8 <= len(buf):
        ctag = buf[pos:pos + 4]
        csz = struct.unpack_from("<I", buf, pos + 4)[0]
        p = pos + 8
        if ctag == b"fmt " and p + 2 <= len(buf):
            return struct.unpack_from("<H", buf, p)[0]
        pos += 8 + csz + (csz & 1)
    return 0


def construire_table(nup_path: str, out_path: str):
    dz = romfs_shaders.DataZip(nup_path)
    entries_by_name = {e[0]: e for e in dz.entries}

    cands = {}
    json_cands = {}
    bnks = []       # (name, didx, data_off, raw_data, objs)
    buses = {}      # bus_id -> parent_bus_id
    global_objs = {}
    didx_loc = {}   # source_id -> (bnk_idx, woff, wlen)

    total_ent = len(dz.entries)
    print("@info data.zip", flush=True)
    for idx, ent in enumerate(dz.entries):
        if idx % 10000 == 0 and total_ent:
            print(f"@progres {0.75 * idx / total_ent:.3f}", flush=True)
        name, _, _, usz = ent
        if usz < 4:
            continue
        try:
            head = dz.read(ent, limit=64)
        except romfs_shaders.lz4.block.LZ4BlockError:
            continue
        tag4 = head[:4]
        if tag4 == b"BKHD":
            data = dz.read(ent)
            pos = 0
            didx = {}
            objs = {}
            data_off = 0
            while pos + 8 <= len(data):
                ctag = data[pos:pos + 4]
                csz_c = struct.unpack_from("<I", data, pos + 4)[0]
                payload = data[pos + 8:pos + 8 + csz_c]
                if ctag == b"DIDX":
                    for i in range(0, len(payload) - 11, 12):
                        wid, woff, wlen = struct.unpack_from("<III", payload, i)
                        didx[wid] = (woff, wlen)
                elif ctag == b"DATA":
                    data_off = pos + 8
                elif ctag == b"HIRC" and len(payload) >= 4:
                    nobj = struct.unpack_from("<I", payload, 0)[0]
                    hp = 4
                    for _ in range(nobj):
                        if hp + 5 > len(payload):
                            break
                        otype = payload[hp]
                        osize = struct.unpack_from("<I", payload, hp + 1)[0]
                        body = payload[hp + 5:hp + 5 + osize]
                        if len(body) >= 4:
                            oid = struct.unpack_from("<I", body, 0)[0]
                            objs[oid] = (otype, body)
                            global_objs.setdefault(oid, (otype, body))
                            if otype == 8:
                                buses[oid] = struct.unpack_from("<I", body, 4)[0] if len(body) >= 8 else 0
                        hp += 5 + osize
                elif ctag == b"STID" and len(payload) >= 8:
                    cnt = struct.unpack_from("<I", payload, 4)[0]
                    sp = 8
                    for _ in range(cnt):
                        if sp + 5 > len(payload):
                            break
                        blen = payload[sp + 4]
                        bname = payload[sp + 5:sp + 5 + blen]
                        for m in MOT_CLE_RE.findall(bname):
                            ml = m.lower()
                            cands.setdefault(fnv1_32(ml), ml.decode("ascii", "replace"))
                        sp += 5 + blen
                pos += 8 + csz_c
            bidx = len(bnks)
            bnks.append((name, didx, data_off, data, objs))
            if data_off:
                for wid, (woff, wlen) in didx.items():
                    didx_loc.setdefault(wid, (bidx, woff, wlen))
        elif tag4 == b"VIPR":
            data = dz.read(ent)
            for m in MOT_CLE_RE.findall(data):
                ml = m.lower()
                cands.setdefault(fnv1_32(ml), ml.decode("ascii", "replace"))
        elif b"\x00" not in head:
            s = head.lstrip()
            printable = sum(1 for b in head if 32 <= b < 127 or b in (9, 10, 13))
            if s.startswith((b"{", b"[")) or printable >= len(head) * 0.85:
                data = dz.read(ent)
                for m in MOT_CLE_RE.findall(data):
                    ml = m.lower()
                    json_cands.setdefault(fnv1_32(ml), ml.decode("ascii", "replace"))

    for h, v in json_cands.items():
        cands.setdefault(h, v)

    print("@info HIRC", flush=True)
    print("@progres 0.800", flush=True)

    # Arbre global des enfants (DirectParentId) pour les références inter-banques
    global_children = defaultdict(list)
    for oid, (ot, body) in global_objs.items():
        if ot in (2, 5, 6, 7, 9):
            _, par = parse_node_bus_and_parent(ot, body)
            if par:
                global_children[par].append(oid)

    def is_excluded_bus(bid: int) -> bool:
        c = bid
        for _ in range(8):
            if not c:
                break
            nm = cands.get(c, "")
            if nm == "motion_master" or nm.startswith(("rumble_", "lfe_")):
                return True
            c = buses.get(c, 0)
        return False

    def bus_chain_names(bid: int) -> list[str]:
        out, c = [], bid
        while c and len(out) < 8:
            out.append(cands.get(c, f"0x{c:08x}"))
            c = buses.get(c, 0)
        return out

    # Compte le nombre de banques contenant chaque Event (détection des voix multilingues)
    ev_nbanks = Counter()
    for _, _, _, _, objs in bnks:
        for oid, (ot, _) in objs.items():
            if ot == 4:
                ev_nbanks[oid] += 1

    # Cache des entrées .wem externes retrouvées par hachage VFS
    ext_wem_ent = {}

    def source_entry_and_size(src: int, local_didx: dict) -> int:
        if src in local_didx:
            return local_didx[src][1]
        if src in didx_loc:
            return didx_loc[src][2]
        if src not in ext_wem_ent:
            path = f"data/eclipse/audio/eclipse/generatedsoundbanks/switch2/media/{src}.wem"
            hv = f"{fnv1a_64(path):x}"
            ext_wem_ent[src] = entries_by_name.get(hv)
        ent = ext_wem_ent[src]
        return ent[3] if ent else 0

    # Parcours 1 : repérage des événements à retenir + collecte des variantes retenues
    ev_records = []   # (event_id, cls, [source_id, ...])
    seen_events = set()
    needed_sources = set()

    for bidx, (_, didx, _, _, objs) in enumerate(bnks):
        children = defaultdict(list)
        for oid, (ot, body) in objs.items():
            if ot in (2, 5, 6, 7, 9):
                _, par = parse_node_bus_and_parent(ot, body)
                if par:
                    children[par].append(oid)

        def get_obj(oid: int):
            return objs.get(oid) or global_objs.get(oid)

        def get_children(oid: int):
            return children.get(oid) or global_children.get(oid, ())

        def resolve_bus(oid: int) -> int:
            seen, cur = set(), oid
            while cur and cur not in seen:
                seen.add(cur)
                o = get_obj(cur)
                if not o:
                    break
                ot, body = o
                bus, par = parse_node_bus_and_parent(ot, body)
                if bus != 0:
                    return bus
                cur = par
            return 0

        def collect_all_buses(nid: int, seen: set | None = None) -> list[str]:
            if seen is None:
                seen = set()
            if nid in seen:
                return []
            o = get_obj(nid)
            if not o:
                return []
            seen = seen | {nid}
            ot, _ = o
            if ot == 2:
                bid = resolve_bus(nid)
                ch = bus_chain_names(bid)
                return [ch[0]] if ch and "motion_master" not in ch else []
            out = []
            for c in get_children(nid):
                out.extend(collect_all_buses(c, seen))
            return out

        def trace_audio(nid: int, seen: set | None = None):
            if seen is None:
                seen = set()
            if nid in seen:
                return []
            o = get_obj(nid)
            if not o:
                return []
            seen = seen | {nid}
            ot, body = o
            if ot == 2:
                pid = struct.unpack_from("<I", body, 4)[0]
                if pid not in (PLUGIN_OPUS, PLUGIN_PTADPCM):
                    return []
                bid = resolve_bus(nid)
                if is_excluded_bus(bid):
                    return []
                src = struct.unpack_from("<I", body, 9)[0]
                sz = source_entry_and_size(src, didx)
                return [(src, sz)] if sz > 0 else []
            if ot == 6:
                res = parse_t6(body, objs, global_objs)
                if not res:
                    return []
                grp_id, def_sw, ch, pkgs = res
                pkg_map = {sv: nodes for sv, nodes in pkgs}
                if grp_id == ID_PLAYER:
                    chosen = pkg_map.get(ID_SELF) or pkg_map.get(ID_MP_EVERYONE) or pkg_map.get(def_sw) or ch
                elif grp_id == ID_SPLIT_SCREEN:
                    chosen = pkg_map[ID_NONE] if ID_NONE in pkg_map else (pkg_map.get(def_sw) or ch)
                elif grp_id == ID_WING_STATUS:
                    chosen = pkg_map[ID_NOT_BROKEN] if ID_NOT_BROKEN in pkg_map else (pkg_map.get(def_sw) or ch)
                else:
                    chosen = ch
                out = []
                for c in chosen:
                    out.extend(trace_audio(c, seen))
                return out
            if ot == 9:
                # Blend : ne garder que la couche audio la plus volumineuse
                layers = []
                for c in get_children(nid):
                    res = trace_audio(c, seen)
                    if res:
                        layers.append((sum(sz for _, sz in res), max(sz for _, sz in res), res))
                if not layers:
                    return []
                return max(layers, key=lambda x: (x[0], x[1]))[2]
            out = []
            for c in get_children(nid):
                out.extend(trace_audio(c, seen))
            return out

        for oid, (ot, body) in objs.items():
            if ot != 4 or oid in seen_events:
                continue
            seen_events.add(oid)
            ev_name = cands.get(oid, f"0x{oid:08x}")
            cnt = body[4] if len(body) >= 5 else 0
            play_targets = []
            bus_names = []
            for i in range(cnt):
                if 5 + 4 * (i + 1) > len(body):
                    break
                aid = struct.unpack_from("<I", body, 5 + 4 * i)[0]
                act = get_obj(aid)
                if act and act[0] == 3 and len(act[1]) >= 10:
                    ab = act[1]
                    if struct.unpack_from("<H", ab, 4)[0] == 0x0403:  # Play
                        tid = struct.unpack_from("<I", ab, 6)[0]
                        play_targets.append(tid)
                        bus_names.extend(collect_all_buses(tid))

            cls = classify_event(ev_name, ev_nbanks[oid], bus_names)
            if not cls:
                continue

            srcs = []
            for tid in play_targets:
                srcs.extend(s for s, _ in trace_audio(tid))
            uniq = list(dict.fromkeys(srcs))
            if not uniq:
                continue
            if len(uniq) > 255:
                uniq = uniq[:255]
            ev_records.append((oid, cls, uniq))
            needed_sources.update(uniq)

    # Parcours 2 : extraction des WEM RIFF intacts (DIDX/DATA ou .wem externes)
    print("@info WEM", flush=True)
    print("@progres 0.900", flush=True)
    src_blobs = []    # (source_id, codec, wem_bytes)
    src_to_idx = {}

    for src in sorted(needed_sources):
        wem = None
        if src in didx_loc:
            bidx, woff, wlen = didx_loc[src]
            _, _, data_off, raw_data, _ = bnks[bidx]
            wem = raw_data[data_off + woff:data_off + woff + wlen]
        elif src in ext_wem_ent and ext_wem_ent[src] is not None:
            wem = dz.read(ext_wem_ent[src])
        if not wem:
            continue
        codec = parse_wem_codec(wem)
        if codec not in (CODEC_OPUS, CODEC_PTADPCM):
            continue
        src_to_idx[src] = len(src_blobs)
        src_blobs.append((src, codec, wem))

    # Filtrage final si un WEM n'a pas pu être lu, puis tri par event_id
    ev_records.sort(key=lambda r: r[0])
    final_evs = []
    var_indices = []
    cls_counts = Counter()

    for eid, cls, srcs in ev_records:
        idxs = [src_to_idx[s] for s in srcs if s in src_to_idx]
        if not idxs:
            continue
        first_var = len(var_indices)
        var_indices.extend(idxs)
        final_evs.append((eid, cls, len(idxs), first_var))
        cls_counts[cls] += 1

    # Écriture atomique du fichier binaire RHSND1
    os.makedirs(os.path.dirname(os.path.abspath(out_path)), exist_ok=True)
    tmp_path = out_path + ".tmp"
    total_data_bytes = 0
    with open(tmp_path, "wb") as f:
        f.write(struct.pack("<8sIII", b"RHSND1\x00\x00", len(final_evs), len(var_indices), len(src_blobs)))
        for eid, cls, n_var, first_var in final_evs:
            f.write(struct.pack("<IBBHI", eid, cls, n_var, 0, first_var))
        for si in var_indices:
            f.write(struct.pack("<I", si))
        offset = 0
        for src, codec, wem in src_blobs:
            sz = len(wem)
            f.write(struct.pack("<IIII", src, codec, offset, sz))
            offset += sz
        for _, _, wem in src_blobs:
            f.write(wem)
        total_data_bytes = offset
    os.replace(tmp_path, out_path)

    total_size = os.path.getsize(out_path)
    print("@progres 1.000", flush=True)
    print(
        f"renhdrum_snd.bin: WEAPON {cls_counts[CLS_WEAPON]} · HIT {cls_counts[CLS_HIT]} · "
        f"ENV {cls_counts[CLS_ENV]} · UI {cls_counts[CLS_UI]} ({len(final_evs)} events), "
        f"{len(src_blobs)} sources, {total_size / (1024 * 1024):.1f} MB "
        f"(data {total_data_bytes / (1024 * 1024):.1f} MB)",
        flush=True,
    )


def main():
    if hasattr(sys.stdout, "reconfigure"):
        sys.stdout.reconfigure(encoding="utf-8", line_buffering=True)
    ap = argparse.ArgumentParser()
    ap.add_argument("--nup", required=True)
    ap.add_argument("--out", default=os.path.join(RECOMP, "build", "full", "renhdrum_snd.bin"))
    a = ap.parse_args()
    construire_table(a.nup, a.out)


if __name__ == "__main__":
    main()
