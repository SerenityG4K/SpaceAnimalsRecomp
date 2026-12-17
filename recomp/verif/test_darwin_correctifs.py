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
