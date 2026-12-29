#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Encos
# SPDX-License-Identifier: MIT
"""校验候选包并发布同一份字节；默认仅输出发布计划。"""
import argparse
import base64
import hashlib
import os
from pathlib import Path
import re
import subprocess
import sys
sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "ci"))
from gitea_packages import GiteaPackages, PACKAGE_API, PACKAGE_OWNER, package_credential


ARCHITECTURES = ("amd64", "arm64")


def package_names(version, arch):
    stem = f"libencosdriver_{version}_linux-glibc2.28_{arch}"
    return [stem + suffix for suffix in (".deb", ".rpm", ".tar.gz")]


def candidate_names(version, arch):
    return {*package_names(version, arch), f"verification-{arch}.tar.gz", f"elf-audit-{arch}.json"}


def read_checksums(manifest):
    if manifest.is_symlink():
        raise ValueError("Checksum manifest must not be a symlink")
    checksums = {}
    for line in manifest.read_text().splitlines():
        match = re.fullmatch(r"([0-9a-f]{64})  (?:\./)?([^/]+)", line)
        if not match:
            raise ValueError(f"Invalid checksum entry in {manifest.name}")
        checksum, name = match.groups()
        if name in checksums:
            raise ValueError(f"Invalid candidate file: {name}")
        checksums[name] = checksum
    return checksums


def verify_checksum(path, checksum):
    if path.is_symlink() or not path.is_file():
        raise ValueError(f"Invalid candidate file: {path.name}")
    if hashlib.sha256(path.read_bytes()).hexdigest() != checksum:
        raise ValueError(f"Checksum mismatch: {path.name}")


def checked_candidates(directory, arch):
    manifest = directory / f"SHA256SUMS-{arch}"
    files = {}
    for name, checksum in read_checksums(manifest).items():
        path = directory / name
        verify_checksum(path, checksum)
        files[name] = path
    return files, manifest


def require_candidate_set(files, manifest, expected, arch):
    if set(files) != expected:
        raise ValueError(f"Incomplete or unexpected candidate set in {manifest.parent} for {arch}")
    if {p.name for p in manifest.parent.iterdir()} != expected | {manifest.name}:
        raise ValueError(f"Unmanifested files in {manifest.parent}")


def joy_candidates(root, version):
    result = []
    revisions = set()
    for arch in ARCHITECTURES:
        files, manifest = checked_candidates(root / arch, arch)
        deb = f"libencosdriver-plugin-joy_{version}_{arch}.deb"
        source = f"joy-source-{arch}.txt"
        require_candidate_set(files, manifest, {deb, f"joy-verification-{arch}.tar.gz", source}, arch)
        revision = files[source].read_text().strip()
        if not re.fullmatch(r"[0-9a-f]{40}", revision):
            raise ValueError(f"Invalid Joy source revision for {arch}")
        revisions.add(revision)
        fields = {
            "Package": "libencosdriver-plugin-joy",
            "Version": version,
            "Architecture": arch,
            "Depends": f"libencosdriver (= {version})",
        }
        for field, expected in fields.items():
            actual = subprocess.run(
                ["dpkg-deb", "-f", files[deb], field], capture_output=True, text=True
            )
            if actual.returncode or actual.stdout.strip() != expected:
                raise ValueError(f"Unexpected Joy DEB metadata for {deb}: {field}")
        for distro in ("jammy", "noble"):
            result.append((files[deb], f"debian/pool/{distro}/main/upload"))
        for path in [*files.values(), manifest]:
            result.append((path, f"generic/encos-driver-joy/{version}/{path.name}"))
    if len(revisions) != 1:
        raise ValueError("Architecture candidates have different Joy revisions")
    return result


def candidates(root, joy_root=None):
    """先完整校验两个架构，避免校验失败后留下部分发布。"""
    result = []
    versions = set()
    for arch in ARCHITECTURES:
        files, manifest = checked_candidates(root / arch, arch)
        debs = [name for name in files if name.startswith("libencosdriver_") and name.endswith(".deb")]
        if len(debs) != 1:
            raise ValueError(f"Expected exactly one DEB for {arch}")
        match = re.fullmatch(r"libencosdriver_([0-9]+(?:\.[0-9]+)*)_linux-glibc2\.28_" + arch + r"\.deb", debs[0])
        if not match:
            raise ValueError(f"Unexpected package identity: {debs[0]}")
        version = match[1]
        versions.add(version)
        require_candidate_set(files, manifest, candidate_names(version, arch), arch)
        deb, rpm, _ = package_names(version, arch)
        for distro in ("jammy", "noble"):
            result.append((files[deb], f"debian/pool/{distro}/main/upload"))
        result.append((files[rpm], "rpm/portable/upload"))
        # 通用仓库保存全部原件，便于下载与 SHA256SUMS 完整复验。
        for path in [*files.values(), manifest]:
            result.append((path, f"generic/encos-driver-linux/{version}/{path.name}"))
    if len(versions) != 1:
        raise ValueError("Architecture candidates have different versions")
    if joy_root is not None:
        result.extend(joy_candidates(joy_root, versions.pop()))
    return result


def replacement_paths(archive, endpoint):
    """由候选包和目标仓库定位需要替换的版本或架构。"""
    upload = f"{PACKAGE_API}/{endpoint}"
    if endpoint.startswith("generic/"):
        kind, package, version, _ = endpoint.split("/")
        return f"/api/v1/packages/{PACKAGE_OWNER}/{kind}/{package}/{version}", upload.rsplit("/", 1)[0], False
    if endpoint.startswith("debian/"):
        match = re.fullmatch(
            r"(libencosdriver(?:-plugin-joy)?)_([0-9.]+)(?:_linux-glibc2\.28)?_(amd64|arm64)\.deb",
            archive.name,
        )
        if match:
            package, version, arch = match.groups()
            parent = upload.rsplit("/", 1)[0]
            return f"{parent}/{package}_{version}_{arch}.deb", f"{parent}/{package}/{version}/{arch}", True
    if endpoint == "rpm/portable/upload":
        match = re.fullmatch(r"libencosdriver_([0-9.]+)_linux-glibc2\.28_(amd64|arm64)\.rpm", archive.name)
        if match:
            version, arch = match.groups()
            machine = {"amd64": "x86_64", "arm64": "aarch64"}[arch]
            # package-config.py 设定 RPM release 为 1，Gitea 使用 Version-Release。
            path = f"{PACKAGE_API}/rpm/portable/package/libencosdriver/{version}-1/{machine}"
            return path, path, True
    raise ValueError(f"Unexpected publication target: {archive.name} -> {endpoint}")


def publish_candidates(plan, registry):
    releases = [(archive, endpoint, *replacement_paths(archive, endpoint))
                for archive, endpoint in plan]
    existing = {}
    for _, _, probe, removal, binary in releases:
        if removal not in existing:
            existing[removal] = registry.exists(probe, binary=binary)
    for archive, endpoint, _, removal, _ in releases:
        if existing.pop(removal, False):
            registry.delete(removal)
        registry.upload(f"{PACKAGE_API}/{endpoint}", archive)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("candidate_directory", type=Path)
    parser.add_argument("--joy-directory", type=Path, help="同时校验并发布两个架构的 Joy 候选包")
    parser.add_argument("--publish", action="store_true", help="执行上传；默认只校验并显示计划")
    args = parser.parse_args()
    plan = candidates(args.candidate_directory, args.joy_directory)
    if not args.publish:
        for path, endpoint in plan:
            print(f"Verified: {path.name} -> {endpoint}")
        return
    secret = package_credential()
    username = os.environ.get("GITEA_PACKAGE_USER", "bismarckkk")
    authorization = base64.b64encode(f"{username}:{secret}".encode()).decode()
    publish_candidates(plan, GiteaPackages("Basic " + authorization))


if __name__ == "__main__":
    try:
        main()
    except (ValueError, OSError) as error:
        print(f"Publication aborted: {error}", file=sys.stderr)
        sys.exit(1)
