#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Encos
# SPDX-License-Identifier: MIT
"""Joy 取源与发布入口的离线回归测试。"""
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import subprocess
import tempfile
import unittest
from unittest.mock import Mock
from urllib.error import HTTPError

spec = importlib.util.spec_from_file_location(
    "portable_publish", Path(__file__).resolve().parents[1] / "portable/publish.py"
)
publish = importlib.util.module_from_spec(spec)
spec.loader.exec_module(publish)
checkout = Path(__file__).with_name("checkout-private.sh").resolve()


class JoyCheckoutTests(unittest.TestCase):
    def test_resolves_latest_main_and_checks_out_one_revision_for_both_architectures(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            source = root / "joy"
            env = dict(os.environ, GIT_CONFIG_NOSYSTEM="1", GIT_CONFIG_GLOBAL="/dev/null",
                       GIT_CONFIG_COUNT="1", USER_PASSWORD="test")
            env["GIT_CONFIG_KEY_0"] = f"url.{source.as_uri()}.insteadOf"
            env["GIT_CONFIG_VALUE_0"] = "https://git.in.encos.cn/bismarckkk/encos_driver_joy_plugin.git"

            def run(*command):
                return subprocess.check_output(command, cwd=root, env=env, text=True).strip()

            run("git", "init", "-q", "-b", "main", str(source))
            commit = ("git", "-C", str(source), "-c", "user.name=Encos CI",
                      "-c", "user.email=ci@example.com", "commit", "-q", "--allow-empty", "-m")
            run(*commit, "First Joy revision")
            first = run("git", "-C", str(source), "rev-parse", "HEAD")
            self.assertEqual(run("bash", str(checkout), "joy-revision"), f"revision={first}")
            run(*commit, "Latest Joy revision")
            latest = run("git", "-C", str(source), "rev-parse", "HEAD")
            self.assertEqual(run("bash", str(checkout), "joy-revision"), f"revision={latest}")
            for arch in publish.ARCHITECTURES:
                run("bash", str(checkout), "joy", arch, first)
                self.assertEqual(run("git", "-C", arch, "rev-parse", "HEAD"), first)


class PublishGateTests(unittest.TestCase):
    def test_dispatch_requires_explicit_force_publish(self):
        gate = checkout.parents[1] / "check-version-changed.sh"
        for inputs, expected in (({}, "false"), ({"force_publish": "false"}, "false"),
                                 ({"force_publish": True}, "true"),
                                 ({"force_publish": "true"}, "true")):
            with self.subTest(inputs=inputs):
                env = dict(os.environ, GITHUB_EVENT_NAME="workflow_dispatch",
                           GITHUB_EVENT_JSON=json.dumps({"inputs": inputs}))
                env.pop("GITHUB_OUTPUT", None)
                result = subprocess.check_output(["bash", gate], env=env, text=True)
                self.assertEqual(result.strip(), f"should_run={expected}")


class RegistryTests(unittest.TestCase):
    def test_lookup_distinguishes_absence_from_authentication_errors(self):
        registry = publish.GiteaPackages("Basic fixture")
        registry.opener = Mock()
        path = "/api/packages/packages/example"
        for status, expected in ((404, False), (206, True), (302, True), (403, None)):
            with self.subTest(status=status):
                registry.opener.open.side_effect = HTTPError(path, status, "fixture", {}, None)
                if expected is None:
                    with self.assertRaisesRegex(ValueError, "HTTP 403"):
                        registry.exists(path, binary=True)
                else:
                    self.assertIs(registry.exists(path, binary=True), expected)
                request = registry.opener.open.call_args.args[0]
                self.assertEqual(request.get_method(), "GET")
                self.assertEqual(request.get_header("Range"), "bytes=0-0")


class PublicationTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        for arch in ("amd64", "arm64"):
            self.create_candidate(arch)

    def create_candidate(self, arch, version="1.2.3"):
        directory = self.root / arch
        directory.mkdir(exist_ok=True)
        for path in directory.iterdir():
            path.unlink()
        names = [f"libencosdriver_{version}_linux-glibc2.28_{arch}{suffix}"
                 for suffix in (".deb", ".rpm", ".tar.gz")]
        names += [f"verification-{arch}.tar.gz", f"elf-audit-{arch}.json"]
        lines = []
        for name in names:
            data = name.encode()
            (directory / name).write_bytes(data)
            lines.append(f"{hashlib.sha256(data).hexdigest()}  ./{name}\n")
        (directory / f"SHA256SUMS-{arch}").write_text("".join(lines))

    def test_same_deb_used_for_both_indexes(self):
        plan = publish.candidates(self.root)
        for arch in ("amd64", "arm64"):
            debs = [(path, endpoint) for path, endpoint in plan
                    if path.parent.name == arch and endpoint.startswith("debian/")]
            self.assertEqual(len(debs), 2)
            for path in {path for path, _ in debs}:
                self.assertEqual(sum(candidate == path for candidate, _ in debs), 2)
        self.assertEqual(len(plan), 18)

    def test_tamper_aborts_before_upload(self):
        next((self.root / "arm64").glob("*.rpm")).write_bytes(b"tampered")
        with self.assertRaisesRegex(ValueError, "Checksum mismatch"):
            publish.candidates(self.root)

    def test_cross_arch_version_mismatch(self):
        self.create_candidate("arm64", "1.2.4")
        with self.assertRaisesRegex(ValueError, "different versions"):
            publish.candidates(self.root)

    def test_unmanifested_files_are_rejected(self):
        (self.root / "amd64" / "unexpected.deb").write_bytes(b"extra")
        with self.assertRaisesRegex(ValueError, "Unmanifested"):
            publish.candidates(self.root)

    def test_missing_unified_package_rejected(self):
        directory = self.root / "amd64"
        name = "libencosdriver_1.2.3_linux-glibc2.28_amd64.rpm"
        (directory / name).unlink()
        manifest = directory / "SHA256SUMS-amd64"
        manifest.write_text("".join(line for line in manifest.read_text().splitlines(True)
                                    if name not in line))
        with self.assertRaisesRegex(ValueError, "candidate set"):
            publish.candidates(self.root)

    def test_old_split_artifacts_rejected_even_if_manifested(self):
        for name in ('libencosdriver-plugin-igh_1.2.3_linux-glibc2.28_amd64.deb',
                     'libencosdriver-plugin-ethernet_1.2.3_linux-glibc2.28_amd64.rpm',
                     'elf-audit-igh-amd64.json'):
            with self.subTest(name=name):
                self.create_candidate('amd64')
                directory = self.root / 'amd64'
                (directory / name).write_bytes(b'old split package')
                manifest = directory / 'SHA256SUMS-amd64'
                with manifest.open('a') as output:
                    output.write(f"{hashlib.sha256(b'old split package').hexdigest()}  {name}\n")
                with self.assertRaisesRegex(ValueError, 'candidate set'):
                    publish.candidates(self.root)

    def test_exact_six_files_per_architecture(self):
        for arch in ('amd64', 'arm64'):
            directory = self.root / arch
            self.assertEqual(len(list(directory.iterdir())), 6)
            self.assertEqual(len((directory / f'SHA256SUMS-{arch}').read_text().splitlines()), 5)

    def test_path_traversal_is_rejected(self):
        manifest = self.root / "amd64" / "SHA256SUMS-amd64"
        manifest.write_text("0" * 64 + "  ../outside.deb\n")
        with self.assertRaisesRegex(ValueError, "Invalid checksum"):
            publish.candidates(self.root)

    def create_joy_candidate(self, arch, version="1.2.3", depends=None, revision="a" * 40):
        directory = self.root / "joy" / arch
        directory.mkdir(parents=True, exist_ok=True)
        deb = directory / f"libencosdriver-plugin-joy_{version}_{arch}.deb"
        with tempfile.TemporaryDirectory() as contents:
            control = Path(contents) / "DEBIAN" / "control"
            control.parent.mkdir()
            control.write_text(
                f"Package: libencosdriver-plugin-joy\nVersion: {version}\nArchitecture: {arch}\n"
                f"Depends: {depends or f'libencosdriver (= {version})'}\n"
                "Maintainer: Encos <test@example.com>\nDescription: Joy test package\n"
            )
            subprocess.run(["dpkg-deb", "--build", contents, str(deb)], check=True,
                           stdout=subprocess.DEVNULL)
        probe = directory / f"joy-verification-{arch}.tar.gz"
        probe.write_bytes(b"probe")
        source = directory / f"joy-source-{arch}.txt"
        source.write_text(revision + "\n")
        (directory / f"SHA256SUMS-{arch}").write_text("".join(
            f"{hashlib.sha256(path.read_bytes()).hexdigest()}  ./{path.name}\n"
            for path in (deb, probe, source)
        ))

    def test_joy_uses_same_deb_for_both_indexes(self):
        for arch in publish.ARCHITECTURES:
            self.create_joy_candidate(arch)
        plan = publish.candidates(self.root, self.root / "joy")
        for arch in publish.ARCHITECTURES:
            name = f"libencosdriver-plugin-joy_1.2.3_{arch}.deb"
            self.assertEqual(
                [endpoint for path, endpoint in plan if path.name == name],
                ["debian/pool/jammy/main/upload", "debian/pool/noble/main/upload",
                 f"generic/encos-driver-joy/1.2.3/{name}"],
            )
        self.assertEqual(len(plan), 30)

    def test_joy_must_depend_on_the_exact_driver_version(self):
        self.create_joy_candidate("amd64")
        self.create_joy_candidate("arm64", depends="libencosdriver (>= 1.2.3)")
        with self.assertRaisesRegex(ValueError, "Joy DEB metadata"):
            publish.candidates(self.root, self.root / "joy")

    def test_joy_missing_architecture_stops_publication(self):
        self.create_joy_candidate("amd64")
        with self.assertRaises((OSError, ValueError)):
            publish.candidates(self.root, self.root / "joy")

    def test_joy_tampered_deb_stops_publication(self):
        for arch in publish.ARCHITECTURES:
            self.create_joy_candidate(arch)
        next((self.root / "joy" / "arm64").glob("*.deb")).write_bytes(b"tampered")
        with self.assertRaisesRegex(ValueError, "Checksum mismatch"):
            publish.candidates(self.root, self.root / "joy")

    def test_joy_architectures_must_use_the_same_source_revision(self):
        self.create_joy_candidate("amd64")
        self.create_joy_candidate("arm64", revision="b" * 40)
        with self.assertRaisesRegex(ValueError, "different Joy revisions"):
            publish.candidates(self.root, self.root / "joy")

    def test_scoped_replacement_and_generic_version_deleted_only_once(self):
        registry = Mock()
        registry.exists.side_effect = [True, False, True, True]
        directory = self.root / "amd64"
        deb, rpm, tar = (directory / name for name in publish.package_names("1.2.3", "amd64"))
        manifest = directory / "SHA256SUMS-amd64"
        prefix = "/api/packages/packages"
        generic = f"{prefix}/generic/encos-driver-linux/1.2.3"
        jammy = f"{prefix}/debian/pool/jammy/main"
        noble = f"{prefix}/debian/pool/noble/main"
        release = f"{prefix}/rpm/portable"
        publish.publish_candidates([
            (deb, "debian/pool/jammy/main/upload"), (deb, "debian/pool/noble/main/upload"),
            (rpm, "rpm/portable/upload"),
            (tar, f"generic/encos-driver-linux/1.2.3/{tar.name}"),
            (manifest, "generic/encos-driver-linux/1.2.3/SHA256SUMS-amd64"),
        ], registry)
        calls = registry.mock_calls
        self.assertTrue(all(item[0] == "exists" for item in calls[:4]))
        self.assertEqual(calls[0].args, (f"{jammy}/libencosdriver_1.2.3_amd64.deb",))
        self.assertEqual([item.args[0] for item in registry.delete.call_args_list], [
            f"{jammy}/libencosdriver/1.2.3/amd64",
            f"{release}/package/libencosdriver/1.2.3-1/x86_64",
            generic,
        ])
        self.assertEqual([item.args[0] for item in registry.upload.call_args_list],
                         [f"{jammy}/upload", f"{noble}/upload", f"{release}/upload",
                          f"{generic}/{tar.name}", f"{generic}/SHA256SUMS-amd64"])
        self.assertEqual([item[0] for item in calls[4:]],
                         ["delete", "upload", "upload", "delete", "upload", "delete", "upload", "upload"])

    def test_lookup_failure_prevents_all_mutations(self):
        registry = Mock()
        registry.exists.side_effect = [True, ValueError("HTTP 403")]
        plan = publish.candidates(self.root)
        with self.assertRaisesRegex(ValueError, "HTTP 403"):
            publish.publish_candidates(plan, registry)
        registry.delete.assert_not_called()
        registry.upload.assert_not_called()

    def test_delete_failure_prevents_replacement_upload(self):
        registry = Mock()
        registry.exists.return_value = True
        registry.delete.side_effect = ValueError("HTTP 403")
        with self.assertRaisesRegex(ValueError, "HTTP 403"):
            publish.publish_candidates(publish.candidates(self.root), registry)
        registry.upload.assert_not_called()


if __name__ == "__main__":
    unittest.main()
