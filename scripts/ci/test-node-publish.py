#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Encos
# SPDX-License-Identifier: MIT
"""原生 npm 候选发布校验，测试中不访问网络或执行上传。"""
import hashlib
import importlib.util
import io
import json
from pathlib import Path
import tarfile
import tempfile
import unittest
from unittest.mock import Mock, patch
import subprocess

spec = importlib.util.spec_from_file_location('node_publish', Path(__file__).resolve().parents[1] / 'node/publish.py')
publish = importlib.util.module_from_spec(spec)
spec.loader.exec_module(publish)


class PublicationTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        for suffix in publish.PLATFORMS:
            self.candidate(suffix)
        self.selector()

    def candidate(self, suffix, version='1.2.3', package_arch=None):
        system, arch = publish.PLATFORMS[suffix]
        directory = self.root / suffix
        directory.mkdir(exist_ok=True)
        name = '@encos/encos-driver-native-' + suffix
        filename = f'encos-encos-driver-native-{suffix}-{version}.tgz'
        package = {'name': name, 'version': version, 'os': [system], 'cpu': [package_arch or arch]}
        package.update({'type': 'module', 'main': './dist/index-native.js',
                        'types': './dist/index-native.d.ts',
                        'exports': {'.': {'types': './dist/index-native.d.ts', 'import': './dist/index-native.js'}}})
        if system == 'linux':
            package['libc'] = ['glibc']
        with tarfile.open(directory / filename, 'w:gz') as archive:
            for path, content in {
                'package/package.json': json.dumps(package).encode(),
                'package/native/encosdriver.node': b'fixture',
                'package/dist/index-native.js': b'fixture',
                'package/dist/index-native.d.ts': b'fixture',
            }.items():
                member = tarfile.TarInfo(path)
                member.size = len(content)
                archive.addfile(member, io.BytesIO(content))
        (directory / 'node-manifest.json').write_text(json.dumps({
            'package': name, 'version': version, 'platform': system, 'arch': arch, 'napi': 8,
            'filename': filename, 'sha256': hashlib.sha256((directory / filename).read_bytes()).hexdigest(),
        }))

    def selector(self, version='1.2.3', dependencies=None, package_changes=None, missing_entry=None):
        directory = self.root / 'selector'
        directory.mkdir(exist_ok=True)
        name = '@encos/encos-driver-native'
        filename = f'encos-encos-driver-native-{version}.tgz'
        dependencies = dependencies if dependencies is not None else {
            '@encos/encos-driver-native-' + suffix: version for suffix in publish.PLATFORMS}
        package = {'name': name, 'version': version, 'type': 'module',
                   'main': './dist/index.js', 'types': './types/index-native.d.ts',
                   'exports': {'.': {'types': './types/index-native.d.ts', 'import': './dist/index.js'}},
                   'optionalDependencies': dependencies}
        package.update(package_changes or {})
        with tarfile.open(directory / filename, 'w:gz') as archive:
            for path, content in {
                'package/package.json': json.dumps(package).encode(),
                'package/dist/index.js': b'fixture',
                'package/dist/loader.js': b'fixture',
                'package/types/index-native.d.ts': b'fixture',
            }.items():
                if path == missing_entry:
                    continue
                member = tarfile.TarInfo(path)
                member.size = len(content)
                archive.addfile(member, io.BytesIO(content))
        (directory / 'selector-manifest.json').write_text(json.dumps({
            'package': name, 'version': version, 'filename': filename,
            'sha256': hashlib.sha256((directory / filename).read_bytes()).hexdigest(),
            'optionalDependencies': dependencies,
        }))

    def test_complete_candidates(self):
        archives = publish.candidates(self.root)
        self.assertEqual(len(archives), 4)
        self.assertEqual(archives[-1].parent.name, 'selector')

    def test_missing_selector(self):
        (self.root / 'selector/selector-manifest.json').unlink()
        with self.assertRaises(FileNotFoundError):
            publish.candidates(self.root)

    def test_tampered_selector(self):
        next((self.root / 'selector').glob('*.tgz')).write_bytes(b'bad')
        with self.assertRaisesRegex(ValueError, 'Checksum mismatch'):
            publish.candidates(self.root)

    def test_selector_version_mismatch(self):
        self.selector(version='1.2.4')
        with self.assertRaisesRegex(ValueError, 'version'):
            publish.candidates(self.root)

    def test_selector_dependencies_must_match_all_platforms_exactly(self):
        valid = {'@encos/encos-driver-native-' + suffix: '1.2.3' for suffix in publish.PLATFORMS}
        for dependencies in ({}, {**valid, next(iter(valid)): '^1.2.3'},
                             {**valid, '@encos/unexpected': '1.2.3'}):
            with self.subTest(dependencies=dependencies):
                self.selector(dependencies=dependencies)
                with self.assertRaisesRegex(ValueError, 'dependencies'):
                    publish.candidates(self.root)

    def test_selector_archive_dependencies_match_manifest(self):
        self.selector(package_changes={'optionalDependencies': {}})
        with self.assertRaisesRegex(ValueError, 'dependencies'):
            publish.candidates(self.root)

    def test_selector_entry_metadata_and_files(self):
        for changes in ({'main': './wrong.js'}, {'types': './wrong.d.ts'},
                        {'type': 'commonjs'}, {'exports': {}}, {'dependencies': {'other': '1'}},
                        {'scripts': {'postinstall': 'node install.js'}}, {'os': ['linux']},
                        {'version': '1.2.4'}, {'name': '@encos/wrong'}):
            with self.subTest(changes=changes):
                self.selector(package_changes=changes)
                with self.assertRaises(ValueError):
                    publish.candidates(self.root)
        self.selector(missing_entry='package/types/index-native.d.ts')
        with self.assertRaisesRegex(ValueError, 'Missing package entry'):
            publish.candidates(self.root)

    def test_invalid_selector_manifest(self):
        path = self.root / 'selector/selector-manifest.json'
        original = json.loads(path.read_text())
        for changes in ({'filename': '../outside.tgz'}, {'package': '@encos/wrong'}):
            with self.subTest(changes=changes):
                path.write_text(json.dumps({**original, **changes}))
                with self.assertRaises(ValueError):
                    publish.candidates(self.root)

    def test_default_dry_run_never_publishes(self):
        with patch('sys.argv', ['publish.py', str(self.root)]), patch.object(publish.subprocess, 'run') as run:
            publish.main()
        run.assert_not_called()

    def test_publication_order(self):
        with patch('sys.argv', ['publish.py', str(self.root), '--publish']), \
                patch.dict(publish.os.environ, {'USER_PASSWORD': 'fixture'}), \
                patch.object(publish.GiteaPackages, 'get_json', return_value=None), \
                patch.object(publish.subprocess, 'run') as run:
            publish.main()
        self.assertEqual([Path(call.args[0][2]).parent.name for call in run.call_args_list],
                         [*publish.PLATFORMS, 'selector'])

    def test_invalid_selector_prevents_any_publication(self):
        self.selector(dependencies={})
        with patch('sys.argv', ['publish.py', str(self.root), '--publish']), \
                patch.object(publish.subprocess, 'run') as run:
            with self.assertRaises(ValueError):
                publish.main()
        run.assert_not_called()

    def test_platform_failure_prevents_selector_publication(self):
        with patch('sys.argv', ['publish.py', str(self.root), '--publish']), \
                patch.dict(publish.os.environ, {'USER_PASSWORD': 'fixture'}), \
                patch.object(publish.GiteaPackages, 'get_json', return_value=None), \
                patch.object(publish.subprocess, 'run', side_effect=[None, subprocess.CalledProcessError(1, 'npm')]) as run:
            with self.assertRaises(subprocess.CalledProcessError):
                publish.main()
        self.assertEqual([Path(call.args[0][2]).parent.name for call in run.call_args_list],
                         list(publish.PLATFORMS)[:2])

    @staticmethod
    def npm_metadata(name, *, versioned_route=True, latest='1.2.3'):
        archive = 'encos-driver-1.2.3.tgz'
        tar_dir = '1.2.3/' if versioned_route else ''
        return {'versions': {'1.2.3': {'dist': {'tarball': f'{publish.REGISTRY}{name}/-/{tar_dir}{archive}'}},
                             '1.2.4': {}},
                'dist-tags': {'latest': latest}}

    def test_existing_npm_versions_are_removed_before_each_upload(self):
        platform = self.npm_metadata('%40encos%2Fencos-driver-native-linux-x64-gnu')
        selector = self.npm_metadata('@encos/encos-driver-native', versioned_route=False)
        other_version = {'versions': {'1.2.4': {}}}
        with patch.dict(publish.os.environ, {'USER_PASSWORD': 'fixture'}), \
                patch.object(publish, 'GiteaPackages') as registry_class, \
                patch.object(publish.subprocess, 'run') as run:
            registry = registry_class.return_value
            registry.get_json.side_effect = [platform, other_version, None, selector]
            actions = Mock()
            actions.attach_mock(registry.delete, 'delete')
            actions.attach_mock(run, 'run')
            publish.publish_archives(publish.candidates(self.root))
        self.assertEqual(registry.get_json.call_args_list[0].args, (
            '/api/packages/packages/npm/@encos%2Fencos-driver-native-linux-x64-gnu',
        ))
        self.assertEqual([call[0] for call in actions.mock_calls], ['delete', 'run', 'run', 'run', 'delete', 'run'])
        self.assertEqual([call.args[0] for call in registry.delete.call_args_list], [
            '/api/packages/packages/npm/%40encos%2Fencos-driver-native-linux-x64-gnu/-/1.2.3/encos-driver-1.2.3.tgz/-rev/encos-ci',
            '/api/packages/packages/npm/@encos/encos-driver-native/-/encos-driver-1.2.3.tgz/-rev/encos-ci',
        ])

    def test_replacing_older_version_preserves_latest_tag(self):
        archive = self.wasm_archive()
        metadata = self.npm_metadata('@encos/encos-driver', latest='1.2.4')
        with patch.dict(publish.os.environ, {'USER_PASSWORD': 'fixture'}), \
                patch.object(publish.GiteaPackages, 'get_json', return_value=metadata), \
                patch.object(publish.GiteaPackages, 'delete'), \
                patch.object(publish.subprocess, 'run') as run:
            publish.publish_archives([archive])
        upload, remove_tag = [call.args[0] for call in run.call_args_list]
        self.assertEqual(upload[upload.index('--tag') + 1], 'encos-republish-1.2.3')
        self.assertEqual(remove_tag[1:5], ['dist-tag', 'rm', '@encos/encos-driver', 'encos-republish-1.2.3'])

    def test_retry_keeps_latest_after_failed_historical_upload_or_tag_cleanup(self):
        name, version = '@encos/encos-driver', '1.2.3'
        temporary = 'encos-republish-1.2.3'
        for tags, replacing in (({'latest': '1.2.4'}, False),
                                ({'latest': '1.2.4', temporary: version}, True)):
            with self.subTest(tags=tags, replacing=replacing):
                self.assertEqual(publish.npm_publish_tags(name, version, tags, replacing), (temporary, [], True))

    def test_npm_lookup_error_prevents_any_change(self):
        with patch.dict(publish.os.environ, {'USER_PASSWORD': 'fixture'}), \
                patch.object(publish.GiteaPackages, 'get_json',
                             side_effect=[None, ValueError('HTTP 403')]), \
                patch.object(publish.subprocess, 'run') as run:
            with self.assertRaisesRegex(ValueError, 'HTTP 403'):
                publish.publish_archives(publish.candidates(self.root))
        run.assert_not_called()

    def wasm_archive(self, *, package_name='@encos/encos-driver', include_wasm=True):
        archive = self.root / 'encos-encos-driver-1.2.3.tgz'
        entries = {'package/package.json': json.dumps({'name': package_name, 'version': '1.2.3'}).encode(),
                   'package/dist/index.js': b'fixture'}
        if include_wasm:
            entries['package/dist/encosdriver_wasm.wasm'] = b'fixture'
        with tarfile.open(archive, 'w:gz') as source:
            for path, content in entries.items():
                member = tarfile.TarInfo(path)
                member.size = len(content)
                source.addfile(member, io.BytesIO(content))
        return archive

    def test_wasm_dispatch_reuses_exact_version_replacement(self):
        archive = self.wasm_archive()
        metadata = self.npm_metadata('@encos/encos-driver')
        with patch('sys.argv', ['publish.py', str(self.root), '--wasm', '--publish']), \
                patch.dict(publish.os.environ, {'USER_PASSWORD': 'fixture'}), \
                patch.object(publish.GiteaPackages, 'get_json', return_value=metadata) as get_json, \
                patch.object(publish.GiteaPackages, 'delete') as delete, \
                patch.object(publish.subprocess, 'run') as run:
            publish.main()
        get_json.assert_called_once_with('/api/packages/packages/npm/@encos%2Fencos-driver')
        self.assertIn('/@encos/encos-driver/-/1.2.3/', delete.call_args.args[0])
        self.assertEqual(run.call_args.args[0][1:3], ['publish', str(archive)])

    def test_wasm_requires_its_package_name_and_payload(self):
        for params, message in (({'package_name': '@encos/wrong'}, 'WASM package identity'),
                                ({'include_wasm': False}, 'Missing package entry')):
            with self.subTest(params=params):
                self.wasm_archive(**params)
                with self.assertRaisesRegex(ValueError, message):
                    publish.wasm_candidates(self.root)

    def test_version_mismatch(self):
        self.candidate('win32-x64', '1.2.4')
        with self.assertRaisesRegex(ValueError, 'versions differ'):
            publish.candidates(self.root)

    def test_tampered_archive(self):
        next((self.root / 'linux-x64-gnu').glob('*.tgz')).write_bytes(b'bad')
        with self.assertRaisesRegex(ValueError, 'Checksum mismatch'):
            publish.candidates(self.root)

    def test_wrong_architecture_inside_package(self):
        self.candidate('linux-arm64-gnu', package_arch='x64')
        with self.assertRaisesRegex(ValueError, 'Archive metadata mismatch'):
            publish.candidates(self.root)

    def test_missing_platform(self):
        (self.root / 'win32-x64/node-manifest.json').unlink()
        with self.assertRaises(FileNotFoundError):
            publish.candidates(self.root)


if __name__ == '__main__':
    unittest.main()
