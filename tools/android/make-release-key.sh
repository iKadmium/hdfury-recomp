#!/usr/bin/env bash
# Make the key that signs release APKs, once, on the machine that builds the
# releases (tools/release.sh's build machine). Two files, outside any clone:
#   <prefix>.jks   the keystore (one RSA 4096 key)
#   <prefix>.env   HDFURY_ANDROID_KEY_ALIAS and HDFURY_ANDROID_KEYSTORE_PASS
# prefix: HDFURY_ANDROID_SIGNING, default ~/.hdfury/android-release, where
# tools/build-release.sh looks for them. The password is random.
#
# Back both files up somewhere safe. Every APK the project ever releases has
# to be signed with this same key: Android installs an update only over an
# app signed with the key it was first installed with, so with the key lost,
# players have to uninstall (and lose what the app keeps) to update.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
export MSYS_NO_PATHCONV=1
PREFIX="${HDFURY_ANDROID_SIGNING:-$HOME/.hdfury/android-release}"
ALIAS="${HDFURY_ANDROID_KEY_ALIAS:-hdfury-release}"
if [ -e "$PREFIX.jks" ] || [ -e "$PREFIX.env" ]; then
    echo "$PREFIX.jks or $PREFIX.env exists already: not replacing a release key" >&2
    exit 1
fi
DIR="$(dirname "$PREFIX")"
NAME="$(basename "$PREFIX")"
mkdir -p "$DIR"
chmod 700 "$DIR" 2>/dev/null || true
HOST_DIR="$(cd "$DIR" && (pwd -W 2>/dev/null || pwd))"
docker build -q -t hdfury/dev -f "$(cd "$ROOT" && (pwd -W 2>/dev/null || pwd))/.devcontainer/Dockerfile" \
    "$(cd "$ROOT" && (pwd -W 2>/dev/null || pwd))" >/dev/null
docker run --rm -v "$HOST_DIR:/keys" --user root hdfury/dev bash -c '
    set -euo pipefail
    name=$1; alias=$2
    pass=$(head -c 32 /dev/urandom | base64 | tr -d "/+=" | head -c 32)
    keytool -genkeypair -keystore "/keys/$name.jks" -storetype PKCS12 -storepass "$pass" \
        -alias "$alias" -keyalg RSA -keysize 4096 -validity 36500 \
        -dname "CN=hdfury-recomp, O=hdfury-recomp" >/dev/null 2>&1
    printf "HDFURY_ANDROID_KEY_ALIAS=%s\nHDFURY_ANDROID_KEYSTORE_PASS=%s\n" "$alias" "$pass" > "/keys/$name.env"
    chmod 600 "/keys/$name.jks" "/keys/$name.env"
    # The dev container'"'"'s user (uid 1000, the usual first user on Linux)
    # reads the keystore when it signs (tools/dev.sh mounts it).
    chown 1000:1000 "/keys/$name.jks" "/keys/$name.env"
    keytool -list -keystore "/keys/$name.jks" -storepass "$pass" -alias "$alias" | grep -i "fingerprint"
' _ "$NAME" "$ALIAS"
echo "Release key made: $PREFIX.jks (alias $ALIAS), password in $PREFIX.env."
echo "Back up both files somewhere safe: every future APK must be signed with this key."
