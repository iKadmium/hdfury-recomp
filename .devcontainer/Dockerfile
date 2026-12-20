# hdfury-recomp dev container
#
# One toolchain for every host-side job: running the ps3recomp lifting tools,
# building for Linux x64 natively, and cross-compiling for Windows x64 with
# clang-cl + lld-link against the MSVC CRT / Windows SDK fetched by xwin.
# Vulkan is tested headlessly on lavapipe (Mesa's software Vulkan driver).
#
# Three stages share it:
#   toolchain  everything the builds need
#   runner     + a self-hosted GitHub Actions runner that builds the release
#              packages (tools/runner/README.md): docker build --target runner
#   dev        + the dev user: tools/dev.sh, the devcontainer and CI. The
#              last stage, so it is what a plain docker build makes.
FROM debian:trixie AS toolchain

ARG LLVM_VER=19

RUN apt-get update && apt-get install -y --no-install-recommends \
        ca-certificates curl git git-lfs less file xz-utils unzip sudo \
        build-essential ninja-build cmake ccache pkg-config \
        clang-${LLVM_VER} clang-tools-${LLVM_VER} clangd-${LLVM_VER} lld-${LLVM_VER} llvm-${LLVM_VER} \
        python3 python3-venv python3-pip \
        libvulkan-dev vulkan-tools vulkan-validationlayers mesa-vulkan-drivers \
        glslang-tools glslang-dev spirv-tools \
        libsdl2-dev libsdl3-dev \
        libx11-dev libxext-dev libxrandr-dev libwayland-dev libxkbcommon-dev \
        gdb time \
        libc6-dev-arm64-cross libstdc++-14-dev-arm64-cross \
    && rm -rf /var/lib/apt/lists/*

# Unversioned LLVM tool names (clang, clang-cl, lld-link, llvm-lib, llvm-rc, llvm-mt ...).
ENV PATH=/usr/lib/llvm-${LLVM_VER}/bin:$PATH

# The parts whose licences do not let us redistribute them -- the MSVC CRT
# and Windows SDK (xwin), the Android SDK/NDK, and what is built against
# them -- are installed by tools/toolchain/install-licensed.sh under
# /opt/licensed/current, on the machine that uses them: the dev stage runs it
# while it is built, the release runner (a published image) at start. These
# links give them their usual paths. glslang is pinned to the version
# Debian's glslang-dev reports (15.2.0), so every platform translates shaders
# identically.
ARG GLSLANG_VER=15.2.0
COPY cmake/toolchains/windows-x64-clang-cl.cmake /opt/toolchains/windows-x64-clang-cl.cmake
COPY --chmod=755 tools/toolchain/install-licensed.sh /usr/local/bin/hdfury-install-licensed
RUN mkdir -p /opt/licensed \
 && for d in xwin win64 android-sdk android-arm64; do ln -s /opt/licensed/current/$d /opt/$d; done

# Python environment for the ps3recomp tools.
COPY .devcontainer/requirements.txt /tmp/requirements.txt
RUN python3 -m venv /opt/venv && /opt/venv/bin/pip install --no-cache-dir -r /tmp/requirements.txt
ENV PATH=/opt/venv/bin:$PATH \
    XWIN_DIR=/opt/xwin \
    CCACHE_DIR=/ccache

# Linux ARM64 cross-compiling (cmake/toolchains/linux-arm64-clang.cmake): SDL2
# from Debian's arm64 multiarch packages, and glslang cross-built at the same
# version as the other platforms into /opt/arm64. A layer of its own, after
# the Windows ones, so adding it doesn't rebuild them.
COPY cmake/toolchains/linux-arm64-clang.cmake /opt/toolchains/linux-arm64-clang.cmake
RUN dpkg --add-architecture arm64 && apt-get update \
 && apt-get install -y --no-install-recommends libsdl2-dev:arm64 \
 && rm -rf /var/lib/apt/lists/* \
 && git clone -q --depth 1 --branch ${GLSLANG_VER} https://github.com/KhronosGroup/glslang.git /tmp/glslang \
 && cmake -S /tmp/glslang -B /tmp/glslang/build -G Ninja \
        -DCMAKE_TOOLCHAIN_FILE=/opt/toolchains/linux-arm64-clang.cmake \
        -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX=/opt/arm64 \
        -DENABLE_OPT=OFF -DGLSLANG_TESTS=OFF -DGLSLANG_ENABLE_INSTALL=ON \
        -DENABLE_GLSLANG_BINARIES=OFF -DBUILD_SHARED_LIBS=OFF \
 && cmake --build /tmp/glslang/build \
 && cmake --install /tmp/glslang/build \
 && rm -rf /tmp/glslang

# AppImage packaging (tools/make-appimage.sh): mksquashfs, and the AppImage
# type 2 runtime for each Linux target, pinned to a dated release by checksum.
ARG APPIMAGE_RUNTIME_VER=20251108
ARG APPIMAGE_RUNTIME_X86_64_SHA256=2fca8b443c92510f1483a883f60061ad09b46b978b2631c807cd873a47ec260d
ARG APPIMAGE_RUNTIME_AARCH64_SHA256=00cbdfcf917cc6c0ff6d3347d59e0ca1f7f45a6df1a428a0d6d8a78664d87444
RUN apt-get update && apt-get install -y --no-install-recommends squashfs-tools \
 && rm -rf /var/lib/apt/lists/* \
 && mkdir -p /opt/appimage \
 && curl -fsSL -o /opt/appimage/runtime-x86_64 \
        https://github.com/AppImage/type2-runtime/releases/download/${APPIMAGE_RUNTIME_VER}/runtime-x86_64 \
 && curl -fsSL -o /opt/appimage/runtime-aarch64 \
        https://github.com/AppImage/type2-runtime/releases/download/${APPIMAGE_RUNTIME_VER}/runtime-aarch64 \
 && echo "${APPIMAGE_RUNTIME_X86_64_SHA256}  /opt/appimage/runtime-x86_64" | sha256sum -c - \
 && echo "${APPIMAGE_RUNTIME_AARCH64_SHA256}  /opt/appimage/runtime-aarch64" | sha256sum -c -

# Android (cmake/toolchains/android-arm64.cmake, the android-arm64 presets):
# the SDK, build tools and NDK are installed by install-licensed.sh (above),
# under /opt/android-sdk, with the NDK at ndk/current; the image has the JDK
# for javac and d8. The APK is put together by CMake (android/CMakeLists.txt),
# no Gradle.
ENV ANDROID_HOME=/opt/android-sdk \
    ANDROID_NDK_HOME=/opt/android-sdk/ndk/current
RUN apt-get update && apt-get install -y --no-install-recommends openjdk-21-jdk-headless zip \
 && rm -rf /var/lib/apt/lists/*

# SPIRV-Tools (the game's SPIR-V optimiser, PS3RECOMP_SPIRV_OPT) for Linux
# ARM64 here; for Windows and Android in install-licensed.sh (keep the pins
# in step); Linux x64 uses Debian's (spirv-tools, the same release).
# glslang's unoptimised HLSL output keeps every register file as a local
# array written a component at a time: spirv-opt's performance passes make
# that plain values -- smaller SPIR-V, shorter driver compiles, and on
# Qualcomm's driver the difference between a shader and a crash in its
# compiler. 2025.1 (Debian's release), with the SPIRV-Headers it pins.
ARG SPIRV_TOOLS_VER=v2025.1
ARG SPIRV_HEADERS_VER=vulkan-sdk-1.4.309.0
RUN git clone -q --depth 1 --branch ${SPIRV_HEADERS_VER} https://github.com/KhronosGroup/SPIRV-Headers.git /tmp/spirv-headers  && git clone -q --depth 1 --branch ${SPIRV_TOOLS_VER} https://github.com/KhronosGroup/SPIRV-Tools.git /tmp/spirv-tools  && build_spirv_tools() {         prefix=$1; shift;         cmake -S /tmp/spirv-headers -B /tmp/spirv-headers/build-$$ -G Ninja -DCMAKE_INSTALL_PREFIX=$prefix      && cmake --install /tmp/spirv-headers/build-$$ && rm -rf /tmp/spirv-headers/build-$$      && cmake -S /tmp/spirv-tools -B /tmp/spirv-tools/build -G Ninja "$@"             -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX=$prefix             -DSPIRV-Headers_SOURCE_DIR=/tmp/spirv-headers             -DSPIRV_SKIP_TESTS=ON -DSPIRV_SKIP_EXECUTABLES=ON -DSPIRV_WERROR=OFF -DBUILD_SHARED_LIBS=OFF      && cmake --build /tmp/spirv-tools/build && cmake --install /tmp/spirv-tools/build      && rm -rf /tmp/spirv-tools/build; }  && build_spirv_tools /opt/arm64         -DCMAKE_TOOLCHAIN_FILE=/opt/toolchains/linux-arm64-clang.cmake  && rm -rf /tmp/spirv-headers /tmp/spirv-tools

# Inside this image: tools/dev.sh runs its command here instead of starting
# another container (the runner builds this way; no Docker inside).
ENV HDFURY_IN_CONTAINER=1

# ---------------------------------------------------------------------------
# The release runner: a self-hosted GitHub Actions runner on the toolchain.
# Its job (.github/workflows/release.yml) runs tools/build-release.sh here.
# Ephemeral and non-root, with no Docker socket; tools/runner/entrypoint.sh
# registers it for one job at a time. The runner updates itself when GitHub
# requires a newer one; this is only the version it starts from. This image
# is published (ghcr.io), so it holds nothing we may not redistribute: the
# entrypoint installs the licensed parts into a volume at start.
FROM toolchain AS runner
ARG RUNNER_VER=2.339.1
ARG RUNNER_SHA256=54f810059f43463d2caf9d57fec2fc04fab8f57fd207c6d77be57ff7f07ba11f
RUN apt-get update && apt-get install -y --no-install-recommends gh jq \
 && rm -rf /var/lib/apt/lists/* \
 && useradd -m -u 1000 -s /bin/bash runner \
 && mkdir -p /opt/actions-runner /work /ccache \
 && curl -fsSL -o /tmp/runner.tgz \
        https://github.com/actions/runner/releases/download/v${RUNNER_VER}/actions-runner-linux-x64-${RUNNER_VER}.tar.gz \
 && echo "${RUNNER_SHA256}  /tmp/runner.tgz" | sha256sum -c - \
 && tar -xzf /tmp/runner.tgz -C /opt/actions-runner \
 && rm /tmp/runner.tgz \
 && /opt/actions-runner/bin/installdependencies.sh \
 && rm -rf /var/lib/apt/lists/* \
 && chown -R runner:runner /opt/actions-runner /work /ccache
COPY --chmod=755 tools/runner/entrypoint.sh /usr/local/bin/runner-entrypoint
# Starts as root to read the registration secret, then runs as runner
# (the entrypoint drops to it before anything else).
WORKDIR /opt/actions-runner
ENTRYPOINT ["/usr/local/bin/runner-entrypoint"]

# ---------------------------------------------------------------------------
# Development: the toolchain with the licensed parts (built here, on this
# machine; this image is never published) and a non-root user matching the
# usual host UID.
FROM toolchain AS dev
RUN hdfury-install-licensed
RUN useradd -m -u 1000 -s /bin/bash dev && echo "dev ALL=(ALL) NOPASSWD:ALL" > /etc/sudoers.d/dev \
 && mkdir -p /ccache && chown dev:dev /ccache
USER dev
