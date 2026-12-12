#!/usr/bin/env bash
# Make a GitHub release: build it on the build machine over SSH, bring the
# packages back, and create the release at exactly the commit that was built.
#
#   tools/release.sh <tag> [ref] [--publish] [--no-release]
#     tag           the release's tag (e.g. v0.1.0); must not exist yet
#     ref           what to build (default origin/main); must be pushed
#     --publish     publish the release (default: a draft, to write notes first)
#     --no-release  build and fetch the packages only
#   HDFURY_RELEASE_HOST   the build machine for ssh (or out/release-host)
#   HDFURY_RELEASE_DIR    its clone, relative to its home (default hdfury-release;
#                         cloned on first use)
#
# The build machine needs git, bash and Docker (Windows: OpenSSH Server with
# Git Bash as its default shell, Git for Windows, Docker Desktop running);
# see docs/RELEASING.md. Here: git, ssh/scp and gh, signed in.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"

TAG=""; REF="origin/main"; PUBLISH=0; RELEASE=1
for a in "$@"; do
    case "$a" in
        --publish) PUBLISH=1 ;;
        --no-release) RELEASE=0 ;;
        -*) echo "unknown option $a" >&2; exit 2 ;;
        *) if [ -z "$TAG" ]; then TAG=$a; else REF=$a; fi ;;
    esac
done
[ -n "$TAG" ] || { sed -n '5,10p' "$0"; exit 2; }
HOST="${HDFURY_RELEASE_HOST:-$(cat out/release-host 2>/dev/null || true)}"
[ -n "$HOST" ] || { echo "no build machine: set HDFURY_RELEASE_HOST or write out/release-host" >&2; exit 2; }
DIR="${HDFURY_RELEASE_DIR:-hdfury-release}"
URL="$(git remote get-url origin)"

# Exactly one commit, already on GitHub, and a new tag.
git fetch -q origin
SHA="$(git rev-parse --verify "$REF^{commit}")"
git branch -r --contains "$SHA" | grep -q "origin/" || { echo "$REF ($SHA) is not pushed to origin" >&2; exit 1; }
if [ -n "$(git ls-remote --tags origin "refs/tags/$TAG")" ]; then echo "tag $TAG already exists on origin" >&2; exit 1; fi
echo "[release] $TAG = $SHA ($REF), built on $HOST:$DIR"

# The build, on the build machine (bash there reads the script from here).
ssh -o BatchMode=yes "$HOST" bash -s -- "$DIR" "$URL" "$SHA" "$TAG" <<'REMOTE'
set -euo pipefail
dir=$1; url=$2; sha=$3; tag=$4
cd ~
[ -d "$dir/.git" ] || git clone -q "$url" "$dir"
cd "$dir"
git fetch -q --tags origin
git checkout -q --detach "$sha"
git submodule sync -q --recursive
git submodule update -q --init --recursive --force   # clean submodules: configure re-applies our patches
[ "$(git rev-parse HEAD)" = "$sha" ] || { echo "checkout is not $sha" >&2; exit 1; }
bash tools/build-release.sh "$tag"
REMOTE

# The packages, checked here against the build machine's SHA256SUMS.
LOCAL="out/release/$TAG"
rm -rf "$LOCAL"
mkdir -p "$LOCAL"
scp -q -o BatchMode=yes "$HOST:$DIR/out/release/$TAG/*" "$LOCAL/"
(cd "$LOCAL" && sha256sum -c SHA256SUMS)

if [ "$RELEASE" = 1 ]; then
    flags=(--draft)
    [ "$PUBLISH" = 1 ] && flags=()
    gh release create "$TAG" "$LOCAL"/hdfury-recomp-* "$LOCAL/SHA256SUMS" \
        --target "$SHA" --title "$TAG" --generate-notes "${flags[@]}"
    echo "[release] $TAG created at $SHA$([ "$PUBLISH" = 1 ] || echo ' (draft: publish it on GitHub)')"
fi
