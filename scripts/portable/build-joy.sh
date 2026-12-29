#!/usr/bin/env bash
# SPDX-FileCopyrightText: 2026 Encos
# SPDX-License-Identifier: MIT
set -euo pipefail
repo_root=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
output=$(cd "${1:?Usage: build-joy.sh DRIVER_OUTPUT JOY_SOURCE CANDIDATE_DIRECTORY}" && pwd)
joy_source=$(cd "${2:?Missing Joy source directory}" && pwd)
candidate=${3:?Missing Joy candidate directory}
[[ $(git -C "$joy_source" rev-parse --show-toplevel) == "$joy_source" ]]
revision=$(git -C "$joy_source" rev-parse --verify HEAD)
[[ $revision =~ ^[0-9a-f]{40}$ ]]
[[ -z $(git -C "$joy_source" status --porcelain) ]]
sdk="$output/stage/usr"
arch=$(cat "$output/architecture")
shopt -s nullglob
driver_debs=("$output"/packages/libencosdriver_*_"$arch".deb)
[[ ${#driver_debs[@]} == 1 ]]
version=$(dpkg-deb -f "${driver_debs[0]}" Version)
[[ $version =~ ^[0-9]+(\.[0-9]+)*$ ]]
[[ $(dpkg-deb -f "${driver_debs[0]}" Architecture) == "$arch" ]]
[[ ! -e "$sdk/lib/encosPlugins/libJoyDevice.so" ]]

work=$(mktemp -d "$output/joy.XXXXXX")
trap 'rm -rf "$work"' EXIT
cmake -S "$joy_source" -B "$work/build" \
    -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=ON \
    -DCMAKE_INSTALL_PREFIX=/usr \
    -DCMAKE_PREFIX_PATH="$sdk" -DJOY_PLUGIN_INSTALL_DIR=/usr/lib/encosPlugins \
    -DJOY_DRIVER_DEB_VERSION="$version" \
    -DCMAKE_VISIBILITY_INLINES_HIDDEN=ON \
    -DCMAKE_SHARED_LINKER_FLAGS=-Wl,--exclude-libs,ALL \
    -DCMAKE_INSTALL_RPATH='$ORIGIN/..'
cmake --build "$work/build" -j"${ENCOS_BUILD_JOBS:-4}"
LD_LIBRARY_PATH="$sdk/lib" ctest --test-dir "$work/build" --output-on-failure

# 可移植镜像不提供 dpkg-shlibdeps。Joy 的系统库依赖由同版本驱动 DEB 提供，
# 并通过解包后的 ELF 审计和 Ubuntu 安装测试验证。
cpack --config "$work/build/CPackConfig.cmake" -G DEB -B "$work/packages" \
    -D CPACK_PACKAGE_VERSION="$version" -D CPACK_DEBIAN_PACKAGE_VERSION="$version" \
    -D CPACK_DEBIAN_PACKAGE_ARCHITECTURE="$arch" -D CPACK_DEBIAN_PACKAGE_SHLIBDEPS=OFF
deb="libencosdriver-plugin-joy_${version}_${arch}.deb"
[[ $(dpkg-deb -f "$work/packages/$deb" Depends) == "libencosdriver (= $version)" ]]

dpkg-deb -x "$work/packages/$deb" "$work/extracted"
plugin=usr/lib/encosPlugins/libJoyDevice.so
copyright=usr/share/doc/libencosdriver-plugin-joy/copyright
files=$(find "$work/extracted" ! -type d -printf '%P\n' | LC_ALL=C sort)
[[ "$files" == "$plugin"$'\n'"$copyright" ]]
[[ -f "$work/extracted/$plugin" && ! -L "$work/extracted/$plugin" ]]
[[ -f "$work/extracted/$copyright" && ! -L "$work/extracted/$copyright" ]]
cp -al "$sdk/lib/." "$work/extracted/usr/lib"
python3 "$repo_root/scripts/portable/bundle.py" "$work/extracted/usr" \
    --audit-only --private-directory lib/encosPlugins/deps

mkdir -p "$candidate"
cp "$work/packages/$deb" "$candidate/"
patchelf --set-rpath '$ORIGIN' "$work/build/joy_protocol_test"
tar -czf "$candidate/joy-verification-$arch.tar.gz" -C "$work/build" joy_protocol_test
printf '%s\n' "$revision" > "$candidate/joy-source-$arch.txt"
(cd "$candidate" && sha256sum "./$deb" "./joy-verification-$arch.tar.gz" "./joy-source-$arch.txt" > "SHA256SUMS-$arch")
