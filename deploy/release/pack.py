"""Create and verify a local DCN runtime directory. No downloads or deployment."""
import argparse
import hashlib
import json
import os
import platform
import re
import shutil
import stat
import struct
import subprocess
import tempfile
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
SUBMODULES = ("submodule/pt", "submodule/api-spec")
SERVER = "bin/DecentralisedArtServer"
STAMP = "bin/dcn-source.json"
PT_BOOTSTRAP = "pt/bootstrap.json"
PT_ENTRYPOINTS = ("proxy/PTContractProxy", "registry/RegistryBase", "runner/Runner")
SOLC_LINUX_SHA256 = "f3e987dc6ecebd4bd350c48edcbc320b46cf9e3109bd3fc3d88f1acaf4c428f7"
OZ = "pt/node_modules/@openzeppelin/contracts"
RESOURCES = {
    "resources/html/simple_form.html", "resources/styles/simple_form.css",
    "resources/js/simple_form.js", "resources/js/execute.js", "resources/js/auth.js",
    "resources/js/publish.js", "resources/js/utils.js", "resources/media/img/favicon.svg",
    "resources/media/img/DCN.ico", "resources/media/img/pt_logo.ico",
}
PT = {
    "pt/contracts/proxy/PTContractProxy.sol", "pt/contracts/registry/RegistryBase.sol",
    "pt/contracts/runner/Runner.sol", "pt/contracts/condition/ConditionBase.sol",
    "pt/contracts/transformation/TransformationBase.sol", "pt/contracts/connector/ConnectorBase.sol",
    OZ + "/package.json", OZ + "/utils/Strings.sol", OZ + "/utils/cryptography/ECDSA.sol",
    OZ + "/utils/ReentrancyGuard.sol", OZ + "/proxy/ERC1967/ERC1967Proxy.sol",
    OZ + "/proxy/utils/Initializable.sol", OZ + "/proxy/utils/UUPSUpgradeable.sol",
}
LINUX_LIBS = {"lib/libevmone.so" + suffix for suffix in ("", ".0", ".0.15", ".0.15.0")}
MAC_LIBS = {f"{folder}/libevmone.0.15.dylib" for folder in ("lib", "bin")}
HEX = re.compile(r"[0-9a-f]{40}")


def require(ok, message):
    if not ok:
        raise ValueError(message)


def digest(path):
    value = hashlib.sha256()
    with Path(path).open("rb") as stream:
        for chunk in iter(lambda: stream.read(1024 * 1024), b""):
            value.update(chunk)
    return value.hexdigest()


def canonical(value):
    return (json.dumps(value, sort_keys=True, separators=(",", ":"), allow_nan=False) + "\n").encode()


def host():
    target = f"{platform.system().lower()}-{platform.machine().lower()}"
    require(target in {"linux-x86_64", "darwin-arm64"}, f"Unsupported host: {target}")
    return target


def git(repo, *args):
    try:
        return subprocess.check_output(["git", "-C", str(repo), *args], text=True,
                                       stderr=subprocess.DEVNULL).strip()
    except subprocess.CalledProcessError:
        raise ValueError(f"Cannot read Git metadata in {repo}") from None


def pins(repo=REPO, clean=False):
    """Use the committed superproject tree, not the index or a remote branch."""
    root = Path(repo).resolve(strict=True)
    revision = git(root, "rev-parse", "HEAD")
    require(HEX.fullmatch(revision), "Invalid server revision")
    deps = {}
    for rel in SUBMODULES:
        sub = root / rel
        entry = git(root, "ls-tree", revision, "--", rel)
        match = re.fullmatch(r"160000 commit ([a-f0-9]{40})\t" + re.escape(rel), entry)
        require(match, f"Missing gitlink: {rel}")
        require(not sub.is_symlink() and Path(git(sub, "rev-parse", "--show-toplevel")).resolve() == sub,
                f"Uninitialized submodule: {rel}")
        require(git(sub, "rev-parse", "HEAD") == match[1], f"Wrong checkout: {rel}")
        require(not git(sub, "status", "--porcelain", "--untracked-files=all", "--ignore-submodules=none"),
                f"Dirty submodule: {rel}")
        deps[rel] = match[1]
    dirty = bool(git(root, "status", "--porcelain", "--ignore-submodules=none"))
    require(not clean or not dirty, "Release checkout must be clean")
    return {"revision": revision, "submodules": deps, "development": dirty,
            "source_date_epoch": int(git(root, "show", "-s", "--format=%ct", revision))}


def check_binary(path, target):
    with path.open("rb") as stream:
        header = stream.read(4096)
    if target == "linux-x86_64":
        ok = (len(header) >= 64 and header[:6] == b"\x7fELF\x02\x01"
              and header[18:20] == b"\x3e\x00")
    else:
        arm64 = 0x0100000C
        ok = header[:8] == b"\xcf\xfa\xed\xfe" + struct.pack("<I", arm64)
        if header[:4] in (b"\xca\xfe\xba\xbe", b"\xca\xfe\xba\xbf") and len(header) >= 8:
            count = int.from_bytes(header[4:8], "big")
            stride = 20 if header[:4] == b"\xca\xfe\xba\xbe" else 32
            ok = 0 < count <= 32 and any(
                header[i:i+4] == struct.pack(">I", arm64) for i in range(8, 8 + count * stride, stride))
    require(ok, f"Not a {target} binary: {path.name}")


def regular(path):
    require(stat.S_ISREG(path.lstat().st_mode), f"Expected regular file: {path.name}")


def plain_tree(root):
    """Enumerate without following links, including directories to reject hidden extra paths."""
    require(stat.S_ISDIR(root.lstat().st_mode), f"Invalid directory: {root.name}")
    for path in root.iterdir():
        mode = path.lstat().st_mode
        if stat.S_ISDIR(mode):
            yield path, True
            yield from plain_tree(path)
        else:
            regular(path)
            yield path, False


def compiler(target):
    return "bin/solc-static-linux" if target == "linux-x86_64" else "bin/solc-macos"


def precompile_pt(stage, target):
    """Create only the three initial creation bytecodes using the packaged, pinned solc."""
    require(target == "linux-x86_64", "Precompiled PT requires Linux x86_64")
    solc = stage / compiler(target)
    require(digest(solc) == SOLC_LINUX_SHA256, "Unrecognized PT compiler")
    contracts, modules = stage / "pt/contracts", stage / "pt/node_modules"
    opts = dict(cwd=stage, env={"LC_ALL": "C"}, stdin=subprocess.DEVNULL, check=True, timeout=120)
    version = subprocess.run([solc, "--version"], stdout=subprocess.PIPE, text=True, **opts).stdout
    match = re.search(r"\b(0\.8\.30\+commit\.[a-fA-F0-9]+)\b", version)
    require(match, "Unknown PT compiler version")
    code = {}
    for name in PT_ENTRYPOINTS:
        with tempfile.TemporaryDirectory(dir=stage.parent) as tmp:
            subprocess.run([solc, "--evm-version", "shanghai", "--overwrite", "-o", tmp,
                            "--bin", "--bin-runtime", "--abi", "--metadata", "--via-ir",
                            "--optimize", "--optimize-runs", "200", "--base-path", contracts,
                            "--include-path", modules, contracts / (name + ".sol")],
                           stdout=subprocess.DEVNULL, **opts)
            output = Path(tmp) / (Path(name).name + ".bin")
            regular(output)
            data = output.read_text(encoding="ascii")
            require(len(data) <= 98304 and len(data) % 2 == 0 and re.fullmatch("[0-9a-f]+", data),
                    f"Invalid creation bytecode: {name}")
            code[name] = data
    document = dict(schema=1, solc=match[1], evm="shanghai", via_ir=True, optimizer=True,
                    optimizer_runs=200, creation=code)
    path = stage / PT_BOOTSTRAP
    path.write_bytes(canonical(document))
    path.chmod(0o644)


def pt_bootstrap_digest(package, expected_sha256):
    """Pass the expected digest from an already verified release to the managed PT process."""
    raw = (package / "manifest.json").read_bytes()
    require(hashlib.sha256(raw).hexdigest() == expected_sha256, "Manifest digest mismatch")
    return next((entry["sha256"] for entry in json.loads(raw)["files"] if entry["path"] == PT_BOOTSTRAP), None)


def expected_mode(name, target):
    if name in {SERVER, compiler(target)}:
        return 0o755
    if target == "linux-x86_64" and name == PT_BOOTSTRAP:
        return 0o644
    if name == "bin/build_timestamp" or name in (LINUX_LIBS if target == "linux-x86_64" else MAC_LIBS):
        return 0o644
    if name.startswith("resources/") and name.endswith((".html", ".js", ".css", ".svg", ".ico")):
        return 0o644
    if name == OZ + "/package.json" or (
            name.startswith(("pt/contracts/", OZ + "/")) and name.endswith(".sol")):
        return 0o644
    raise ValueError(f"Unknown runtime path: {name}")


def inventory(root, target):
    require(stat.S_IMODE(root.lstat().st_mode) == 0o755, "Unsafe release directory mode")
    records, directories, parents, names = [], set(), set(), set()
    required = PT | RESOURCES | {SERVER, "bin/build_timestamp", compiler(target)}
    for path, is_dir in plain_tree(root):
        name = path.relative_to(root).as_posix()
        if is_dir:
            require(stat.S_IMODE(path.lstat().st_mode) == 0o755, f"Unsafe directory mode: {name}")
            directories.add(path)
            continue
        if name == "manifest.json":
            continue
        require(not any(p.startswith(".") for p in Path(name).parts), "Hidden payload path")
        names.add(name)
        parents.update(p for p in path.parents if root in p.parents)
        info = path.stat()
        mode = stat.S_IMODE(info.st_mode)
        require(mode == expected_mode(name, target) and info.st_nlink == 1, f"Unsafe mode or alias: {name}")
        require(info.st_size, f"Empty file: {name}")
        if mode == 0o755 or name in LINUX_LIBS | MAC_LIBS:
            check_binary(path, target)
        records.append({"path": name, "size": info.st_size, "mode": mode, "sha256": digest(path)})
    require(directories == parents, "Unexpected empty directory in package")
    require(required <= names, "Missing runtime files: " + ", ".join(sorted(required - names)))
    if target == "linux-x86_64":
        require(LINUX_LIBS <= names, "Missing evmone library or Linux SONAME")
        require(len({f["sha256"] for f in records if f["path"] in LINUX_LIBS}) == 1,
                "Inconsistent evmone libraries")
    else:
        require(len(names & MAC_LIBS) == 1, "Expected one evmone library for macOS")
    return sorted(records, key=lambda x: x["path"])


def verify(path, expected_sha256=None):
    """Compare every byte and executable mode. Supply an independent hash for authenticity."""
    root = Path(path).absolute()
    require(stat.S_ISDIR(root.lstat().st_mode), "Release must be a directory")
    manifest = root / "manifest.json"
    regular(manifest)
    info = manifest.stat()
    require(stat.S_IMODE(info.st_mode) == 0o644 and info.st_nlink == 1 and info.st_size <= 4 * 1024 * 1024,
            "Invalid manifest mode or size")
    raw = manifest.read_bytes()
    if expected_sha256 is not None:
        require(hashlib.sha256(raw).hexdigest() == expected_sha256, "Manifest digest mismatch")
    data = json.loads(raw)
    require(isinstance(data, dict) and set(data) == {
        "schema", "platform", "revision", "submodules", "development", "source_date_epoch", "files"
    }, "Invalid manifest fields")
    require(raw == canonical(data) and type(data["schema"]) is int and data["schema"] == 1,
            "Invalid manifest encoding or schema")
    require(data["platform"] == host(), "Package platform mismatch")
    require(type(data["development"]) is bool and type(data["source_date_epoch"]) is int and
            data["source_date_epoch"] > 0, "Invalid source information")
    hashes = data["submodules"]
    require(isinstance(hashes, dict) and set(hashes) == set(SUBMODULES)
            and all(isinstance(s, str) and HEX.fullmatch(s) for s in [data["revision"], *hashes.values()]),
            "Invalid source revision")
    require(canonical(data["files"]) == canonical(inventory(root, data["platform"])),
            "Package contents differ from manifest")
    return data


def inputs(root, repo, target):
    for name in (SERVER, compiler(target), "bin/build_timestamp"):
        yield name, root / name
    # CMake installs a chain of symlinks for Linux SONAMEs. Materialize
    # each required name from the same versioned file, never an outside path.
    if target == "linux-x86_64":
        lib = root / "lib/libevmone.so.0.15.0"
        regular(lib)
        for name in sorted(LINUX_LIBS):
            require((root / name).resolve(strict=True) == lib, f"Wrong evmone target: {name}")
            yield name, lib
    else:
        libs = [name for name in MAC_LIBS if (root / name).exists()]
        require(len(libs) == 1, "Expected one evmone library for macOS")
        yield libs[0], root / libs[0]
    for base, prefix, source in ((repo, "resources", "resources"),
                                 (repo / "submodule/pt", "solidity/contracts", "pt/contracts")):
        for rel in git(base, "ls-files", "-z", "--", prefix).split("\0"):
            if not rel:
                continue
            name = Path(source, Path(rel).relative_to(prefix)).as_posix()
            file = root / name
            regular(file)
            require(digest(base / rel) == digest(file), f"Installed source mismatch: {name}")
            yield name, file
    lock = json.loads((repo / "submodule/pt/solidity/package-lock.json").read_bytes())
    version = lock["packages"]["node_modules/@openzeppelin/contracts"]["version"]
    package = root / OZ / "package.json"
    regular(package)
    npm = json.loads(package.read_bytes())
    require(npm.get("name") == "@openzeppelin/contracts" and npm.get("version") == version,
            "Installed OpenZeppelin version differs from PT lockfile")
    for path, is_dir in plain_tree(root / OZ):
        if not is_dir and (path.suffix == ".sol" or path == package):
            yield path.relative_to(root).as_posix(), path


def create(install, out, repo=REPO, *, precompile=False):
    source, output, checkout = Path(install).resolve(strict=True), Path(out).absolute(), Path(repo).resolve()
    target = host()
    metadata = pins(checkout, clean=target == "linux-x86_64")
    if target == "linux-x86_64":
        stamp = source / STAMP
        regular(stamp)
        require(stamp.read_bytes() == canonical(metadata), "Installed build does not match the pinned checkout")
    require(not output.exists() and not output.is_symlink(), "Output directory already exists")
    require(source != output.resolve() and source not in output.resolve().parents,
            "Output must be outside the install prefix")
    output.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix=".dcn-release-", dir=output.parent) as temp:
        stage = Path(temp) / "package"
        stage.mkdir()
        for name, file in inputs(source, checkout, target):
            regular(file)
            require(file.resolve() == file, f"Symlink in installed input: {name}")
            mode = expected_mode(name, target)
            if mode == 0o755:
                require(file.stat().st_mode & 0o111, f"Install executable missing execute permission: {name}")
            dst = stage / name
            dst.parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(file, dst)
            dst.chmod(mode)
        if precompile:
            precompile_pt(stage, target)
        stage.chmod(0o755)
        for path, is_dir in plain_tree(stage):
            if is_dir:
                path.chmod(0o755)
        data = {"schema": 1, "platform": target, **metadata, "files": inventory(stage, target)}
        manifest = stage / "manifest.json"
        manifest.write_bytes(canonical(data))
        manifest.chmod(0o644)
        epoch = metadata["source_date_epoch"]
        for path, _ in plain_tree(stage):
            os.utime(path, (epoch, epoch))
        os.utime(stage, (epoch, epoch))
        verify(stage, digest(manifest))
        stage.rename(output)
    return data


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    action = parser.add_subparsers(dest="action", required=True)
    source = action.add_parser("pins")
    source.add_argument("--repo", type=Path, default=REPO)
    source.add_argument("--clean", action="store_true")
    source.add_argument("--write", type=Path)
    source.add_argument("--expect", type=Path)
    build = action.add_parser("create")
    build.add_argument("--repo", type=Path, default=REPO)
    build.add_argument("--install", type=Path, required=True)
    build.add_argument("--out", type=Path, required=True)
    build.add_argument("--precompile-pt", action="store_true", help="Package verified Linux PT bootstrap bytecode")
    check = action.add_parser("verify")
    check.add_argument("path", type=Path)
    check.add_argument("--sha256")
    compare = action.add_parser("compare")
    compare.add_argument("first", type=Path)
    compare.add_argument("second", type=Path)
    args = parser.parse_args()
    if args.action == "pins":
        metadata = pins(args.repo, args.clean)
        raw = canonical(metadata)
        if args.write:
            args.write.write_bytes(raw)
        if args.expect:
            require(args.expect.read_bytes() == raw, "Checkout changed: reconfigure before building")
        print(raw.decode().strip())
        return
    if args.action == "create":
        create(args.install, args.out, args.repo, precompile=args.precompile_pt)
        path = args.out
    elif args.action == "compare":
        require(verify(args.first) == verify(args.second), "Release packages differ")
        path = args.first
    else:
        verify(args.path, args.sha256)
        path = args.path
    print(digest(path / "manifest.json"))


if __name__ == "__main__":
    main()
