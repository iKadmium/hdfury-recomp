# Headless RPCS3 + 7-Zip, used only for preparing game files:
#   - extracting the disc ISO           (7z)
#   - installing the update PKG          (rpcs3 --installpkg)
#   - decrypting SELF/SPRX into ELF/PRX  (rpcs3 --decrypt)
# RPCS3 carries the decryption keys itself; nothing key-related lives in this repo.
#
# Build:  docker build -t hdfury/rpcs3-cli tools/rpcs3-cli
# Usage:  see tools/prepare-game.sh
FROM debian:trixie-slim

ARG RPCS3_URL=https://github.com/RPCS3/rpcs3-binaries-linux/releases/download/build-6ecaa5607ad51159291a82ba78d54fae2fcb8f35/rpcs3-v0.0.43-20664-6ecaa560_linux64.AppImage
ARG RPCS3_SHA256=0db97e2f6f9ce98fc24e3bd49415f0b66b5400936ec87f38da59ea829fbae6b3

RUN apt-get update && apt-get install -y --no-install-recommends \
        ca-certificates curl 7zip file \
        libgl1 libegl1 libopengl0 libglx0 libx11-6 libxext6 libxrender1 libxi6 libxrandr2 \
        libxkbcommon0 libxkbcommon-x11-0 libfontconfig1 libfreetype6 libglib2.0-0t64 libdbus-1-3 \
        libasound2t64 libpulse0 libgpg-error0 libvulkan1 libsm6 libice6 libxcb1 libxcb-cursor0 \
        xvfb xauth \
    && rm -rf /var/lib/apt/lists/*

WORKDIR /opt
RUN curl -fsSL -o rpcs3.AppImage "$RPCS3_URL" \
 && echo "$RPCS3_SHA256  rpcs3.AppImage" | sha256sum -c - \
 && chmod +x rpcs3.AppImage \
 && ./rpcs3.AppImage --appimage-extract >/dev/null \
 && mv squashfs-root rpcs3 && rm rpcs3.AppImage

# The AppImage ships no Qt "offscreen" plugin, so run under a virtual X server.
ENV LANG=C.UTF-8 \
    XDG_CONFIG_HOME=/rpcs3-config \
    HOME=/rpcs3-config
ENTRYPOINT ["xvfb-run", "-a", "/opt/rpcs3/AppRun"]
