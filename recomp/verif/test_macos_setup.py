import importlib.util
import json
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest
from unittest import mock
from types import SimpleNamespace


ROOT = Path(__file__).resolve().parents[2]
SCRIPTS = ROOT / "recomp" / "macos_setup"


def load(name):
    path = SCRIPTS / f"{name}.py"
    if not path.is_file():
        raise AssertionError(f"missing macOS setup feature: {path.name}")
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


class SetupTest(unittest.TestCase):
    def setUp(self):
        scratch = tempfile.TemporaryDirectory(dir=ROOT, prefix=".macos-setup-test-")
        self.addCleanup(scratch.cleanup)
        self.tmp = Path(scratch.name)

    def test_payload_contains_only_pinned_sources_and_ignores_dirty_checkout(self):
        build = load("package_setup")
        # Supply a genuine committed blob, along with an unrelated private working-tree file.
        private = self.tmp / "private.nup"
        private.write_text("PRIVATE FIXTURE")
        payload = build.git_payload(ROOT, ["tools/nso.py", "LICENSE"])
        self.assertEqual(set(payload), {"tools/nso.py", "LICENSE"})
        self.assertNotIn(private.read_bytes(), b"".join(payload.values()))
        for entry in ("work/main.bin", "recomp/build/full/recomp_main", "private.nup", "../LICENSE",
                      "recomp/launcher/icone.ico", "recomp/runtime/os/dlss_spirv.h"):
            with self.subTest(entry=entry), self.assertRaises(ValueError):
                build.git_payload(ROOT, [entry])
        for data in (b"file:///Users/test/secret", b"-----BEGIN PRIVATE KEY-----", b"NUP\x01"):
            with self.subTest(data=data), self.assertRaises(ValueError):
                build.audit_source("tools/nso.py", data)

    def test_zip_gate_fails_if_unlisted_file_or_link_appears(self):
        build = load("package_setup")
        app = self.tmp / "Setup.app"
        app.mkdir()
        (app / "expected").write_text("known bytes")
        build.check_layout(app, {"expected"})
        (app / "private.nup").write_text("must not leak")
        with self.assertRaises(ValueError):
            build.check_layout(app, {"expected"})
        (app / "private.nup").unlink()
        (app / "expected").unlink()
        (app / "expected").symlink_to("/etc/passwd")
        with self.assertRaises(ValueError):
            build.check_layout(app, {"expected"})

    def test_workspace_rejects_unowned_and_linked_destinations(self):
        setup = load("setup_worker")
        prior = self.tmp / "old saves"
        prior.mkdir()
        save = prior / "save.sav"
        save.write_text("do not touch")
        link = self.tmp / "symlink"
        link.symlink_to(prior, target_is_directory=True)
        for dest in (prior, link, link / "unrelated", self.tmp / ".." / "not app data"):
            with self.subTest(dest=dest), self.assertRaises((ValueError, OSError)):
                setup.make_run(dest)
        self.assertEqual(save.read_text(), "do not touch")
        self.assertEqual(list(prior.iterdir()), [save])
        owned = self.tmp / "owned"
        a, b = setup.make_run(owned), setup.make_run(owned)
        self.assertNotEqual(a, b)
        self.assertEqual(a.parent, owned)
        self.assertEqual(owned.stat().st_mode & 0o777, 0o700)

    def test_refuses_bad_input_before_any_build(self):
        setup = load("setup_worker")
        bad = self.tmp / "truncated.nup"
        bad.write_bytes(b"NUP\x01")
        good = self.nup()
        link = self.tmp / "alias.nup"
        link.symlink_to(good)
        for path in (bad, link, self.tmp / "missing.nup"):
            with self.subTest(path=path), self.assertRaises((ValueError, OSError)):
                setup.validate_nup(path)

    def test_nup_rejects_injected_paths_in_index(self):
        setup = load("setup_worker")
        path = self.nup()
        # One file record, then the name table. A newline would become a new manifest entry.
        name = b"asset\nmain fake"
        toc = bytearray(0x30 + 0x50)
        toc[:4] = b"TOC\x01"
        struct.pack_into("<QQQ", toc, 0x10, 1, len(toc), len(name))
        struct.pack_into("<II", toc, 0x30, 0, len(name))
        data = bytearray(path.read_bytes()[:128])
        struct.pack_into("<Q", data, 16, len(toc) + len(name))
        path.write_bytes(data + toc + name)
        with self.assertRaisesRegex(ValueError, "name"):
            setup.validate_nup(path)

    def test_missing_dependencies_give_actionable_names(self):
        setup = load("setup_worker")
        def no_module(name):
            raise ImportError(f"can't load {name}")
        with mock.patch.object(setup.platform, "machine", return_value="arm64"), \
             mock.patch.object(setup, "import_module", side_effect=no_module), \
             mock.patch.object(setup, "HOMEBREW", self.tmp / "missing"), \
             mock.patch.object(setup, "probe", return_value=""):
            with self.assertRaisesRegex(ValueError, r"(?s)capstone.*lz4.*zstandard.*Xcode.*glslang.*SDL3.*MoltenVK"):
                setup.preflight()

    def shader_tool(self, path, version="Glslang Version: 11:16.0.0"):
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text("#!/bin/sh\n"
                        'test "$#" = 1 && test "$1" = --version && test -z "${RECOMP_GLSLANG:-}" || exit 9\n'
                        f"printf '%s\\n' '{version}'\n")
        path.chmod(0o755)
        return path

    def shader_preflight(self, setup, *args):
        brew = self.tmp / "fake homebrew"
        for name in ("include/SDL3/SDL.h", "lib/libSDL3.dylib", "opt/molten-vk/lib/libMoltenVK.dylib"):
            path = brew / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.touch()
        actual_probe = setup.probe
        def probe(argv, data=None):
            if argv[:2] == ["/usr/bin/xcode-select", "-p"]:
                return str(self.tmp)
            if "--find" in argv:
                return sys.executable
            if "--show-sdk-path" in argv:
                return str(self.tmp)
            if argv == [sys.executable, "--version"]:
                return "Apple clang"
            if "-fsyntax-only" in argv or "-verify_arch" in argv:
                return "OK"
            return actual_probe(argv, data)
        with mock.patch.object(setup, "HOMEBREW", brew), \
             mock.patch.object(setup.platform, "machine", return_value="arm64"), \
             mock.patch.object(setup, "import_module", return_value=SimpleNamespace(
                 Cs=object, decompress=object, ZstdDecompressor=object)), \
             mock.patch.object(setup, "probe", side_effect=probe):
            try:
                return setup.preflight(*args)
            except TypeError as exc:
                self.fail(f"preflight does not accept the explicit shader compiler: {exc}")

    def test_explicit_shader_compiler_path_is_used_verbatim(self):
        setup = load("setup_worker")
        self.shader_tool(self.tmp / "fake homebrew/bin/glslang")
        selected = self.shader_tool(self.tmp / "tool with spaces; echo nope" / "glslang")
        with mock.patch.dict(os.environ, {"RECOMP_GLSLANG": "/inherited/wrong"}):
            self.assertEqual(self.shader_preflight(setup, selected)["RECOMP_GLSLANG"], str(selected))

    def test_invalid_explicit_shader_compiler_never_falls_back(self):
        setup = load("setup_worker")
        self.shader_tool(self.tmp / "fake homebrew/bin/glslang")
        wrong_tool = self.shader_tool(self.tmp / "not a compiler", version="not glslang")
        not_executable = self.tmp / "without permissions"
        not_executable.touch()
        for path in (self.tmp / "missing glslang", self.tmp, not_executable, wrong_tool):
            with self.subTest(path=path), self.assertRaisesRegex(ValueError, "Selected glslang"):
                self.shader_preflight(setup, path)

    def test_shader_compiler_defaults_to_homebrew_not_inherited_environment(self):
        setup = load("setup_worker")
        default = self.shader_tool(self.tmp / "fake homebrew/opt/glslang/bin/glslangValidator")
        ignored = self.shader_tool(self.tmp / "ignored glslang")
        with mock.patch.dict(os.environ, {"RECOMP_GLSLANG": str(ignored)}):
            self.assertEqual(self.shader_preflight(setup)["RECOMP_GLSLANG"], str(default))

    def test_worker_cli_forwards_exact_optional_shader_compiler(self):
        setup = load("setup_worker")
        compiler = self.tmp / "path with spaces" / "glslang"
        tool_env = {"RECOMP_GLSLANG": str(compiler)}
        argv = ["setup_worker.py", "build", "--root", str(self.tmp / "build root"),
                "--nup", str(self.nup()), "--glslang", str(compiler)]
        with mock.patch.object(sys, "argv", argv), mock.patch.object(setup, "preflight", return_value=tool_env) as check, \
             mock.patch.object(setup.os, "umask"), mock.patch.object(setup.signal, "signal"), \
             mock.patch.object(setup, "build") as build:
            try:
                self.assertEqual(setup.main(), 0)
            except SystemExit as exc:
                self.fail(f"worker CLI did not accept --glslang (exit {exc.code})")
        check.assert_called_once_with(compiler)
        self.assertEqual(build.call_args.args[3], tool_env)

    def test_cancel_kills_a_build_process_group(self):
        setup = load("setup_worker")
        # A real child starts in a fresh session, then the worker detects that its parent vanished.
        real_popen = subprocess.Popen
        children = []
        def spawn(*args, **kwargs):
            child = real_popen(*args, **kwargs)
            children.append(child)
            return child
        with mock.patch.object(setup.subprocess, "Popen", side_effect=spawn), \
             mock.patch.object(setup.os, "getppid", side_effect=lambda: 3 if children else 2):
            with self.assertRaises(setup.Cancelled):
                setup.execute(["/bin/sleep", "30"], self.tmp, setup.base_environment(), parent=2)
        self.assertEqual(len(children), 1)
        self.assertEqual(children[0].returncode, -9)

    def test_unsupported_copy_does_not_compile_renderer_helpers(self):
        with self.assertRaisesRegex(ValueError, "status 9"):
            self.invoke("sys.exit(9)", lambda rs: (
                rs / "payload/recomp/launcher/preparer.py").write_text(
                    "import sys\nsys.exit(9 if '--a-refaire' in sys.argv else 10)\n"), refresh_inventory=True)
        builds = list((self.tmp / "local setup").glob("build-*"))
        self.assertEqual(len(builds), 1)
        self.assertFalse((builds[0] / "ran-renderer-helper").exists())

    def nup(self):
        path = self.tmp / "my dump [2]; echo ⚡.nup"
        header = bytearray(128)
        header[:4] = b"NUP\x01"
        struct.pack_into("<I", header, 8, 128)
        struct.pack_into("<Q", header, 16, 48)
        path.write_bytes(header + b"TOC\x01" + bytes(44))
        return path

    def fixture(self, stage_body):
        setup = load("setup_worker")
        resources = self.tmp / "read only resources"
        files = {
            "LICENSE": b"test license",
            "recomp/runtime/os/dlss_spirv.py": b"from pathlib import Path\nPath('ran-renderer-helper').touch()\n",
            "recomp/launcher/preparer.py": f"""import json, os, pathlib, sys
expected = ['--copie', {str(self.nup())!r}, '--fils', '2']
if sys.argv[1:] == expected + ['--a-refaire']:
    sys.exit(0)
assert sys.argv[1:] == expected, sys.argv
assert pathlib.Path.cwd() == pathlib.Path(__file__).resolve().parents[2]
root = pathlib.Path.cwd()
assert os.environ['HOME'] == str(root / 'home')
assert os.environ['RECOMP_SAVE_DIR'] == str(root / 'save')
assert os.environ['RECOMP_OUTILS_DU_PC'] == '1'
assert 'APPDATA' not in os.environ and 'PYTHONPATH' not in os.environ
assert 'SECRET_FIXTURE' not in os.environ
{stage_body}
""".encode(),
            "recomp/paquet_macos.py": b'''import pathlib, sys
assert sys.argv[1] == '--out' and sys.argv[3] == '--exe'
assert pathlib.Path(sys.argv[4]).is_file()
app = pathlib.Path(sys.argv[2]); macos = app / 'Contents' / 'MacOS'
macos.mkdir(parents=True)
(macos / 'recomp_main').write_text('fake linked executable')
(macos / 'recomp_main').chmod(0o755)
(macos / 'launch').write_text('old launcher')
(app / 'Contents' / 'Info.plist').write_text('fake plist')
(app / 'Contents' / 'Resources').mkdir()
(app / 'Contents' / 'Resources' / 'data_path.txt').write_text('old absolute pointer')
''',
        }
        for name, data in files.items():
            p = resources / "payload" / name
            p.parent.mkdir(parents=True, exist_ok=True)
            p.write_bytes(data)
        build = load("package_setup")
        (resources / "payload.json").write_bytes(build.inventory(files))
        (resources / "player-launch.sh").write_text("#!/bin/sh\nexit 0\n")
        return setup, resources

    def invoke(self, script, change=None, refresh_inventory=False):
        setup, resources = self.fixture(script)
        if change is not None:
            change(resources)
        if refresh_inventory:
            payload = resources / "payload"
            files = {path.relative_to(payload).as_posix(): path.read_bytes()
                     for path in payload.rglob("*") if path.is_file()}
            (resources / "payload.json").write_bytes(load("package_setup").inventory(files))
        root = self.tmp / "local setup"
        with mock.patch.dict(os.environ, {"APPDATA": "old app data", "SECRET_FIXTURE": "secret"}), \
             mock.patch.object(setup, "CODESIGN", "/usr/bin/true"):
            return setup.build(resources, root, self.nup(), {}, jobs=2)

    def test_success_uses_exact_arguments_and_seals_complete_player(self):
        app = self.invoke("""full = root / 'recomp/build/full'
full.mkdir(parents=True)
(full / 'manifest.txt').write_text('manifest')
(full / 'recomp_main').write_text('fake generated bytes')
(full / 'recomp_main').chmod(0o755)
""")
        run = app.parent
        receipt = json.loads((run / "ready.json").read_text())
        self.assertEqual(app.name, "SpaceAnimalsRecomp.app")
        self.assertEqual(len(receipt["payload"]), 64)
        self.assertFalse((app / "Contents/Resources/data_path.txt").exists())
        launch = app / "Contents/MacOS/launch"
        self.assertEqual(launch.read_text(), "#!/bin/sh\nexit 0\n")
        self.assertTrue(os.access(launch, os.X_OK))

    def test_precompile_child_receives_only_validated_moltenvk_directory(self):
        expected = self.tmp / "fake homebrew/opt/molten-vk/lib"
        setup, resources = self.fixture(f"""import subprocess
expected_molten_dir = {str(expected)!r}
assert os.environ.get('DYLD_LIBRARY_PATH') == expected_molten_dir, repr(os.environ.get('DYLD_LIBRARY_PATH'))
probe = "import os; assert os.environ.get('DYLD_LIBRARY_PATH') == " + repr(expected_molten_dir)
subprocess.run([sys.executable, '-B', '-c', probe], check=True)  # fake nested precompile process
full = root / 'recomp/build/full'
full.mkdir(parents=True)
(full / 'manifest.txt').write_text('manifest')
(full / 'recomp_main').write_text('fake generated bytes')
(full / 'recomp_main').chmod(0o755)
""")
        self.shader_tool(self.tmp / "fake homebrew/bin/glslang")
        inherited = "/untrusted/first:/untrusted/second"
        with mock.patch.dict(os.environ, {"DYLD_LIBRARY_PATH": inherited, "RECOMP_MOLTENVK": "/untrusted/lib.dylib"}), \
             mock.patch.object(setup, "CODESIGN", "/usr/bin/true"):
            tools = self.shader_preflight(setup)
            app = setup.build(resources, self.tmp / "isolated build", self.nup(), tools, jobs=2)
            self.assertEqual(os.environ["DYLD_LIBRARY_PATH"], inherited)
        self.assertTrue((app.parent / "ready.json").is_file())

    def test_player_launcher_ignores_inherited_paths(self):
        run = self.tmp / "build-aabbccdd-0000-4444-8888-aabbccddeeff"
        full = run / "recomp/build/full"
        app = run / "SpaceAnimalsRecomp.app"
        macos = app / "Contents/MacOS"
        frameworks = app / "Contents/Frameworks"
        for p in (full, macos, frameworks, run / "home", run / "tmp", run / "save"):
            p.mkdir(parents=True)
        (run / "ready.json").write_text("{}")
        (full / "manifest.txt").write_text(f"nup {self.nup()}\n")
        (frameworks / "libMoltenVK.dylib").write_text("fake dylib")
        launcher = macos / "launch"
        launcher.write_bytes((SCRIPTS / "player-launch.sh").read_bytes())
        launcher.chmod(0o755)
        fake = macos / "recomp_main"
        fake.write_text('#!/bin/sh\nprintf "%s\\n" "$PWD" "$RECOMP_SAVE_DIR" "$1" "$2" "$3"\n')
        fake.chmod(0o755)
        result = subprocess.check_output([launcher, "one argument"], text=True,
                                         env={"RECOMP_DATA_DIR": "unrelated", "RECOMP_SAVE_DIR": "unrelated"})
        self.assertEqual(result.splitlines(), [str(full), str(run / "save"),
                                              "--manifest", str(full / "manifest.txt"), "one argument"])

    def test_pipeline_failure_or_false_success_never_writes_receipt(self):
        for body in ("sys.exit(8)", "sys.exit(0)"):
            with self.subTest(body=body):
                # Give each attempt a fresh fixture while sharing no production state.
                with tempfile.TemporaryDirectory(dir=self.tmp) as case:
                    old, self.tmp = self.tmp, Path(case)
                    try:
                        with self.assertRaisesRegex(ValueError, r"(?i)exited with status 8|missing"):
                            self.invoke(body)
                        self.assertFalse(list((self.tmp / "local setup").glob("*/ready.json")))
                    finally:
                        self.tmp = old

    def test_payload_rejects_unexpected_or_modified_entries(self):
        for name in ("private.nup", "recomp/launcher/preparer.py"):
            with self.subTest(name=name):
                with tempfile.TemporaryDirectory(dir=self.tmp) as case:
                    old, self.tmp = self.tmp, Path(case)
                    try:
                        with self.assertRaisesRegex(ValueError, "payload"):
                            self.invoke("sys.exit(0)", lambda resources: (
                                resources / "payload" / name).write_bytes(b"fixture tampering"))
                        self.assertFalse((self.tmp / "local setup").exists())
                    finally:
                        self.tmp = old


if __name__ == "__main__":
    unittest.main()
