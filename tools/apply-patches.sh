#!/usr/bin/env bash
# Apply our local fixes to the ps3recomp submodule (patches/ps3recomp/*.patch).
# Idempotent: already-applied patches are skipped.
#
# Patches are applied in order, so the submodule always holds the first k of
# them. k is found by reverse-applying patches k..1, newest first, to a scratch
# copy of the files they touch: checking each patch on its own is not enough
# once a later patch edits lines an earlier one uses as context (that earlier
# patch no longer reverse-applies by itself, though it is applied).
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
SUB="$ROOT/external/ps3recomp"

shopt -s nullglob
patches=("$ROOT"/patches/ps3recomp/*.patch)
n=${#patches[@]}
[ "$n" -gt 0 ] || exit 0

files=$(grep -h '^+++ b/' "${patches[@]}" | sed 's|^+++ b/||' | sort -u)
scratch=$(mktemp -d)
trap 'rm -rf "$scratch"' EXIT

# Do patches 1..k reverse-apply, k first, to the submodule's files as they are?
first_k_applied() {
    local k=$1 i
    rm -rf "$scratch/t" && mkdir -p "$scratch/t"
    for f in $files; do
        [ -e "$SUB/$f" ] || continue
        mkdir -p "$scratch/t/$(dirname "$f")"
        cp "$SUB/$f" "$scratch/t/$f"
    done
    for ((i = k - 1; i >= 0; i--)); do
        (cd "$scratch/t" && git apply --reverse "${patches[$i]}" 2>/dev/null) || return 1
    done
}

applied=0
for ((k = n; k > 0; k--)); do
    if first_k_applied "$k"; then applied=$k; break; fi
done

for ((i = 0; i < n; i++)); do
    name=$(basename "${patches[$i]}")
    if [ "$i" -lt "$applied" ]; then
        echo "  already applied: $name"
    else
        git -C "$SUB" apply "${patches[$i]}"
        echo "  applied:         $name"
    fi
done

# The other submodules' local fixes (patches/<submodule>/*.patch, e.g.
# patches/SDL): few and independent, so each is checked on its own.
for dir in "$ROOT"/patches/*/; do
    sub=$(basename "$dir")
    [ "$sub" = ps3recomp ] && continue
    [ -d "$ROOT/external/$sub" ] || continue
    for p in "$dir"*.patch; do
        if git -C "$ROOT/external/$sub" apply --reverse --check "$p" 2>/dev/null; then
            echo "  already applied: $sub/$(basename "$p")"
        else
            git -C "$ROOT/external/$sub" apply "$p"
            echo "  applied:         $sub/$(basename "$p")"
        fi
    done
done
