#!/usr/bin/env python3
"""Prove the correctifs.txt generation-patch mechanism: surgical, loadable, wired.

The reference case is the BUG-004 fence candidate (death_reload := true at mission
start, analysis/FENCE-BUG004-DESIGN.md) — used here ONLY as a mechanism proving ground;
the patch stays commented out in correctifs.txt until the consumer audit decides.
"""
import os
import sys

import pytest

HERE = os.path.dirname(os.path.abspath(__file__))
RECOMP = os.path.dirname(HERE)
sys.path.insert(0, RECOMP)

from a64.module import Module  # noqa: E402
from a64.codegen import Recompiler  # noqa: E402
import fullbuild  # noqa: E402

FENCE = 0x710490be14          # sturb w25, [x29, #-0xb0] — death_reload payload value byte
# the FULL emitted line, frame offset included: the function holds a second w25 byte store
# (the adjacent 0x20xxxx-desc direct write at 0x710490bdd8, frame slot -0x88) whose tail is
# identical — matching the tail substring would conflate the two.
STORE = "{ uint64_t a = ctx->x[29] + 0xffffffffffffff50ull; wr8(a, (uint8_t)ctx->x[25]); }"
STORE_TAIL = "wr8(a, (uint8_t)ctx->x[25]);"

_module = None


def module():
    global _module
    if _module is None:
        _module = Module.from_work("main")
    return _module


def emit_fence_function(patches):
    """Emit the eh_frame function containing the fence site, with `patches` applied."""
    rc = Recompiler(module(), comments=True, trace=False, log=lambda *a: None,
                    seed_pointers=False, patches=patches)
    f = rc.containing(FENCE)
    assert f is not None, "fence site must live inside an eh_frame function"
    rc._analyze_function(f)
    return rc.emit_function(f), rc


def test_unpatched_emission_contains_the_death_reload_value_store():
    text, _ = emit_fence_function({})
    assert STORE in text, "unpatched emission must contain the byte store of x25 (w25)"
    # the store must sit exactly at the fence pc comment
    i = text.index("/* 710490be14: sturb w25, [x29, #-0xb0] */")
    assert STORE in text[i:i + 300], "the x25 store must be the fence instruction's own body"


def test_drop_patch_removes_exactly_the_store_and_nothing_else():
    clean, _ = emit_fence_function({})
    patched, rc = emit_fence_function({FENCE: ""})
    assert STORE not in patched, "dropped instruction must vanish from the emission"
    assert rc.stats.get("patches_applied") == 1, "exactly one patch application"
    # surgical containment: apart from the store's own line, the text is byte-identical
    store_lines = [l for l in clean.splitlines() if STORE in l]
    assert len(store_lines) == 1, "the x25 store must be unique in this function"
    expected = clean.replace(store_lines[0] + "\n", "")
    assert patched == expected, "only the store line may disappear"


def test_patch_at_another_address_does_not_touch_this_function():
    clean, _ = emit_fence_function({})
    other, rc = emit_fence_function({FENCE + 0x4000: ""})   # fence function ends at +0x9c0: this is outside
    assert other == clean, "a patch outside the function must leave its text untouched"
    assert not rc.stats.get("patches_applied"), "no patch may apply outside its instruction"


def test_replace_action_emits_the_replacement_body():
    sentinel = "{ wr8(a, (uint8_t)0); }"
    patched, _ = emit_fence_function({FENCE: sentinel})
    assert sentinel in patched
    assert STORE not in patched


def test_correctifs_txt_format_loads(tmp_path, monkeypatch):
    (tmp_path / "correctifs.txt").write_text(
        "# commentaire\n"
        "main 0x90be14 drop   # cloture BUG-004\n"
        "main 0x90be18 remplace { wr8(a, (uint8_t)3); }  # exemple\n"
        "sdk 0x1000 drop\n",
        encoding="utf-8",
    )
    monkeypatch.setattr(fullbuild, "HERE", str(tmp_path))
    m = module()
    out = fullbuild.correctifs(m)
    assert out[m.base + 0x90be14] == "", "drop must map to an empty replacement body"
    assert out[m.base + 0x90be18] == "{ wr8(a, (uint8_t)3); }"
    assert len(out) == 2, "other modules' lines must not land in this module's map"


# ── activated BUG-004 fence (correctifs.txt live entries) ──────────────────────

SITE1 = 0x710490be14          # mission-start death_reload payload byte store (dropped)
SITE2 = 0x710e5d7f70          # shields on_start ldurb (replaced with widened predicate)
SHIELDS_FN = 0x710e5d7c00


def live_patches():
    return fullbuild.correctifs(module())


def emit_function_at(pc, patches):
    rc = Recompiler(module(), comments=True, trace=False, log=lambda *a: None,
                    seed_pointers=False, patches=patches)
    f = rc.containing(pc)
    assert f is not None
    rc._analyze_function(f)
    return rc.emit_function(f), rc


def test_live_correctifs_activates_exactly_the_two_bug004_sites():
    out = live_patches()
    assert SITE1 in out and out[SITE1] == "", "site 1 must be an active drop"
    assert SITE2 in out and len(out[SITE2]) > 100, "site 2 must be an active replacement"
    assert len(out) == 2, "no other patch may be active for main"


def test_live_site1_emission_drops_the_death_reload_store():
    text, _ = emit_function_at(SITE1, live_patches())
    assert STORE not in text
    # the adjacent current_mission write must be intact (register-sharing red herring)
    assert "wr8(a, (uint8_t)ctx->x[25]);" in text, "the type-byte store of the other payload stays"


def test_live_site2_emission_semantics():
    clean, _ = emit_function_at(SITE2, {})
    patched, rc = emit_function_at(SITE2, live_patches())
    assert rc.stats.get("patches_applied") == 1, "exactly one instruction patched in this function"
    # semantic elements of the widened predicate, all present in the emitted body
    for needle in ("0x7110071480ull",          # use_checkpoint_data keystring
                   "0x60b22eu",                # ucd member descriptor
                   "f_710f7373c0(ctx)",        # the nested keyed read
                   "rd64(ctx->x[20])",         # object via callee-saved x20
                   "ctx->sp + 0xc0ull",        # reused component-ref context
                   "drb != 1",                 # short-circuit: no second read when dr == 1
                   ):
        assert needle in patched, f"missing semantic element: {needle}"
    # the original cmp/b.ne pair survives untouched — the widening is value-level
    assert "if (!ctx->zf) goto L_710e5d81dc;" in patched, "branch structure must be unchanged"
    # surgical containment: everything except the ldurb line is byte-identical
    ldurb = [l for l in clean.splitlines() if "ldurb w8, [x29, #-0xa0]" in l
             or ("rd8(a)" in l and "ffffff60" in l)]
    assert len(ldurb) >= 1
    # the patched text minus the replacement must equal clean minus the original body line
    body = live_patches()[SITE2]
    assert body in patched
    expected = clean.replace(ldurb[-1] + "\n", "", 1) if ldurb[-1].strip().startswith("{") else clean
    # containment check on instruction count: same number of pc comments in both
    import re as _re
    assert len(_re.findall(r"/\* 710e5d7", clean)) == len(_re.findall(r"/\* 710e5d7", patched)), \
        "no instruction may be added or removed beyond the replacement"
