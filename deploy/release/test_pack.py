"""Offline release checks. Binary fixtures are headers only and are never run."""
import json
import os
import shutil
import stat
import tempfile
import unittest
from pathlib import Path
from unittest import mock

import pack


LINUX = "linux-x86_64"
MAC = "darwin-arm64"
HEADERS = {
    LINUX: b"\x7fELF\x02\x01" + bytes(12) + b"\x3e\x00" + bytes(44),
    MAC: b"\xcf\xfa\xed\xfe\x0c\x00\x00\x01" + bytes(56),
}


class ReleaseTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.metadata = dict(pack.pins(), development=False)

    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name).resolve()
        self.prefix = self.root / "install"
        self.out = self.root / "package"
        self.manifest = self.out / "manifest.json"

    def prepare(self, target=LINUX):
        for attr, value in (("pins", self.metadata), ("host", target)):
            patch = mock.patch.object(pack, attr, return_value=value)
            patch.start()
            self.addCleanup(patch.stop)
        dest = self.prefix
        shutil.copytree(pack.REPO / "resources", dest / "resources")
        shutil.copytree(pack.REPO / "submodule/pt/solidity/contracts", dest / "pt/contracts")
        for name in pack.PT:
            if name.startswith(pack.OZ):
                file = dest / name
                file.parent.mkdir(parents=True, exist_ok=True)
                file.write_bytes(b"// source\n")
        (dest / pack.OZ / "package.json").write_bytes(pack.canonical(
            {"name": "@openzeppelin/contracts", "version": "5.4.0"}))
        (dest / "bin").mkdir()
        for name in [pack.SERVER, pack.compiler(target)]:
            file = dest / name
            file.write_bytes(HEADERS[target])
            file.chmod(0o755)
        (dest / "bin/build_timestamp").write_text("2025-01-01 00:00:00 UTC")
        if target == LINUX:
            (dest / pack.STAMP).write_bytes(pack.canonical(self.metadata))
            lib = dest / "lib"
            lib.mkdir()
            (lib / "libevmone.so.0.15.0").write_bytes(HEADERS[LINUX])
            for alias, suffix in ((".0.15", ".0"), (".0", ".15"), ("", ".0")):
                (lib / ("libevmone.so" + alias)).symlink_to("libevmone.so" + alias + suffix)
        else:
            (dest / "bin/libevmone.0.15.dylib").write_bytes(HEADERS[MAC])

    def test_pins_use_head_tree_and_require_clean_submodules(self):
        git = pack.git
        for rel in pack.SUBMODULES:
            for command, replacement in [
                (("rev-parse", "HEAD"), "c" * 40),
                (("status", "--porcelain", "--untracked-files=all", "--ignore-submodules=none"),
                 " M local-change"),
                (("rev-parse", "--show-toplevel"), str(pack.REPO)),
            ]:
                def fake(repo, *args):
                    if repo == pack.REPO / rel and args == command:
                        return replacement
                    return git(repo, *args)

                with self.subTest(module=rel, command=command), mock.patch.object(pack, "git", fake):
                    with self.assertRaisesRegex(ValueError, "submodule|checkout"):
                        pack.pins()

    def test_linux_reproducibility_and_allowlist(self):
        self.prepare()
        for extra in [".env", "bin/DecentralisedArtServer.debug", "bin/data.sqlite", "resources/local.js",
                      "pt/contracts/extra.sol", pack.OZ + "/password.txt"]:
            (self.prefix / extra).write_text("not a runtime input")
        first = pack.create(self.prefix, self.out)
        pack.pins.assert_called_once_with(pack.REPO, clean=True)
        other = self.root / "comparison"
        os.utime(self.prefix / pack.SERVER, (1, 1))
        second = pack.create(self.prefix, other)
        self.assertEqual(first, second)
        self.assertEqual(self.manifest.read_bytes(), (other / "manifest.json").read_bytes())
        self.assertEqual(pack.verify(self.out, pack.digest(self.manifest)), first)
        files = {f["path"] for f in first["files"]}
        self.assertTrue(pack.LINUX_LIBS <= files)
        self.assertEqual(len({pack.digest(self.out / p) for p in pack.LINUX_LIBS}), 1)
        self.assertFalse(any((self.out / p).is_symlink() for p in files))
        self.assertFalse(any("extra" in p or "local.js" in p or "password" in p or
                             p.endswith((".sqlite", ".debug", ".env")) for p in files))
        self.assertEqual(stat.S_IMODE((self.out / pack.SERVER).stat().st_mode), 0o755)
        for file in self.out.rglob("*"):
            self.assertEqual(file.stat().st_mtime, first["source_date_epoch"])
        with self.assertRaisesRegex(ValueError, "already exists"):
            pack.create(self.prefix, self.out)
        with self.assertRaisesRegex(ValueError, "differ"):
            (self.out / "resources/js/auth.js").write_text("edited")
            pack.verify(self.out)

    def test_mac_arm64_install_and_wrong_host(self):
        self.prepare(MAC)
        data = pack.create(self.prefix, self.out)
        self.assertEqual(data["platform"], MAC)
        self.assertTrue((self.out / "bin/solc-macos").is_file())
        self.assertFalse((self.out / "lib").exists())
        self.assertEqual(pack.verify(self.out), data)
        with mock.patch.object(pack, "host", return_value=LINUX):
            with self.assertRaisesRegex(ValueError, "platform"):
                pack.verify(self.out)

    def test_precompiled_pt_is_optional_authenticated_and_reproducible(self):
        self.prepare()
        (self.prefix / pack.PT_BOOTSTRAP).write_text("untrusted cache")
        pack.create(self.prefix, self.out)
        self.assertFalse((self.out / pack.PT_BOOTSTRAP).exists())
        self.assertIsNone(pack.pt_bootstrap_digest(self.out, pack.digest(self.manifest)))
        run = pack.subprocess.run
        compiled = []

        def fake_solc(args, **opts):
            if args[0] == "git":
                return run(args, **opts)
            self.assertEqual(args[0], opts["cwd"] / pack.compiler(LINUX))
            self.assertTrue(opts["check"])
            if args[1] == "--version":
                return mock.Mock(stdout="Version: 0.8.30+commit.73712a01.Linux.g++")
            source = args[-1]
            compiled.append(source.stem)
            self.assertEqual(args[args.index("--evm-version") + 1], "shanghai")
            self.assertEqual(args[args.index("--optimize-runs") + 1], "200")
            self.assertIn("--optimize", args)
            self.assertIn("--via-ir", args)
            dest = Path(args[args.index("-o") + 1]) / (source.stem + ".bin")
            dest.write_text("6000")

        package = self.root / "compiled"
        with mock.patch.object(pack, "SOLC_LINUX_SHA256", pack.digest(self.prefix / pack.compiler(LINUX))), \
                mock.patch.object(pack.subprocess, "run", fake_solc):
            a = pack.create(self.prefix, package, precompile=True)
            b = pack.create(self.prefix, self.root / "repeat", precompile=True)
        self.assertEqual(a, b)
        self.assertEqual(compiled, ["PTContractProxy", "RegistryBase", "Runner"] * 2)
        bootstrap = package / pack.PT_BOOTSTRAP
        digest = pack.digest(package / "manifest.json")
        self.assertEqual(pack.pt_bootstrap_digest(package, digest), pack.digest(bootstrap))
        self.assertEqual(json.loads(bootstrap.read_bytes())["creation"], dict.fromkeys(pack.PT_ENTRYPOINTS, "6000"))
        with self.assertRaisesRegex(ValueError, "Manifest digest mismatch"):
            pack.pt_bootstrap_digest(package, "0" * 64)
        bootstrap.write_bytes(bootstrap.read_bytes().replace(b"6000", b"6001"))
        with self.assertRaisesRegex(ValueError, "differ"):
            pack.verify(package, digest)

    def test_refuse_unpinned_pt_compiler_before_invocation(self):
        self.prepare()
        with self.assertRaisesRegex(ValueError, "Unrecognized PT compiler"):
            pack.create(self.prefix, self.out, precompile=True)
        self.assertFalse(self.out.exists())

    def test_input_must_match_source_revision_and_architecture(self):
        self.prepare()
        for name, bad, error in [
            (pack.STAMP, b"{}", "pinned checkout"),
            (pack.SERVER, HEADERS[MAC], "binary"),
            ("pt/contracts/runner/Runner.sol", b"// local edit", "source mismatch"),
            (pack.OZ + "/package.json", b"{}", "lockfile"),
        ]:
            with self.subTest(name=name):
                file = self.prefix / name
                payload = file.read_bytes()
                file.write_bytes(bad)
                with self.assertRaisesRegex(ValueError, error):
                    pack.create(self.prefix, self.out)
                file.write_bytes(payload)
                self.assertFalse(self.out.exists())

    def test_invalid_installed_library_link_and_output_symlink(self):
        self.prepare()
        alias = self.prefix / "lib/libevmone.so"
        outside = self.root / "other.so"
        outside.write_bytes(HEADERS[LINUX])
        alias.unlink()
        alias.symlink_to(outside)
        with self.assertRaisesRegex(ValueError, "Wrong evmone"):
            pack.create(self.prefix, self.out)
        link = self.root / "alias"
        link.symlink_to(self.prefix, target_is_directory=True)
        with self.assertRaisesRegex(ValueError, "outside"):
            pack.create(self.prefix, link / "nested")

    def test_require_complete_runtime(self):
        self.prepare()
        (self.prefix / pack.OZ / "utils/Strings.sol").unlink()
        with self.assertRaisesRegex(ValueError, "Missing runtime files"):
            pack.create(self.prefix, self.out)
        self.assertFalse(self.out.exists())

    def test_release_tampering_and_unsafe_aliases(self):
        self.prepare()
        pack.create(self.prefix, self.out)
        with self.assertRaisesRegex(ValueError, "digest mismatch"):
            pack.verify(self.out, "0" * 64)
        extra = self.out / "extra"
        extra.mkdir()
        with self.assertRaises(ValueError):
            pack.verify(self.out)
        extra.rmdir()
        extra.write_text("extra")
        with self.assertRaisesRegex(ValueError, "Unknown runtime"):
            pack.verify(self.out)
        extra.unlink()
        for path, mode in [(self.out / pack.SERVER, 0o644), (self.out / "bin", 0o777)]:
            path.chmod(mode)
            with self.assertRaisesRegex(ValueError, "Unsafe"):
                pack.verify(self.out)
            path.chmod(0o755)
        os.link(self.out / pack.SERVER, extra)
        with self.assertRaisesRegex(ValueError, "alias|Unknown runtime"):
            pack.verify(self.out)
        extra.unlink()
        extra.symlink_to(self.out / pack.SERVER)
        with self.assertRaisesRegex(ValueError, "regular file"):
            pack.verify(self.out)

    def test_manifest_strict_schema(self):
        self.prepare()
        pack.create(self.prefix, self.out)
        data = json.loads(self.manifest.read_bytes())
        for raw in [json.dumps(data, indent=2).encode(), pack.canonical(dict(data, schema=True)),
                    pack.canonical(dict(data, submodules={})), pack.canonical(dict(data, unexpected=1))]:
            self.manifest.write_bytes(raw)
            with self.assertRaises(ValueError):
                pack.verify(self.out)


if __name__ == "__main__":
    unittest.main()
