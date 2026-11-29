#!/usr/bin/env bash
# Run a command inside the dev container, from the host (Git Bash or Linux).
#   tools/dev.sh cmake --preset windows-x64-debug
#   tools/dev.sh            # interactive shell
# VS Code users can instead "Reopen in Container" (.devcontainer/).
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
export MSYS_NO_PATHCONV=1
HOST_ROOT="$(cd "$ROOT" && (pwd -W 2>/dev/null || pwd))"
IMAGE=hdfury/dev

docker build -q -t "$IMAGE" -f "$HOST_ROOT/.devcontainer/Dockerfile" "$HOST_ROOT" >/dev/null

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
    "$IMAGE" "${@:-bash}"
