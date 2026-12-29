#!/usr/bin/env bash
# SPDX-FileCopyrightText: 2026 Encos
# SPDX-License-Identifier: MIT
set -euo pipefail
set +x
: "${USER_PASSWORD:?USER_PASSWORD is required for private dependencies}"
askpass=$(mktemp)
trap 'rm -f "$askpass"' EXIT
cat > "$askpass" <<'ASKPASS'
#!/usr/bin/env bash
# SPDX-FileCopyrightText: 2026 Encos
# SPDX-License-Identifier: MIT
case "$1" in
    *git.in.encos.cn*) ;;
    *) exit 1 ;;
esac
case "$1" in
    *Username*) printf '%s\n' "${GIT_PRIVATE_USER:-bismarckkk}" ;;
    *Password*) printf '%s\n' "$USER_PASSWORD" ;;
    *) exit 1 ;;
esac
ASKPASS
chmod 700 "$askpass"
export GIT_ASKPASS="$askpass" GIT_TERMINAL_PROMPT=0
joy_repository=https://git.in.encos.cn/bismarckkk/encos_driver_joy_plugin.git
case "${1:-submodules}" in
    igh)
        git -c credential.helper= clone --depth 1 https://git.in.encos.cn/EncosRobotics-Stack/ethercat.git ethercat
        ;;
    joy-revision)
        ref=$(git -c credential.helper= -c http.followRedirects=false ls-remote --exit-code \
            "$joy_repository" refs/heads/main)
        read -r revision _ <<< "$ref"
        [[ $revision =~ ^[0-9a-f]{40}$ ]]
        printf 'Resolved Joy main to %s\n' "$revision" >&2
        printf 'revision=%s\n' "$revision"
        ;;
    joy)
        destination=${2:?Usage: checkout-private.sh joy DESTINATION REVISION}
        revision=${3:?Missing Joy revision}
        [[ $revision =~ ^[0-9a-f]{40}$ ]]
        git init -q "$destination"
        git -C "$destination" -c credential.helper= -c http.followRedirects=false fetch --depth 1 \
            "$joy_repository" "$revision"
        git -C "$destination" checkout --detach FETCH_HEAD
        [[ $(git -C "$destination" rev-parse HEAD) == "$revision" ]]
        ;;
    *)
        git submodule sync --recursive
        git -c credential.helper= submodule update --init --recursive
        ;;
esac
