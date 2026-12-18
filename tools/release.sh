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
#   HDFURY_RELEASE_DIR    its clone: relative to its home (default hdfury-release;
#                         cloned on first use), or absolute (C:/Work/hdfury-release)
#   HDFURY_RELEASE_BASH   the command that starts Git Bash there (found by itself)
#   HDFURY_RELEASE_JOBS   parallel compiles there (see docs/RELEASING.md: ~3 GB each)
#
# The build machine needs git, bash and Docker (Windows: OpenSSH Server, any
# login shell; Git for Windows; Docker Desktop running);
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

# A bash on the build machine, whatever its SSH login shell is (bash, cmd,
# PowerShell, Nushell ...), and not WSL's: on Windows, a plain `bash` is often
# C:\Windows\System32\bash.exe (WSL), and the build needs Git Bash, whose
# docker is Docker Desktop's. HDFURY_RELEASE_BASH sets the command outright
# (as the remote shell would run it).
GITBASH="C:/Program Files/Git/bin/bash.exe"
if [ -n "${HDFURY_RELEASE_BASH:-}" ]; then
    RBASH="$HDFURY_RELEASE_BASH"
else
    RBASH=""
    for cand in "bash" "^'$GITBASH'" "\"$GITBASH\"" "& '$GITBASH'"; do
        out="$(ssh -o BatchMode=yes "$HOST" "$cand -c \"echo HDFURY_BASH; uname -sr\"" 2>/dev/null || true)"
        case "$out" in
            *HDFURY_BASH*)
                case "$out" in *[Mm]icrosoft*) continue ;; esac   # WSL
                RBASH="$cand"; break ;;
        esac
    done
    [ -n "$RBASH" ] || { echo "no usable bash on $HOST (Git Bash, not WSL): set HDFURY_RELEASE_BASH" >&2; exit 1; }
fi
echo "[release] build machine's bash: $RBASH"

# The build, on the build machine (bash there reads the script from here).
ssh -o BatchMode=yes "$HOST" "$RBASH -s -- $DIR $URL $SHA $TAG ${HDFURY_RELEASE_JOBS:-0}" <<'REMOTE'
set -euo pipefail
dir=$1; url=$2; sha=$3; tag=$4; jobs=$5
cd ~
[ -d "$dir/.git" ] || git clone -q "$url" "$dir"
cd "$dir"
# The release commit is checked out here: never over someone's uncommitted work.
if [ -n "$(git status --porcelain --untracked-files=no --ignore-submodules=all)" ]; then
    echo "$PWD has uncommitted changes: not touching it (use a clone of its own: HDFURY_RELEASE_DIR)" >&2
    exit 1
fi
# LF checkouts, submodules included: our patches (patches/ps3recomp) are LF,
# and Git for Windows' system config (core.autocrlf=true) would check the
# submodules out with CRLF, which no patch applies to. This repository's own
# .gitattributes already says LF; the submodules have none.
git config core.autocrlf false
export GIT_CONFIG_COUNT=1 GIT_CONFIG_KEY_0=core.autocrlf GIT_CONFIG_VALUE_0=false
git fetch -q --tags origin
git checkout -q --detach "$sha"
git submodule sync -q --recursive
git submodule update -q --init --recursive --force   # clean submodules: configure re-applies our patches
git submodule foreach -q --recursive 'git clean -fdq'   # and no files an earlier release's patches added
# A submodule checked out with CRLF before (an earlier release here): again, with LF.
git submodule foreach -q --recursive '
    git config core.autocrlf false
    if git ls-files --eol | grep -q "i/lf *w/crlf"; then
        echo "[release] $displaypath: checked out with CRLF; checking it out again with LF"
        git rm -r -q --cached . && git reset -q --hard
    fi'
[ "$(git rev-parse HEAD)" = "$sha" ] || { echo "checkout is not $sha" >&2; exit 1; }
if [ "$jobs" != 0 ]; then HDFURY_RELEASE_JOBS=$jobs bash tools/build-release.sh "$tag"; else bash tools/build-release.sh "$tag"; fi
REMOTE

# The packages, checked here against the build machine's SHA256SUMS.
LOCAL="out/release/$TAG"
rm -rf "$LOCAL"
mkdir -p "$LOCAL"
# An absolute Windows path (C:/...) is /C:/... to the SSH server's file transfer.
SDIR="$DIR"
case "$DIR" in [A-Za-z]:/*|[A-Za-z]:\\*) SDIR="/${DIR//\\//}" ;; esac
scp -q -o BatchMode=yes "$HOST:$SDIR/out/release/$TAG/*" "$LOCAL/"
(cd "$LOCAL" && sha256sum -c SHA256SUMS)

if [ "$RELEASE" = 1 ]; then
    flags=(--draft)
    [ "$PUBLISH" = 1 ] && flags=()
    gh release create "$TAG" "$LOCAL"/hdfury-recomp-* "$LOCAL/SHA256SUMS" \
        --target "$SHA" --title "$TAG" --generate-notes "${flags[@]}"
    echo "[release] $TAG created at $SHA$([ "$PUBLISH" = 1 ] || echo ' (draft: publish it on GitHub)')"
fi
