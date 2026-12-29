#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Encos
# SPDX-License-Identifier: MIT
"""校验并发布原生或 WASM npm 候选归档，默认仅校验。"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import tarfile
import tempfile
from urllib.parse import quote, unquote, urlsplit

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'ci'))
from gitea_packages import GITEA_URL, PACKAGE_API, GiteaPackages, package_credential

PLATFORMS = {'linux-x64-gnu': ('linux', 'x64'), 'linux-arm64-gnu': ('linux', 'arm64'),
             'win32-x64': ('win32', 'x64')}
REGISTRY = f'{GITEA_URL}{PACKAGE_API}/npm/'
WASM_PACKAGE = '@encos/encos-driver'
NATIVE_PACKAGE = '@encos/encos-driver-native'


def validate_entries(source, package, entry, types, required=()):
    if (package.get('type'), package.get('main'), package.get('types')) != ('module', entry, types):
        raise ValueError('Archive entry metadata mismatch')
    if package.get('exports') != {'.': {'types': types, 'import': entry}}:
        raise ValueError('Archive exports metadata mismatch')
    require_archive_entries(source, (entry[2:], types[2:], *required))


def require_archive_entries(source, paths):
    for path in paths:
        name = 'package/' + path
        try:
            member = source.getmember(name)
        except KeyError as error:
            raise ValueError(f'Missing package entry: {name}') from error
        if not member.isfile():
            raise ValueError(f'Invalid package entry: {name}')


def selector_candidate(root, version):
    directory = root / 'selector'
    manifest = json.loads((directory / 'selector-manifest.json').read_text())
    name = NATIVE_PACKAGE
    dependencies = {'@encos/encos-driver-native-' + suffix: version for suffix in PLATFORMS}
    if manifest['package'] != name or manifest['version'] != version:
        raise ValueError('Selector identity or version mismatch')
    if manifest.get('optionalDependencies') != dependencies:
        raise ValueError('Selector dependencies mismatch')
    filename = f'encos-encos-driver-native-{version}.tgz'
    if manifest['filename'] != filename or '/' in filename or '\\' in filename:
        raise ValueError('Invalid selector filename')
    archive = directory / filename
    if archive.is_symlink() or hashlib.sha256(archive.read_bytes()).hexdigest() != manifest['sha256']:
        raise ValueError('Checksum mismatch: selector')
    with tarfile.open(archive) as source:
        package = json.load(source.extractfile('package/package.json'))
        if (package['name'], package['version']) != (name, version):
            raise ValueError('Archive metadata mismatch: selector')
        if package.get('optionalDependencies') != dependencies or package.get('dependencies'):
            raise ValueError('Selector archive dependencies mismatch')
        if any(key in package.get('scripts', {}) for key in ('preinstall', 'install', 'postinstall')):
            raise ValueError('Selector must not have install scripts')
        if any(key in package for key in ('os', 'cpu', 'libc')):
            raise ValueError('Selector must not restrict platform metadata')
        validate_entries(source, package, './dist/index.js', './types/index-native.d.ts', ('dist/loader.js',))
    return archive


def candidates(root):
    result = []
    versions = set()
    for suffix, (system, arch) in PLATFORMS.items():
        directory = root / suffix
        manifest = json.loads((directory / 'node-manifest.json').read_text())
        name = NATIVE_PACKAGE + '-' + suffix
        if (manifest['package'], manifest['platform'], manifest['arch'], manifest['napi']) != (name, system, arch, 8):
            raise ValueError(f'Invalid platform identity: {suffix}')
        version = manifest['version']
        filename = f'encos-encos-driver-native-{suffix}-{version}.tgz'
        if manifest['filename'] != filename or '/' in filename or '\\' in filename:
            raise ValueError('Invalid package filename')
        archive = directory / filename
        if archive.is_symlink() or hashlib.sha256(archive.read_bytes()).hexdigest() != manifest['sha256']:
            raise ValueError(f'Checksum mismatch: {suffix}')
        with tarfile.open(archive) as source:
            package = json.load(source.extractfile('package/package.json'))
            if (package['name'], package['version'], package['os'], package['cpu']) != (name, version, [system], [arch]):
                raise ValueError(f'Archive metadata mismatch: {suffix}')
            if system == 'linux' and package.get('libc') != ['glibc']:
                raise ValueError('Linux package must declare glibc')
            validate_entries(source, package, './dist/index-native.js', './dist/index-native.d.ts',
                             ('native/encosdriver.node',))
            names = set(source.getnames())
            if any('third-party-sources/' in item or item.endswith('.wasm') for item in names):
                raise ValueError('Unexpected source or WASM artifact')
        versions.add(version)
        result.append(archive)
    if len(versions) != 1:
        raise ValueError('Platform versions differ')
    result.append(selector_candidate(root, next(iter(versions))))
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('directory', type=Path)
    parser.add_argument('--publish', action='store_true')
    parser.add_argument('--wasm', action='store_true', help='验证或发布独立的 WASM npm 候选包')
    args = parser.parse_args()
    archives = wasm_candidates(args.directory) if args.wasm else candidates(args.directory)
    if not args.publish:
        for archive in archives:
            print(f'Verified: {archive.name}')
        return
    publish_archives(archives)


def release_metadata(archive):
    with tarfile.open(archive) as source:
        return json.load(source.extractfile('package/package.json'))


def wasm_candidates(directory):
    archives = list(directory.glob('*.tgz'))
    if len(archives) != 1 or archives[0].is_symlink():
        raise ValueError('Expected exactly one packed WASM npm archive')
    archive = archives[0]
    with tarfile.open(archive) as source:
        metadata = json.load(source.extractfile('package/package.json'))
        if metadata['name'] != WASM_PACKAGE or archive.name != f"encos-encos-driver-{metadata['version']}.tgz":
            raise ValueError('Invalid WASM package identity')
        require_archive_entries(source, ('dist/index.js', 'dist/encosdriver_wasm.wasm'))
    return archives


def npm_delete_path(name, version, entry):
    tarball = urlsplit(entry['dist']['tarball']).path
    prefix = f'{PACKAGE_API}/npm/{name}/-/'
    decoded = unquote(tarball)
    parts = decoded.removeprefix(prefix).split('/')
    if (not decoded.startswith(prefix) or parts[:-1] not in ([], [version])
            or not re.fullmatch(r'[a-zA-Z0-9._-]+-' + re.escape(version) + r'\.tgz', parts[-1])):
        raise ValueError(f'Invalid Gitea tarball path for {name}@{version}')
    # Gitea 通过归档路由删除单个版本，服务端不校验 npm 协议中的 revision。
    return f'{tarball}/-rev/encos-ci'


def npm_publish_tags(name, version, tags, replacing):
    temporary = f'encos-republish-{version}'
    previous = [tag for tag, target in tags.items() if target == version and tag != temporary]
    latest = tags.get('latest')
    if latest is None or latest == version:
        return 'latest', previous, False
    latest_version = re.match(r'(\d+)\.(\d+)\.(\d+)(?:[-+]|$)', latest)
    latest_is_newer = latest_version and tuple(map(int, latest_version.groups())) > tuple(map(int, version.split('.')))
    if not replacing and not latest_is_newer:
        return 'latest', previous, False
    if previous:
        return previous[0], previous, False
    if tags.get(temporary, version) != version:
        raise ValueError(f'Temporary npm tag already exists for {name}: {temporary}')
    return temporary, previous, True


def publish_archives(archives):
    expected_names = {WASM_PACKAGE, NATIVE_PACKAGE, *(NATIVE_PACKAGE + '-' + suffix for suffix in PLATFORMS)}
    releases = []
    for archive in archives:
        metadata = release_metadata(archive)
        name, version = metadata['name'], metadata['version']
        if name not in expected_names or not re.fullmatch(r'[0-9]+\.[0-9]+\.[0-9]+', version):
            raise ValueError(f'Invalid npm package identity: {archive.name}')
        releases.append((archive, name, version))

    token = package_credential()
    registry = GiteaPackages(f'Bearer {token}')
    plans = []
    for _, name, version in releases:
        # Gitea 的 npm 元数据按包名查询，versions 包含该包所有已发布版本。
        metadata = registry.get_json(f"{PACKAGE_API}/npm/{quote(name, safe='@')}")
        if metadata is None:
            metadata = {'versions': {}}
        versions = metadata.get('versions')
        if not isinstance(versions, dict):
            raise ValueError(f'Invalid npm registry versions for {name}')
        path = npm_delete_path(name, version, versions[version]) if version in versions else None
        plans.append((path, *npm_publish_tags(name, version, metadata.get('dist-tags', {}), path is not None)))
    with tempfile.TemporaryDirectory(prefix='encos-node-publish-') as work:
        config = Path(work) / '.npmrc'
        config.write_text(f"@encos:registry={REGISTRY}\n{REGISTRY.removeprefix('https:')}:_authToken={token}\n")
        config.chmod(0o600)
        env = {**os.environ, 'NPM_CONFIG_USERCONFIG': str(config)}
        for (archive, name, version), (path, tag, previous_tags, temporary_tag) in zip(releases, plans):
            if path:
                registry.delete(path)
            subprocess.run(['npm', 'publish', str(archive.resolve()), '--ignore-scripts', '--tag', tag,
                            '--registry', REGISTRY],
                           cwd=work, env=env, check=True)
            for previous_tag in previous_tags:
                if previous_tag != tag:
                    subprocess.run(['npm', 'dist-tag', 'add', f'{name}@{version}', previous_tag, '--registry', REGISTRY],
                                   cwd=work, env=env, check=True)
            if temporary_tag:
                subprocess.run(['npm', 'dist-tag', 'rm', name, tag, '--registry', REGISTRY],
                               cwd=work, env=env, check=True)


if __name__ == '__main__':
    main()
