#!/usr/bin/env bash
# Run a command inside the dev container, from the host (Git Bash or Linux).
#   tools/dev.sh cmake --preset windows-x64-debug
#   tools/dev.sh            # interactive shell
# VS Code users can instead "Reopen in Container" (.devcontainer/).
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
export MSYS_NO_PATHCONV=1
HOST_ROOT="$(cd "$ROOT" && (pwd -W 2>/dev/null || pwd))"
# WSL's bash (Windows' plain `bash`) gives Docker Desktop paths it cannot
# find (/mnt/c/...): this wants Git Bash there.
if grep -qi microsoft /proc/sys/kernel/osrelease 2>/dev/null && [ "${ROOT#/mnt/}" != "$ROOT" ]; then
    echo "tools/dev.sh: this is WSL's bash; run it from Git Bash (C:/Program Files/Git/bin/bash.exe)" >&2
    exit 1
fi
IMAGE=hdfury/dev

# CI builds the image itself (with a layer cache) and sets HDFURY_SKIP_IMAGE_BUILD=1.
if [ -z "${HDFURY_SKIP_IMAGE_BUILD:-}" ]; then
    docker build -q -t "$IMAGE" -f "$HOST_ROOT/.devcontainer/Dockerfile" "$HOST_ROOT" >/dev/null
fi

# Named volumes keep build trees and ccache off the (slow) Windows bind mount.
docker volume create hdfury-recomp-build >/dev/null
docker volume create hdfury-recomp-ccache >/dev/null
docker run --rm --user root -v hdfury-recomp-build:/b -v hdfury-recomp-ccache:/c "$IMAGE" \
    chown dev:dev /b /c

tty=(); [ -t 0 ] && [ -t 1 ] && tty=(-it)
exec docker run --rm "${tty[@]}" \
    -v "$HOST_ROOT:/workspace" \
    -v hdfury-recomp-build:/workspace/build \
    -v hdfury-recomp-ccache:/ccache \
    -w /workspace \
    -e GIT_CONFIG_COUNT=1 -e GIT_CONFIG_KEY_0=safe.directory -e GIT_CONFIG_VALUE_0='*' \
    "$IMAGE" "${@:-bash}"
