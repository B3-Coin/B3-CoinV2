#!/usr/bin/env python3
# Copyright (c) 2026 The B3 developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or http://www.opensource.org/licenses/mit-license.php.

"""Promote an exact, successful VaultV2 branch build to a GitHub prerelease."""

import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import zipfile

from package_preview import BINARIES, EXE_SUFFIX, sha256


BRANCH = "rebirth-integration"
WORKFLOW = ".github/workflows/rebirth-vaultv2-preview.yml"
TRAILER = "VaultV2-Preview-Release:"


def api(path, *args):
    return json.loads(subprocess.check_output(["gh", "api", path, *args]))


def release_request():
    message = subprocess.check_output(["git", "show", "-s", "--format=%B", "HEAD"])
    trailers = subprocess.check_output(["git", "interpret-trailers", "--parse"], input=message)
    requests = [line.removeprefix(TRAILER).strip() for line in trailers.decode().splitlines() if line.startswith(TRAILER)]
    if len(requests) != 1 or not re.fullmatch(r"rebirth-vaultv2-preview\.[1-9][0-9]* [1-9][0-9]*", requests[0]):
        raise ValueError(f"Expected one {TRAILER} <preview tag> <build run ID> trailer")
    return requests[0].split()


def qualified_run(repo, run_id, promotion_sha):
    run = api(f"{repo}/actions/runs/{run_id}")
    source = run["head_sha"]
    if (run["head_branch"] != BRANCH or run["path"].partition("@")[0] != WORKFLOW or
            run["head_repository"]["full_name"] != repo.removeprefix("repos/") or
            run["event"] != "push" or run["conclusion"] != "success"):
        raise ValueError("The requested run must be a successful VaultV2 build on rebirth-integration")
    comparison = api(f"{repo}/compare/{source}...{promotion_sha}")
    if comparison["merge_base_commit"]["sha"] != source:
        raise ValueError("The build source is not on the release branch history")
    return source, run["html_url"]


def verify_package(archive, checksum, platform, source):
    if checksum.read_text(encoding="ascii").split() != [sha256(archive), archive.name]:
        raise ValueError(f"Invalid checksum for {archive.name}")
    root = archive.stem
    with zipfile.ZipFile(archive) as bundle:
        info = json.loads(bundle.read(f"{root}/BUILD-INFO.json"))
        hashes = {
            filename: hashlib.sha256(bundle.read(f"{root}/bin/{filename}")).hexdigest()
            for binary in BINARIES
            for filename in (binary + EXE_SUFFIX[platform],)
        }
        if info["source_commit"] != source or info["platform"] != platform or info["binary_sha256"] != hashes:
            raise ValueError(f"Build provenance or binary hash mismatch for {archive.name}")


def download_packages(repo, run_id, source, directory):
    pages = api(f"{repo}/actions/runs/{run_id}/artifacts?per_page=100", "--paginate", "--slurp")
    artifacts = [artifact for page in pages for artifact in page["artifacts"]]
    assets = []
    outer = directory / "download.zip"
    for platform in EXE_SUFFIX:
        name = f"rebirth-vaultv2-{platform}-{source}"
        matches = [artifact for artifact in artifacts if artifact["name"] == name and not artifact["expired"]]
        if len(matches) != 1:
            raise ValueError(f"Expected one verified artifact named {name}")
        artifact = matches[0]
        with outer.open("wb") as output:
            subprocess.run(["gh", "api", f"{repo}/actions/artifacts/{artifact['id']}/zip"], stdout=output, check=True)
        if artifact["digest"] != f"sha256:{sha256(outer)}":
            raise ValueError(f"GitHub artifact digest mismatch for {name}")
        archive = directory / f"b3-rebirth-vaultv2-preview-{platform}.zip"
        checksum = archive.with_suffix(".zip.sha256")
        with zipfile.ZipFile(outer) as bundle:
            if sorted(bundle.namelist()) != sorted([archive.name, checksum.name]):
                raise ValueError(f"Unexpected files in {name}")
            for asset in (archive, checksum):
                with bundle.open(asset.name) as src, asset.open("xb") as dest:
                    shutil.copyfileobj(src, dest)
        verify_package(archive, checksum, platform, source)
        assets.extend((archive, checksum))
    return assets


def tag_commit(tag):
    ref = f"refs/tags/{tag}"
    listing = subprocess.check_output(
        ["git", "ls-remote", "--tags", "origin", ref, ref + "^{}"], text=True,
    )
    refs = {name: commit for commit, name in (line.split() for line in listing.splitlines())}
    return refs.get(ref + "^{}", refs.get(ref))


def release_assets(release, expected):
    uploaded = {}
    for item in release["assets"]:
        name = item["name"]
        if name not in expected or name in uploaded or item["state"] != "uploaded" or item["digest"] != expected[name]:
            raise ValueError(f"Unexpected or different existing release asset {name}")
        uploaded[name] = item["digest"]
    return uploaded


def publish(repo, tag, source, build_url, assets):
    existing_tag = tag_commit(tag)
    if existing_tag is not None and existing_tag != source:
        raise ValueError(f"Release tag {tag} already points to another commit")
    expected = {asset.name: f"sha256:{sha256(asset)}" for asset in assets}
    pages = api(f"{repo}/releases?per_page=100", "--paginate", "--slurp")
    matches = [release for page in pages for release in page if release["tag_name"] == tag]
    if len(matches) > 1:
        raise ValueError(f"More than one release matches {tag}")
    if matches:
        release = matches[0]
    else:
        version = tag.rsplit(".", 1)[1]
        release = api(f"{repo}/releases", "-X", "POST", "-f", f"tag_name={tag}", "-f", f"target_commitish={source}",
                      "-f", f"name=FlowMesh Rebirth VaultV2 Preview {version}", "-F", "draft=true", "-F", "prerelease=true",
                      "-f", "make_latest=false", "-f",
                      f"body=Local VaultV2 regtest preview at `{source}`. Extract the ZIP for your platform and see its README.\n\n"
                      f"[Build and demo results]({build_url})")
    endpoint = f"{repo}/releases/{release['id']}"
    uploaded = release_assets(release, expected)
    if release["draft"]:
        missing = [str(asset) for asset in assets if asset.name not in uploaded]
        if missing:
            subprocess.run(["gh", "release", "upload", tag, *missing, "--repo", repo.removeprefix("repos/")], check=True)
        if release_assets(api(endpoint), expected) != expected:
            raise ValueError("The draft does not have all six verified assets")
        release = api(endpoint, "-X", "PATCH", "-F", "draft=false", "-F", "prerelease=true",
                      "-f", "make_latest=false", "-f", f"target_commitish={source}")
    if (release["draft"] or not release["prerelease"] or release_assets(release, expected) != expected or
            tag_commit(tag) != source):
        raise ValueError("Published release did not match the verified source and assets")
    return release["html_url"]


def main():
    if os.environ["GITHUB_EVENT_NAME"] != "push" or os.environ["GITHUB_REF"] != f"refs/heads/{BRANCH}":
        raise ValueError(f"Preview publication requires a release request on {BRANCH}")
    tag, run_id = release_request()
    repo = f"repos/{os.environ['GITHUB_REPOSITORY']}"
    source, build_url = qualified_run(repo, run_id, os.environ["GITHUB_SHA"])
    with tempfile.TemporaryDirectory(prefix="vaultv2-release-") as work:
        assets = download_packages(repo, run_id, source, Path(work))
        url = publish(repo, tag, source, build_url, assets)
    with open(os.environ["GITHUB_STEP_SUMMARY"], "a", encoding="utf-8") as summary:
        summary.write(f"Published [{tag}]({url}) from `{source}` using [tested packages]({build_url}).\n")
    print(url)


if __name__ == "__main__":
    main()
