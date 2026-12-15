#!/usr/bin/env python3
"""Regression tests for compiler-environment invalidation of generated-object caches.

MACOS-PORT-PLAN gate 1: after a successful object build, changing the compiler, SDK,
deployment target or architecture must rebuild rather than reuse the object. The batch
path (fullbuild.py::_gen, which decides reuse for the ~850 generated batches) must key
objects on build.environnement_compilation exactly like compile_one does, and it must use
the very compiler selected by build_module, not a recomputed possibly different one.

The harness needs no private input: a fake recompiler emits deterministic synthetic C++
in place of the game-derived batches, and wrapper scripts around the real clang++ stand
for two different toolchains. Compilation itself is only exercised through compile_one,
never through a module build.

Run from the repository root:
    python3 -m unittest recomp/verif/test_darwin_fullbuild_cache.py
"""
import os
import shlex
import subprocess
import stat
import sys
import tempfile
import unittest
from unittest import mock

HERE = os.path.dirname(os.path.abspath(__file__))
RECOMP = os.path.dirname(HERE)
sys.path.insert(0, RECOMP)

import build  # noqa: E402
import fullbuild  # noqa: E402
import plateforme  # noqa: E402

PAYLOAD = b"// synthetic batch, deterministic across generations\nvoid f_1000(void* ctx) { (void)ctx; }\n"


class FakeFunc:
    """Minimal stand-in for a64.codegen.Function as used by fullbuild._gen."""

    def __init__(self, start):
        self.start = start
        self.oublie = 0

    def oublier(self):
        self.oublie += 1


class FakeRC:
    """Stand-in for the fullbuild recompiler: writes one deterministic source file per batch.

    fullbuild._gen only needs write(), funcs[a].oublier(), cache.clear() and the _apply()
    bookkeeping attributes (communes, new); no module image or rtld is involved.
    """

    def __init__(self, chunk, payload=PAYLOAD):
        self.funcs = {a: FakeFunc(a) for a in chunk}
        self.cache = {}
        self.new = []
        self.communes = set()
        self.payload = payload

    def write(self, srcdir, chunk, per_file, prefix, dispatch=False):
        os.makedirs(srcdir, exist_ok=True)
        path = os.path.join(srcdir, prefix + ".cpp")
        with open(path, "wb") as f:
            f.write(self.payload)
        return [path]


def ecrire_compilo_factice(racine, nom, variante, vrai_cxx):
    """Wrapper script around the real clang++ with its own --version output: a distinct
    compiler identity (path, driver file, displayed version) that still compiles for real."""
    chemin = os.path.join(racine, nom)
    with open(chemin, "w", encoding="utf-8", newline="\n") as f:
        f.write("#!/bin/sh\n"
                'if [ "$1" = "--version" ] && [ $# -eq 1 ]; then\n'
                f'    echo "cache-test clang variant {variante}"\n'
                "    exit 0\n"
                "fi\n"
                f"exec {shlex.quote(vrai_cxx)} \"$@\"\n")
    fstat = os.stat(chemin)
    os.chmod(chemin, fstat.st_mode | stat.S_IXUSR | stat.S_IXGRP | stat.S_IXOTH)
    return chemin


def preparer_runtime_factice(racine):
    """Install-like <racine>/recomp/runtime with the three headers read by the object key."""
    runtime = os.path.join(racine, "recomp", "runtime")
    os.makedirs(runtime, exist_ok=True)
    for nom in ("cpu.h", "simd.h", "clang_compat.h"):
        with open(os.path.join(runtime, nom), "w", encoding="utf-8", newline="\n") as f:
            f.write(f"/* {nom}: contenu identique d'une installation à l'autre */\n")
    return runtime


def drapeaux_avec_runtime(runtime):
    """Generated-code-shaped flags whose raw spelling carries the runtime's absolute path."""
    return ["-std=c++17", "-O2", "-I" + runtime,
            "-include", os.path.join(runtime, "clang_compat.h"), "-w"]


def ecrire_compilo_dans_install(racine, variante, vrai_cxx):
    """A compiler bundled in the install tree, at <racine>/outils/bin/cxx-interne."""
    dossier = os.path.join(racine, "outils", "bin")
    os.makedirs(dossier, exist_ok=True)
    return ecrire_compilo_factice(dossier, "cxx-interne", variante, vrai_cxx)


def oublier_memo_compilo(cxx, flags):
    """Drop the per-process memo of environnement_compilation.

    The memo lives for one build process; a toolchain/SDK/deployment change happens between
    two build processes, so a test that simulates such a change must drop it to reproduce
    what the next build process will compute. The key shape is internal to build.py (and
    deliberately changed when flags left the environment fingerprint), so the tests clear
    the small process-local table rather than duplicating that shape here.
    """
    del cxx, flags   # kept in the signature because every call already reads as compiler+flags
    build._ENV_COMPILATEUR.clear()


class MemoTestBase(unittest.TestCase):
    def setUp(self):
        super().setUp()
        self._memo = dict(build._ENV_COMPILATEUR)

    def tearDown(self):
        build._ENV_COMPILATEUR.clear()
        build._ENV_COMPILATEUR.update(self._memo)
        super().tearDown()


@unittest.skipUnless(sys.platform == "darwin", "Darwin-only port layer")
class InstallMoveObjectKeyTest(MemoTestBase):
    """Install-tree move neutrality of the exact key passed to object_a_jour.

    The move is a real os.rename of an install-shaped tree, so every file's bytes and
    metadata are unchanged. build.HERE/RUNTIME are then patched to the moved spelling,
    exactly as a fresh Python process started from the moved install would compute them.
    """

    def setUp(self):
        super().setUp()
        self.td = tempfile.TemporaryDirectory()
        self.addCleanup(self.td.cleanup)
        self.vrai_cxx = build.compilateur_genere()[0]

    def cle_objet(self, racine, cxx, flags):
        ici = os.path.join(racine, "recomp")
        runtime = os.path.join(ici, "runtime")
        with mock.patch.multiple(build, HERE=ici, RUNTIME=runtime):
            oublier_memo_compilo(cxx, flags)
            return build.cles_objet(flags, PAYLOAD,
                                    build.environnement_compilation(cxx, flags))[0]

    def environnement(self, racine, cxx, flags):
        ici = os.path.join(racine, "recomp")
        runtime = os.path.join(ici, "runtime")
        with mock.patch.multiple(build, HERE=ici, RUNTIME=runtime):
            oublier_memo_compilo(cxx, flags)
            return build.environnement_compilation(cxx, flags)

    def test_generated_flags_carrying_runtime_path_survive_install_move(self):
        externe = ecrire_compilo_factice(self.td.name, "cxx-externe", "externe", self.vrai_cxx)
        avant = os.path.join(self.td.name, "installation [avant]")
        apres = os.path.join(self.td.name, "installation [apres]")
        runtime_avant = preparer_runtime_factice(avant)
        flags_avant = drapeaux_avec_runtime(runtime_avant)
        cle_avant = self.cle_objet(avant, externe, flags_avant)

        os.rename(avant, apres)
        runtime_apres = os.path.join(apres, "recomp", "runtime")
        flags_apres = drapeaux_avec_runtime(runtime_apres)
        cle_apres = self.cle_objet(apres, externe, flags_apres)

        self.assertNotEqual(flags_avant, flags_apres,
                            "the regression input really moves the runtime path carried by raw flags")
        self.assertEqual(cle_avant, cle_apres,
                         "a move-only spelling change in runtime-bearing flags must not invalidate objects")

    def test_bundled_compiler_path_survives_install_move(self):
        avant = os.path.join(self.td.name, "paquet [avant]")
        apres = os.path.join(self.td.name, "paquet [apres]")
        preparer_runtime_factice(avant)
        cxx_avant = ecrire_compilo_dans_install(avant, "interne", self.vrai_cxx)
        flags = ["-std=c++17", "-O2"]   # no runtime path: only the compiler location moves here
        cle_avant = self.cle_objet(avant, cxx_avant, flags)

        os.rename(avant, apres)
        cxx_apres = cxx_avant.replace(avant, apres, 1)
        self.assertTrue(os.path.exists(cxx_apres), "the compiler really moved with the install tree")
        cle_apres = self.cle_objet(apres, cxx_apres, flags)

        self.assertNotEqual(cxx_avant, cxx_apres,
                            "the regression input really moves the bundled compiler path")
        self.assertEqual(cle_avant, cle_apres,
                         "a bundled compiler moved with the whole install must not invalidate objects")

    def test_flags_still_invalidate_without_being_compiler_environment(self):
        racine = os.path.join(self.td.name, "installation-fixe")
        runtime = preparer_runtime_factice(racine)
        externe = ecrire_compilo_factice(self.td.name, "cxx-fixe", "fixe", self.vrai_cxx)
        flags = drapeaux_avec_runtime(runtime)
        changes = list(flags)
        changes[1] = "-O3"
        changes.append("-DCACHE_TEST_FLAGS")

        env = self.environnement(racine, externe, flags)
        env_changes = self.environnement(racine, externe, changes)
        cle = self.cle_objet(racine, externe, flags)
        cle_changes = self.cle_objet(racine, externe, changes)

        self.assertEqual(env, env_changes,
                         "flags must not be duplicated raw in the environment: cles_objet already hashes them")
        self.assertNotEqual(cle, cle_changes,
                            "a real optimization/definition flag change must still invalidate the object")

    def test_neutralization_keeps_distinct_bundled_compiler_locations_distinct(self):
        racine = os.path.join(self.td.name, "installation-fixe")
        preparer_runtime_factice(racine)
        cxx_un = ecrire_compilo_dans_install(racine, "meme", self.vrai_cxx)
        autre_dossier = os.path.join(racine, "outils", "autre-bin")
        os.makedirs(autre_dossier)
        cxx_deux = ecrire_compilo_factice(autre_dossier, "cxx-interne", "meme", self.vrai_cxx)
        flags = ["-std=c++17", "-O2"]

        self.assertNotEqual(self.environnement(racine, cxx_un, flags),
                            self.environnement(racine, cxx_deux, flags),
                            "install neutralization must strip only the install prefix, not the compiler's relative identity")

    def test_bundled_driver_file_change_still_invalidates(self):
        racine = os.path.join(self.td.name, "installation-fixe")
        preparer_runtime_factice(racine)
        cxx = ecrire_compilo_dans_install(racine, "avant-remplacement", self.vrai_cxx)
        flags = ["-std=c++17", "-O2"]
        env = self.environnement(racine, cxx, flags)

        cxx_meme_chemin = ecrire_compilo_dans_install(racine, "apres-remplacement", self.vrai_cxx)
        self.assertEqual(cxx, cxx_meme_chemin)
        self.assertNotEqual(env, self.environnement(racine, cxx, flags),
                            "replacing the bundled driver file at the same relative path must invalidate objects")

    def test_bundled_compiler_same_content_survives_copy_with_fresh_metadata(self):
        avant = os.path.join(self.td.name, "copie [source]")
        apres = os.path.join(self.td.name, "copie [destination]")
        preparer_runtime_factice(avant)
        preparer_runtime_factice(apres)
        cxx_avant = ecrire_compilo_dans_install(avant, "contenu-identique", self.vrai_cxx)
        flags = ["-std=c++17", "-O2"]
        cle_avant = self.cle_objet(avant, cxx_avant, flags)

        cxx_apres = ecrire_compilo_dans_install(apres, "contenu-identique", self.vrai_cxx)
        self.assertEqual(build.lire_octets(cxx_avant), build.lire_octets(cxx_apres),
                         "the copied compiler must be byte-identical for this neutrality test")
        st = os.stat(cxx_apres)
        os.utime(cxx_apres, ns=(st.st_atime_ns, st.st_mtime_ns + 1_000_000_000))
        self.assertNotEqual(os.stat(cxx_avant).st_mtime_ns, os.stat(cxx_apres).st_mtime_ns,
                            "the copy really has fresh metadata, unlike a same-volume rename")
        cle_apres = self.cle_objet(apres, cxx_apres, flags)

        self.assertEqual(cle_avant, cle_apres,
                         "identical compiler file contents must not invalidate objects after an install copy/move")

    def test_driver_content_change_with_same_size_mtime_and_version_invalidates(self):
        racine = os.path.join(self.td.name, "installation-fixe")
        preparer_runtime_factice(racine)
        cxx = ecrire_compilo_dans_install(racine, "contenu-mute", self.vrai_cxx)
        with open(cxx, "ab") as f:
            f.write(b"# empreinte:A\n")
        avant_stat = os.stat(cxx)
        version_avant = subprocess.check_output([cxx, "--version"], text=True)
        flags = ["-std=c++17", "-O2"]
        env = self.environnement(racine, cxx, flags)

        data = build.lire_octets(cxx)
        mutation = data.replace(b"# empreinte:A\n", b"# empreinte:B\n", 1)
        self.assertEqual(len(data), len(mutation))
        self.assertNotEqual(data, mutation)
        with open(cxx, "wb") as f:
            f.write(mutation)
        os.utime(cxx, ns=(avant_stat.st_atime_ns, avant_stat.st_mtime_ns))
        apres_stat = os.stat(cxx)
        self.assertEqual((avant_stat.st_size, avant_stat.st_mtime_ns),
                         (apres_stat.st_size, apres_stat.st_mtime_ns),
                         "only the driver bytes may differ: size and mtime are pinned")
        self.assertEqual(version_avant, subprocess.check_output([cxx, "--version"], text=True),
                         "the displayed compiler version is unchanged, so only the driver file can invalidate")

        self.assertNotEqual(env, self.environnement(racine, cxx, flags),
                            "a same-size/same-mtime driver byte change must still invalidate objects")


@unittest.skipUnless(sys.platform == "darwin", "Darwin-only port layer")
class BatchObjectKeyTest(MemoTestBase):
    """fullbuild._gen batch-key path: reuse with an unchanged environment, stale after a change."""

    CHUNK = [0x1000]
    NAME = "cachetest"

    def setUp(self):
        super().setUp()
        self.td = tempfile.TemporaryDirectory()
        self.addCleanup(self.td.cleanup)
        vrai_cxx = build.compilateur_genere()[0]
        self.cxx_a = ecrire_compilo_factice(self.td.name, "cxx-a", "A", vrai_cxx)
        self.cxx_b = ecrire_compilo_factice(self.td.name, "cxx-b", "B", vrai_cxx)
        # synthetic generated-code flags, fixed for the whole test: any staleness observed
        # can only come from the environment fingerprint, never from a flag difference
        self.flags = ["-std=c++17", "-fno-strict-aliasing", "-O2", "-I" + build.RUNTIME]
        self._ancien = {}
        for attr, valeur in (("SRC", os.path.join(self.td.name, "src")),
                             ("FULL", os.path.join(self.td.name, "full"))):
            self._ancien[attr] = getattr(fullbuild, attr)
            setattr(fullbuild, attr, valeur)
        self._ancien_rc = fullbuild._rc
        fullbuild._rc = FakeRC(self.CHUNK)
        self.addCleanup(self._restaurer)
        os.makedirs(os.path.join(fullbuild.FULL, self.NAME), exist_ok=True)

    def _restaurer(self):
        for attr, valeur in self._ancien.items():
            setattr(fullbuild, attr, valeur)
        fullbuild._rc = self._ancien_rc

    def gen(self, cxx, idx=0):
        """One fullbuild._gen batch task, exactly as build_module submits it."""
        task = (idx, list(self.CHUNK), [], self.NAME, cxx, list(self.flags), True)
        return fullbuild._gen(task)

    @staticmethod
    def feindre_compilation(obj, key):
        """What Compilations.finies does after a successful compile: object plus its key stamp."""
        with open(obj, "wb") as f:
            f.write(b"fake object bytes")
        with open(obj + ".key", "w", encoding="utf-8") as f:
            f.write(key)

    def test_batch_object_is_up_to_date_with_unchanged_environment(self):
        idx, src, obj, key, a_faire, nb, _ = self.gen(self.cxx_a)
        self.assertTrue(a_faire, "first generation must compile: no object exists yet")
        # the batch key is exactly cles_objet with the compiler environment as extra input,
        # the same contract compile_one uses
        data = build.lire_octets(src)
        attendu = build.cles_objet(self.flags, data,
                                   build.environnement_compilation(self.cxx_a, self.flags))[0]
        self.assertEqual(attendu, key)
        self.feindre_compilation(obj, key)
        idx2, src2, obj2, key2, a_faire2, nb2, _ = self.gen(self.cxx_a)
        self.assertEqual(obj, obj2)
        self.assertFalse(a_faire2, "unchanged environment must reuse the built object")
        self.assertEqual(key, key2)

    def test_batch_object_is_stale_after_compiler_change(self):
        idx, src, obj, key_a, a_faire, nb, _ = self.gen(self.cxx_a)
        self.assertTrue(a_faire)
        self.feindre_compilation(obj, key_a)
        idx2, src2, obj2, key_a2, a_faire2, nb2, _ = self.gen(self.cxx_a)
        self.assertFalse(a_faire2, "unchanged compiler must reuse the object")
        # another compiler (different driver file and version) with the same flags:
        # the object built by the first one is stale and must be rebuilt
        idx3, src3, obj3, key_b, a_faire3, nb3, _ = self.gen(self.cxx_b)
        self.assertTrue(a_faire3, "a compiler change must invalidate the batch object")
        self.assertNotEqual(key_a, key_b)
        self.feindre_compilation(obj, key_b)
        idx4, src4, obj4, key_b2, a_faire4, nb4, _ = self.gen(self.cxx_b)
        self.assertFalse(a_faire4, "the rebuilt object is up to date for the new compiler")
        self.assertEqual(key_b, key_b2)

    def test_batch_object_is_stale_after_inplace_compiler_replacement(self):
        idx, src, obj, key_a, a_faire, nb, _ = self.gen(self.cxx_a)
        self.assertTrue(a_faire)
        self.feindre_compilation(obj, key_a)
        self.assertFalse(self.gen(self.cxx_a)[4], "unchanged compiler must reuse the object")
        # same path, new driver: upgrading the toolchain in place changes the file and its
        # version output, so the next build process must not reuse the object
        vrai_cxx = build.compilateur_genere()[0]
        cxx_a2 = ecrire_compilo_factice(self.td.name, "cxx-a", "A2", vrai_cxx)
        self.assertEqual(self.cxx_a, cxx_a2)
        self.assertIn(b"variant A2", build.lire_octets(self.cxx_a))   # the driver file really changed
        oublier_memo_compilo(self.cxx_a, self.flags)   # what a fresh build process sees
        idx2, src2, obj2, key_a2, a_faire2, nb2, _ = self.gen(self.cxx_a)
        self.assertTrue(a_faire2, "an in-place compiler replacement must invalidate the object")
        self.assertNotEqual(key_a, key_a2)

    def test_batch_object_is_stale_after_sdk_deployment_or_architecture_change(self):
        idx, src, obj, key_a, a_faire, nb, _ = self.gen(self.cxx_a)
        self.assertTrue(a_faire)
        self.feindre_compilation(obj, key_a)
        self.assertFalse(self.gen(self.cxx_a)[4], "unchanged environment must reuse the object")
        variations = [
            ("SDK", mock.patch.dict(os.environ, {"RECOMP_MACOS_SDK": "/tmp/CacheTestOther.sdk"})),
            ("deployment target", mock.patch.dict(os.environ, {"RECOMP_MACOS_DEPLOYMENT": "99.9"})),
            ("architecture", mock.patch.object(plateforme, "CIBLE_DARWIN_ARCH", "arm64e")),
            ("CPU", mock.patch.object(plateforme, "CIBLE_DARWIN_CPU", "apple-m99")),
        ]
        for nom, variation in variations:
            with self.subTest(variation=nom), variation:
                oublier_memo_compilo(self.cxx_a, self.flags)   # fresh build process
                idx2, src2, obj2, key2, a_faire2, nb2, _ = self.gen(self.cxx_a)
                self.assertTrue(a_faire2, f"a {nom} change must invalidate the batch object")
                self.assertNotEqual(key_a, key2)
            oublier_memo_compilo(self.cxx_a, self.flags)
            self.assertFalse(self.gen(self.cxx_a)[4],
                             f"restoring the {nom} must make the object current again")


@unittest.skipUnless(sys.platform == "darwin", "Darwin-only port layer")
class CompileOneKeyTest(MemoTestBase):
    """compile_one end-to-end: the environment in the key is not batch-specific."""

    def setUp(self):
        super().setUp()
        self.td = tempfile.TemporaryDirectory()
        self.addCleanup(self.td.cleanup)
        vrai_cxx, nom, propres = build.compilateur_genere()
        self.cxx_a = ecrire_compilo_factice(self.td.name, "cxx-a", "A", vrai_cxx)
        self.cxx_b = ecrire_compilo_factice(self.td.name, "cxx-b", "B", vrai_cxx)
        self.flags = build.BASE_FLAGS + ["-O1"] + propres
        self.src = os.path.join(self.td.name, "probe.cpp")
        self.obj = os.path.join(self.td.name, "probe.o")
        with open(self.src, "w", encoding="utf-8") as f:
            f.write('extern "C" int probe() { return 42; }\n')

    def lire(self, chemin):
        with open(chemin, "rb") as f:
            return f.read()

    def lire_cle(self):
        with open(self.obj + ".key", encoding="utf-8") as f:
            return f.read()

    def test_compile_one_rebuilds_after_compiler_identity_change(self):
        sentinelle = b"CACHE-SENTINEL"
        out, err = build.compile_one(self.cxx_a, self.src, self.obj, self.flags)
        self.assertIsNone(err, err)
        self.assertEqual(self.obj, out)
        key_a = self.lire_cle()
        # append a sentinel: a cache hit leaves the object untouched, a recompile rewrites it
        with open(self.obj, "ab") as f:
            f.write(sentinelle)
        out, err = build.compile_one(self.cxx_a, self.src, self.obj, self.flags)
        self.assertIsNone(err, err)
        self.assertTrue(self.lire(self.obj).endswith(sentinelle),
                        "unchanged compiler: compile_one must reuse the object, not recompile it")
        out, err = build.compile_one(self.cxx_b, self.src, self.obj, self.flags)
        self.assertIsNone(err, err)
        self.assertFalse(self.lire(self.obj).endswith(sentinelle),
                         "changed compiler identity: compile_one must recompile the object")
        key_b = self.lire_cle()
        self.assertNotEqual(key_a, key_b)
        with open(self.obj, "ab") as f:
            f.write(sentinelle)
        out, err = build.compile_one(self.cxx_b, self.src, self.obj, self.flags)
        self.assertIsNone(err, err)
        self.assertTrue(self.lire(self.obj).endswith(sentinelle),
                        "the object rebuilt by the second compiler is then reused")


@unittest.skipUnless(sys.platform == "darwin", "Darwin-only port layer")
class EnvironnementCompilationDarwinTest(MemoTestBase):
    """On Darwin the environment fingerprint covers SDK, deployment target, architecture
    and CPU independently of the flags, plus the compiler driver file and version."""

    def setUp(self):
        super().setUp()
        self.td = tempfile.TemporaryDirectory()
        self.addCleanup(self.td.cleanup)
        vrai_cxx = build.compilateur_genere()[0]
        self.cxx = ecrire_compilo_factice(self.td.name, "cxx-env", "E", vrai_cxx)
        # fixed synthetic flags: a fingerprint change here can only come from the environment
        self.flags = ["-std=c++17", "-O2"]

    def empreinte(self):
        oublier_memo_compilo(self.cxx, self.flags)
        return build.environnement_compilation(self.cxx, self.flags)

    def test_sdk_deployment_architecture_cpu_are_part_of_environment(self):
        base = self.empreinte()
        self.assertIsInstance(base, bytes)
        variations = [
            ("SDK", mock.patch.dict(os.environ, {"RECOMP_MACOS_SDK": "/tmp/CacheTestOther.sdk"})),
            ("deployment target", mock.patch.dict(os.environ, {"RECOMP_MACOS_DEPLOYMENT": "99.9"})),
            ("architecture", mock.patch.object(plateforme, "CIBLE_DARWIN_ARCH", "arm64e")),
            ("CPU", mock.patch.object(plateforme, "CIBLE_DARWIN_CPU", "apple-m99")),
        ]
        for nom, variation in variations:
            with self.subTest(variation=nom), variation:
                self.assertNotEqual(base, self.empreinte(),
                                    f"the {nom} must be part of environnement_compilation")
        self.assertEqual(base, self.empreinte(), "an unchanged environment keeps its fingerprint")

    def test_driver_file_and_version_are_part_of_environment(self):
        base = self.empreinte()
        vrai_cxx = build.compilateur_genere()[0]
        # same path, new driver content (new version string): a toolchain upgraded in place
        ecrire_compilo_factice(self.td.name, "cxx-env", "E2", vrai_cxx)
        self.assertNotEqual(base, self.empreinte(),
                            "replacing the driver file at the same path must change the fingerprint")
        # another path, even with identical content: a distinct toolchain install
        autre = os.path.join(self.td.name, "sous-dossier")
        os.makedirs(autre)
        cxx2 = ecrire_compilo_factice(autre, "cxx-env", "E2", vrai_cxx)
        oublier_memo_compilo(cxx2, self.flags)
        self.assertNotEqual(base, build.environnement_compilation(cxx2, self.flags),
                            "a compiler at another path must have another fingerprint")


if __name__ == "__main__":
    unittest.main()
