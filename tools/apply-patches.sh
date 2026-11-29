#!/usr/bin/env bash
# Apply our local fixes to the ps3recomp submodule (patches/ps3recomp/*.patch).
# Idempotent: already-applied patches are skipped. Each patch should also go
# upstream; delete it here once the submodule is bumped past the upstream fix.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
SUB="$ROOT/external/ps3recomp"

for p in "$ROOT"/patches/ps3recomp/*.patch; do
    [ -e "$p" ] || continue
    name=$(basename "$p")
    if git -C "$SUB" apply --reverse --check "$p" 2>/dev/null; then
        echo "  already applied: $name"
    else
        git -C "$SUB" apply "$p"
        echo "  applied:         $name"
    fi
done
