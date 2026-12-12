"""Enregistrement structuré des verdicts du banc différentiel, sans données privées."""
import argparse
import contextlib
import io
import json
import os
import sys
import tempfile
import types
import unittest
from unittest import mock

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, ".."))
BENCH = os.path.join(ROOT, "bench")
sys.path.insert(0, ROOT)
sys.path.insert(0, BENCH)

import harness  # noqa: E402


class RecordingBench:
    def __init__(self, *_args):
        self.coverage = set()

    def reset_memory(self, _rng):
        pass

    def random_state(self, _rng):
        return object()


def fuzz_args(mutate):
    return argparse.Namespace(module="demo", base=None, op=None, fp_only=False, limit=0,
                              sample=0, trials=1, mutate=mutate)


def nop_insn(code, word=0xD503201F, pc=0x1000):
    return types.SimpleNamespace(word=word, pc=pc, op="nop", fp=False,
                                 mem_base=None, mem_index=None, code=code)


def fault_fuzz_bench():
    class FuzzBench(RecordingBench):
        def __init__(self, *_args):
            super().__init__()
            self.emu = types.SimpleNamespace(
                run=lambda *_a: ("fault", "fault", None, b"", None))
            self.dll = types.SimpleNamespace(
                call=lambda *_a: ("fault", "fault", None, b"", None))
    return FuzzBench


def run_fuzz(td, insns, mutate):
    """cmd_fuzz entièrement simulé dans td ; renvoie (code retour, stdout, stderr, build)."""
    out, err = io.StringIO(), io.StringIO()
    with mock.patch.object(harness, "ROOT", td), \
            mock.patch.object(harness, "RESULTS", td), \
            mock.patch.object(harness.Module, "from_work", return_value=object()), \
            mock.patch.object(harness, "collect_insns", return_value=insns), \
            mock.patch.object(harness.build, "build", return_value=None) as build_build, \
            mock.patch.object(harness, "Bench", fault_fuzz_bench()):
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
            rc = harness.cmd_fuzz(fuzz_args(mutate))
    return rc, out.getvalue(), err.getvalue(), build_build


class BenchRecordsTest(unittest.TestCase):
    def test_func_results_record_end_status_pairs_and_accepted_outcomes(self):
        args = argparse.Namespace(module="demo", base=None, sample=0, max_closure=0, only=None,
                                  trials=2, max_steps=32, show=1)
        rc = types.SimpleNamespace(roots=None, funcs={0x1000: types.SimpleNamespace(insns=[])})

        class CompareBench(RecordingBench):
            def __init__(self, *_args):
                super().__init__()
                self.m = types.SimpleNamespace(base=0x1000, text_size=0x1000, size=0x2000)
                self.recomp_endings = iter([(7, "fault"), (4, "cible vers 0x1100")])
                self.emu = types.SimpleNamespace(
                    run=lambda *_a: ("fault", "uc fault", object(), b"", None))
                self.dll = types.SimpleNamespace(
                    call=self._recomp_call,
                    dll=types.SimpleNamespace(recomp_has_function=lambda _a: True))

            def _recomp_call(self, *_args):
                status, msg = next(self.recomp_endings)
                return status, msg, object(), b"", None

        with tempfile.TemporaryDirectory() as td, \
                mock.patch.object(harness, "RESULTS", td), \
                mock.patch.object(harness, "build_module_dll", return_value=(rc, "unused.dylib")), \
                mock.patch.object(harness, "Bench", CompareBench):
            with contextlib.redirect_stdout(io.StringIO()):
                self.assertEqual(0, harness.cmd_func(args))
            with open(os.path.join(td, "demo_func.json"), encoding="utf-8") as fp:
                data = json.load(fp)

        self.assertEqual({"fault/fault": 1, "fault/badtarget": 1}, data["end_status"]["pairs"])
        self.assertEqual({"fault/fault": 1, "fault/badtarget": 1}, data["end_status"]["accepted"])
        self.assertEqual({"fault/fault": 1, "fault/badtarget": 1},
                         data["end_status"]["by_verdict"]["PASS"])
        self.assertEqual(2, data["totals"]["PASS"])
        self.assertIn("per_func", data)
        self.assertIn("failures", data)

    def test_fuzz_results_record_end_status_pairs_and_accepted_outcomes(self):
        insn = types.SimpleNamespace(word=0xD503201F, pc=0x1000, op="nop", fp=False,
                                     mem_base=None, mem_index=None, code="")
        args = argparse.Namespace(module="demo", base=None, op=None, fp_only=False, limit=0,
                                  sample=0, trials=1, mutate=None)

        class FuzzBench(RecordingBench):
            def __init__(self, *_args):
                super().__init__()
                self.emu = types.SimpleNamespace(
                    run=lambda *_a: ("fault", "fault", None, b"", None))
                self.dll = types.SimpleNamespace(
                    call=lambda *_a: ("fault", "fault", None, b"", None))

        with tempfile.TemporaryDirectory() as td, \
                mock.patch.object(harness, "ROOT", td), \
                mock.patch.object(harness, "RESULTS", td), \
                mock.patch.object(harness.Module, "from_work", return_value=object()), \
                mock.patch.object(harness, "collect_insns", return_value=[insn]), \
                mock.patch.object(harness.build, "build", return_value=None), \
                mock.patch.object(harness, "Bench", FuzzBench):
            with contextlib.redirect_stdout(io.StringIO()):
                self.assertEqual(0, harness.cmd_fuzz(args))
            with open(os.path.join(td, "demo_fuzz.json"), encoding="utf-8") as fp:
                data = json.load(fp)

        self.assertEqual({"fault/fault": 1}, data["end_status"]["pairs"])
        self.assertEqual({"fault/fault": 1}, data["end_status"]["accepted"])
        self.assertEqual({"fault/fault": 1}, data["end_status"]["by_verdict"]["PASS"])
        self.assertFalse(data["negative_control"])
        self.assertEqual("clean", data["run_kind"])
        self.assertEqual(1, data["totals"]["PASS"])
        self.assertIn("by_op", data)
        self.assertIn("failures", data)

    def test_mutation_control_uses_distinct_result_and_explicit_metadata(self):
        insn = nop_insn("ctx->x[0] = 1;")

        with tempfile.TemporaryDirectory() as td, \
                mock.patch.object(harness, "ROOT", td), \
                mock.patch.object(harness, "RESULTS", td), \
                mock.patch.object(harness.Module, "from_work", return_value=object()), \
                mock.patch.object(harness, "collect_insns", return_value=[insn]), \
                mock.patch.object(harness.build, "build", return_value=None) as build_build, \
                mock.patch.object(harness, "Bench", fault_fuzz_bench()):
            for mutate in (None, ["x[0]=x[1]"]):
                with contextlib.redirect_stdout(io.StringIO()):
                    self.assertEqual(0, harness.cmd_fuzz(fuzz_args(mutate)))

            self.assertEqual(2, build_build.call_count)
            clean_build = build_build.call_args_list[0][0]
            mutated_build = build_build.call_args_list[1][0]
            self.assertNotEqual(clean_build[0], mutated_build[0])  # source générée
            self.assertNotEqual(clean_build[1], mutated_build[1])  # dylib/DLL
            self.assertNotEqual(clean_build[2], mutated_build[2])  # objets

            clean_path = os.path.join(td, "demo_fuzz.json")
            mutated_path = os.path.join(td, "demo_fuzz_mutated.json")
            self.assertTrue(os.path.exists(clean_path))
            self.assertTrue(os.path.exists(mutated_path))
            with open(clean_path, encoding="utf-8") as fp:
                clean = json.load(fp)
            with open(mutated_path, encoding="utf-8") as fp:
                mutated = json.load(fp)
            with open(os.path.join(td, "out", "fuzz_demo", "fuzz.cpp"), encoding="utf-8") as fp:
                clean_cpp = fp.read()
            with open(os.path.join(td, "out", "fuzz_demo_mutated", "fuzz.cpp"),
                      encoding="utf-8") as fp:
                mutated_cpp = fp.read()

        self.assertFalse(clean["negative_control"])
        self.assertEqual("clean", clean["run_kind"])
        self.assertEqual([], clean["mutations"])
        self.assertTrue(mutated["negative_control"])
        self.assertEqual("negative_mutation_control", mutated["run_kind"])
        self.assertEqual(["x[0]=x[1]"], mutated["mutations"])
        # la mutation demandée change réellement le code généré (contrôle non vacu)
        self.assertIn("ctx->x[0] = 1;", clean_cpp)
        self.assertNotIn("ctx->x[0] = 1;", mutated_cpp)
        self.assertIn("ctx->x[1] = 1;", mutated_cpp)
        # preuve d'application exacte, additive et présente dans les deux runs
        self.assertEqual({"total_substitutions": 0, "instructions_affected": 0,
                          "per_mutation": [], "source_differs_from_clean": False},
                         clean["mutation_application"])
        self.assertEqual(1, mutated["mutation_application"]["total_substitutions"])
        self.assertEqual(1, mutated["mutation_application"]["instructions_affected"])
        self.assertIs(True, mutated["mutation_application"]["source_differs_from_clean"])

    def test_vacuous_mutation_control_is_refused_before_building(self):
        # une mutation qui ne correspond à aucun code généré ne compile ni ne s'exécute pas :
        # la run serait identique à la run propre et ne pourrait pas passer pour un contrôle.
        insn = nop_insn("ctx->x[0] = 1;")
        with tempfile.TemporaryDirectory() as td:
            rc, out, err, build_build = run_fuzz(td, [insn], ["zz=yy"])
            self.assertNotEqual(0, rc)
            build_build.assert_not_called()
            self.assertFalse(os.path.exists(os.path.join(td, "demo_fuzz_mutated.json")))
        self.assertIn("zz=yy", err)
        self.assertIn("0 substitution", err)

    def test_self_replacing_mutation_control_is_refused_before_building(self):
        # OLD=NEW identiques : les substitutions sont comptées (1 occurrence) mais aucun octet
        # de la source générée ne change ; le contrôle serait identique à la run propre et
        # doit être refusé exactement comme une mutation qui ne correspond à rien.
        insn = nop_insn("ctx->x[0] = 1;")
        with tempfile.TemporaryDirectory() as td:
            rc, out, err, build_build = run_fuzz(td, [insn], ["x[0]=x[0]"])
            self.assertNotEqual(0, rc)
            build_build.assert_not_called()
            self.assertFalse(os.path.exists(os.path.join(td, "demo_fuzz_mutated.json")))
        self.assertIn("x[0]=x[0]", err)
        self.assertIn("identique", err)

    def test_reverting_mutation_chain_control_is_refused_before_building(self):
        # x[0]=x[1] puis x[1]=x[0] : 2 substitutions comptées mais la chaîne ramène le texte
        # à l'identique (le code ne contient aucun x[1] propre) — refusé malgré les compteurs.
        insn = nop_insn("ctx->x[0] = 1;")
        with tempfile.TemporaryDirectory() as td:
            rc, out, err, build_build = run_fuzz(td, [insn], ["x[0]=x[1]", "x[1]=x[0]"])
            self.assertNotEqual(0, rc)
            build_build.assert_not_called()
            self.assertFalse(os.path.exists(os.path.join(td, "demo_fuzz_mutated.json")))
        self.assertIn("identique", err)

    def test_effective_mutation_control_records_exact_application_evidence(self):
        insns = [nop_insn("ctx->x[0] = ctx->x[1];"),
                 nop_insn("ctx->x[0] += ctx->x[0];", word=0xD503203F, pc=0x1004)]
        with tempfile.TemporaryDirectory() as td:
            rc, out, err, build_build = run_fuzz(td, insns, ["x[0]=x[2]"])
            self.assertEqual(0, rc)
            with open(os.path.join(td, "demo_fuzz_mutated.json"), encoding="utf-8") as fp:
                data = json.load(fp)
            with open(os.path.join(td, "out", "fuzz_demo_mutated", "fuzz.cpp"),
                      encoding="utf-8") as fp:
                cpp = fp.read()
        self.assertTrue(data["negative_control"])
        self.assertEqual("negative_mutation_control", data["run_kind"])
        self.assertEqual(2, data["totals"]["PASS"])  # 2 instructions × 1 essai
        application = data["mutation_application"]
        self.assertEqual(3, application["total_substitutions"])       # 1 + 2 occurrences
        self.assertEqual(2, application["instructions_affected"])
        self.assertEqual([{"mutation": "x[0]=x[2]", "substitutions": 3,
                           "instructions_affected": 2}], application["per_mutation"])
        self.assertIs(True, application["source_differs_from_clean"])
        # la source générée porte réellement la corruption demandée
        self.assertIn("ctx->x[2] = ctx->x[1];", cpp)
        self.assertIn("ctx->x[2] += ctx->x[2];", cpp)
        self.assertNotIn("x[0]", cpp)

    def test_partially_vacuous_mutation_is_recorded_but_control_proceeds(self):
        # une mutation effective suffit à corrompre la DLL : la run reste un contrôle valide,
        # mais la mutation sans effet est comptée explicitement et signalée.
        insn = nop_insn("ctx->x[0] = 1;")
        with tempfile.TemporaryDirectory() as td:
            rc, out, err, build_build = run_fuzz(td, [insn], ["x[0]=x[1]", "zz=yy"])
            self.assertEqual(0, rc)
            with open(os.path.join(td, "demo_fuzz_mutated.json"), encoding="utf-8") as fp:
                data = json.load(fp)
        application = data["mutation_application"]
        self.assertEqual(1, application["total_substitutions"])
        self.assertEqual(1, application["instructions_affected"])
        self.assertEqual([
            {"mutation": "x[0]=x[1]", "substitutions": 1, "instructions_affected": 1},
            {"mutation": "zz=yy", "substitutions": 0, "instructions_affected": 0},
        ], application["per_mutation"])
        self.assertIs(True, application["source_differs_from_clean"])
        self.assertIn("zz=yy", err)


if __name__ == "__main__":
    unittest.main()
