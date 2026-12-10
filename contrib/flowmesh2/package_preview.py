#!/usr/bin/env python3
# Copyright (c) 2026 The B3 developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or http://www.opensource.org/licenses/mit-license.php.

"""Package the native VaultV2 regtest demo and its prebuilt commands."""

import argparse
import hashlib
import json
from pathlib import Path, PurePosixPath
import re
import shutil
import subprocess
import tarfile
import tempfile
import zipfile


EXE_SUFFIX = {"macos-arm64": "", "macos-x86_64": "", "windows-x86_64": ".exe"}
BINARIES = ("b3coind", "b3coin-cli", "fm2d", "fm2-keygen", "fm2-cli")
FUNCTIONAL_DIR = Path("test/functional")
FIXTURE = "feature_flowmesh2_native_regtest.py"
PARENT_FIXTURE = "feature_flowmesh_release.py"
GUIDE = Path("doc/flowmesh2-vaultv2-demo.md")
VENDORED_NOTICES = {
    "blst": "src/blst/LICENSE",
    "crc32c": "src/crc32c/LICENSE",
    "ctaes": "src/crypto/ctaes/COPYING",
    "leveldb": "src/leveldb/LICENSE",
    "minisketch": "src/minisketch/LICENSE",
    "secp256k1": "src/secp256k1/COPYING",
}
DEPENDS_NOTICES = {
    "boost": "LICENSE_1_0.txt",
    "libevent": "LICENSE",
    "openssl": "LICENSE.txt",
    "sqlite": None,
}

RUNNER = """#!/usr/bin/env python3
import configparser
import os
from pathlib import Path
import subprocess
import sys
import tempfile


def main():
    if sys.version_info < (3, 10):
        raise SystemExit("The VaultV2 demo requires Python 3.10 or newer.")

    root = Path(__file__).resolve().parent
    bin_dir = root / "bin"
    fixture = root / "test" / "functional" / "feature_flowmesh2_native_regtest.py"
    suffix = ".exe" if os.name == "nt" else ""
    config = configparser.ConfigParser()
    config["environment"] = {
        "CLIENT_NAME": "B3 FlowMesh VaultV2 local test preview",
        "CLIENT_BUGREPORT": "https://github.com/B3-Coin/B3-CoinV2/issues",
        "SRCDIR": str(root).replace("%", "%%"),
        "BUILDDIR": str(root).replace("%", "%%"),
        "EXEEXT": suffix,
    }
    config["components"] = {
        "ENABLE_WALLET": "true",
        "ENABLE_CLI": "true",
        "ENABLE_BITCOIND": "true",
        "ENABLE_REGTEST_SETTLEMENT": "true",
    }

    env = os.environ.copy()
    env.pop("BITCOIN_CMD", None)
    env["BITCOIND"] = str(bin_dir / ("b3coind" + suffix))
    env["BITCOINCLI"] = str(bin_dir / ("b3coin-cli" + suffix))
    with tempfile.TemporaryDirectory(prefix="b3-vaultv2-preview-") as work_dir:
        config_path = Path(work_dir) / "config.ini"
        with config_path.open("w", encoding="utf-8") as config_file:
            config.write(config_file)
        return subprocess.run(
            [sys.executable, "-B", "-X", "utf8", str(fixture), "--configfile", str(config_path),
             "--cachedir", str(Path(work_dir) / "cache"), "--fm2bindir", str(bin_dir), "--withdrawals"],
            env=env,
        ).returncode


if __name__ == "__main__":
    sys.exit(main())
"""

README = """FlowMesh Rebirth VaultV2 local test preview

The demo starts four B3 regtest nodes and four FlowMesh seats on this computer.
It creates temporary wallets and generates test B3 with no real value.

Install Python 3.10 or newer. In the extracted directory, run the command for
your platform.

    macOS     python3 -B run-demo.py
    Windows   py -3 -B run-demo.py

Tests successful marks a completed run. If the demo fails, report your OS,
the source commit from BUILD-INFO.json, and the relevant lines from the
test_framework.log path shown in the output. Keep generated wallet and seat
key files on your computer.

See doc/flowmesh2-vaultv2-demo.md for what the demo checks and how to build
the same fixture from source. Third-party notices are in licenses/.
"""


def copy_file(source, destination):
    destination.parent.mkdir(parents=True, exist_ok=True)
    shutil.copy2(source, destination)


def sha256(path):
    digest = hashlib.sha256()
    with path.open("rb") as source:
        for chunk in iter(lambda: source.read(1024 * 1024), b""):
            digest.update(chunk)
    return digest.hexdigest()


def depends_archive(source_root, sources, package):
    recipe = (source_root / "depends" / "packages" / f"{package}.mk").read_text(encoding="utf-8")
    fields = dict(re.findall(r"^\$\(package\)_(version|file_name|sha256_hash)\s*=\s*(\S+)\s*$", recipe, re.MULTILINE))
    version = fields["version"]
    filename = fields["file_name"].replace("$($(package)_version)", version).replace("$(package)", package)
    archive = sources / filename
    checksum = fields["sha256_hash"]
    if sha256(archive) != checksum:
        raise ValueError(f"Pinned SHA-256 mismatch for {archive}")
    return archive, {"version": version, "archive_sha256": checksum}


def copy_depends_notices(source_root, sources, notices):
    dependencies = {}
    for package, license_name in DEPENDS_NOTICES.items():
        archive, dependencies[package] = depends_archive(source_root, sources, package)
        if package == "sqlite":
            (notices / "sqlite.txt").write_text(
                "SQLite source code is dedicated to the public domain.\n"
                "https://www.sqlite.org/copyright.html\n",
                encoding="utf-8",
            )
            continue

        with tarfile.open(archive, "r|*") as contents:
            for member in contents:
                member_path = PurePosixPath(member.name)
                if not member.isfile() or len(member_path.parts) > 2:
                    continue
                if member_path.name == license_name or member_path.name in {"NOTICE", "NOTICE.txt"}:
                    with contents.extractfile(member) as notice:
                        (notices / f"{package}-{member_path.name}").write_bytes(notice.read())
        if not (notices / f"{package}-{license_name}").is_file():
            raise ValueError(f"Missing {license_name} in {archive}")
    return dependencies


def package_preview(source_root, bin_dir, output_dir, platform, depends_sources=None):
    commit = subprocess.check_output(
        ["git", "-C", str(source_root), "rev-parse", "--verify", "HEAD"], text=True,
    ).strip()
    name = f"b3-rebirth-vaultv2-preview-{platform}"
    output_dir.mkdir(parents=True, exist_ok=True)

    with tempfile.TemporaryDirectory(prefix="vaultv2-package-", dir=output_dir) as stage:
        stage = Path(stage)
        payload = stage / name
        binary_hashes = {}
        for binary in BINARIES:
            filename = binary + EXE_SUFFIX[platform]
            destination = payload / "bin" / filename
            copy_file(bin_dir / filename, destination)
            destination.chmod(0o755)
            binary_hashes[filename] = sha256(destination)

        for relative in (Path("COPYING"), GUIDE, FUNCTIONAL_DIR / FIXTURE, FUNCTIONAL_DIR / PARENT_FIXTURE):
            copy_file(source_root / relative, payload / relative)

        framework = source_root / FUNCTIONAL_DIR / "test_framework"
        if not (framework / "__init__.py").is_file():
            raise FileNotFoundError(f"Missing functional test framework in {framework}")
        for module in sorted(framework.rglob("*.py")):
            relative = module.relative_to(framework)
            if any(part == "__pycache__" or part.startswith(".") for part in relative.parts):
                continue
            copy_file(module, payload / FUNCTIONAL_DIR / "test_framework" / relative)

        (payload / "run-demo.py").write_text(RUNNER, encoding="utf-8")
        (payload / "README.txt").write_text(README, encoding="utf-8")
        notices = payload / "licenses"
        for package, relative in VENDORED_NOTICES.items():
            copy_file(source_root / relative, notices / f"{package}.txt")
        (notices / "univalue.txt").write_text(
            "Copyright 2014 BitPay Inc.\nCopyright 2015 Bitcoin Core Developers\n"
            "See COPYING for the MIT license.\n",
            encoding="utf-8",
        )
        build_info = {
            "source_commit": commit,
            "platform": platform,
            "binary_sha256": binary_hashes,
            "pinned_dependencies": copy_depends_notices(source_root, depends_sources, notices) if depends_sources else None,
        }
        (payload / "BUILD-INFO.json").write_text(json.dumps(build_info, indent=2) + "\n", encoding="utf-8")

        archive = stage / f"{name}.zip"
        with zipfile.ZipFile(archive, "x", compression=zipfile.ZIP_DEFLATED) as bundle:
            for member in sorted(payload.rglob("*")):
                if member.is_file():
                    bundle.write(member, member.relative_to(stage).as_posix())

        checksum = stage / f"{archive.name}.sha256"
        checksum.write_text(f"{sha256(archive)}  {archive.name}\n", encoding="ascii")
        archive.replace(output_dir / archive.name)
        checksum.replace(output_dir / checksum.name)
        return output_dir / archive.name


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--source-root", type=Path, required=True, help="Git checkout used for the build")
    parser.add_argument("--bin-dir", type=Path, required=True, help="directory containing the five build outputs")
    parser.add_argument("--output-dir", type=Path, required=True)
    parser.add_argument("--platform", choices=tuple(EXE_SUFFIX), required=True)
    parser.add_argument("--depends-sources", type=Path, help="verified source archives for distribution notices")
    args = parser.parse_args()
    archive = package_preview(args.source_root, args.bin_dir, args.output_dir, args.platform, args.depends_sources)
    print(archive)


if __name__ == "__main__":
    main()
