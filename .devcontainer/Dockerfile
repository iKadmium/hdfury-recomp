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
ARG XWIN_VER=0.10.0
ARG XWIN_SHA256=d870eb4b2f390878af6da1ccd3cf321d22fcb72720984853b4be732ae597fc88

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

# MSVC CRT + Windows SDK for cross-compiling. Downloading these requires accepting
# Microsoft's license terms (https://go.microsoft.com/fwlink/?LinkId=2086102);
# the project owner accepted them for this container on 2026-11-29.
RUN curl -fsSL -o /tmp/xwin.tgz \
        https://github.com/Jake-Shadle/xwin/releases/download/${XWIN_VER}/xwin-${XWIN_VER}-x86_64-unknown-linux-musl.tar.gz \
 && echo "${XWIN_SHA256}  /tmp/xwin.tgz" | sha256sum -c - \
 && tar -xzf /tmp/xwin.tgz -C /tmp \
 && mv /tmp/xwin-${XWIN_VER}-x86_64-unknown-linux-musl/xwin /usr/local/bin/xwin \
 && rm -rf /tmp/xwin* \
 && xwin --accept-license --arch x86_64 --cache-dir /tmp/xwin-cache splat --include-debug-libs --output /opt/xwin \
 && rm -rf /tmp/xwin-cache

# Windows-target libraries the Linux packages can't provide, cross-built with
# the project's own toolchain file and installed under /opt/win64.
#   glslang: HLSL -> SPIR-V for the Vulkan backend's guest shaders. Pinned to
#   the version Debian's glslang-dev reports (15.2.0), so both platforms
#   translate identically.
ARG GLSLANG_VER=15.2.0
COPY cmake/toolchains/windows-x64-clang-cl.cmake /opt/toolchains/windows-x64-clang-cl.cmake
RUN git clone -q --depth 1 --branch ${GLSLANG_VER} https://github.com/KhronosGroup/glslang.git /tmp/glslang \
 && cmake -S /tmp/glslang -B /tmp/glslang/build -G Ninja \
        -DCMAKE_TOOLCHAIN_FILE=/opt/toolchains/windows-x64-clang-cl.cmake -DXWIN_DIR=/opt/xwin \
        -DCMAKE_BUILD_TYPE=Release -DCMAKE_MSVC_RUNTIME_LIBRARY=MultiThreadedDLL \
        -DCMAKE_INSTALL_PREFIX=/opt/win64 \
        -DENABLE_OPT=OFF -DGLSLANG_TESTS=OFF -DGLSLANG_ENABLE_INSTALL=ON \
        -DENABLE_GLSLANG_BINARIES=ON -DBUILD_SHARED_LIBS=OFF \
 && cmake --build /tmp/glslang/build \
 && cmake --install /tmp/glslang/build \
 && rm -rf /tmp/glslang \
 && cp -r /usr/include/vulkan /usr/include/vk_video /opt/win64/include/
#   Vulkan headers: copied on their own, so Windows builds never see /usr/include.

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
# the SDK command-line tools, one platform, build tools (aapt2, d8, zipalign,
# apksigner) and the NDK, under /opt/android-sdk; a JDK for javac and d8.
# The APK is put together by CMake (android/CMakeLists.txt), no Gradle.
# Installing the SDK packages accepts the Android SDK licence
# (https://developer.android.com/studio/terms) for this container.
# glslang is cross-built for Android, at the same version as elsewhere.
ARG ANDROID_CMDLINE_TOOLS=17093898
ARG ANDROID_CMDLINE_TOOLS_SHA256=c71a5ad028f8cd0ed744b0876beb0007f93d082a7ba3e215685bb2b6420da9d3
ARG ANDROID_PLATFORM=android-36
ARG ANDROID_BUILD_TOOLS=36.1.0
ARG ANDROID_NDK=29.0.14206865
ENV ANDROID_HOME=/opt/android-sdk \
    ANDROID_NDK_HOME=/opt/android-sdk/ndk/${ANDROID_NDK}
RUN apt-get update && apt-get install -y --no-install-recommends openjdk-21-jdk-headless zip \
 && rm -rf /var/lib/apt/lists/* \
 && curl -fsSL -o /tmp/cmdline-tools.zip \
        https://dl.google.com/android/repository/commandlinetools-linux-${ANDROID_CMDLINE_TOOLS}_latest.zip \
 && echo "${ANDROID_CMDLINE_TOOLS_SHA256}  /tmp/cmdline-tools.zip" | sha256sum -c - \
 && mkdir -p ${ANDROID_HOME}/cmdline-tools \
 && unzip -q /tmp/cmdline-tools.zip -d ${ANDROID_HOME}/cmdline-tools \
 && mv ${ANDROID_HOME}/cmdline-tools/cmdline-tools ${ANDROID_HOME}/cmdline-tools/latest \
 && rm /tmp/cmdline-tools.zip \
 && yes | ${ANDROID_HOME}/cmdline-tools/latest/bin/sdkmanager --licenses >/dev/null \
 && ${ANDROID_HOME}/cmdline-tools/latest/bin/sdkmanager --install \
        "platforms;${ANDROID_PLATFORM}" "build-tools;${ANDROID_BUILD_TOOLS}" "ndk;${ANDROID_NDK}" >/dev/null \
 && chmod -R a+rX ${ANDROID_HOME} \
 && git clone -q --depth 1 --branch ${GLSLANG_VER} https://github.com/KhronosGroup/glslang.git /tmp/glslang \
 && cmake -S /tmp/glslang -B /tmp/glslang/build -G Ninja \
        -DCMAKE_TOOLCHAIN_FILE=${ANDROID_NDK_HOME}/build/cmake/android.toolchain.cmake \
        -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=31 \
        -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX=/opt/android-arm64 \
        -DENABLE_OPT=OFF -DGLSLANG_TESTS=OFF -DGLSLANG_ENABLE_INSTALL=ON \
        -DENABLE_GLSLANG_BINARIES=OFF -DBUILD_SHARED_LIBS=OFF \
 && cmake --build /tmp/glslang/build \
 && cmake --install /tmp/glslang/build \
 && rm -rf /tmp/glslang

# SPIRV-Tools (the game's SPIR-V optimiser, PS3RECOMP_SPIRV_OPT) for each
# cross target; Linux x64 uses Debian's (spirv-tools, the same release).
# glslang's unoptimised HLSL output keeps every register file as a local
# array written a component at a time: spirv-opt's performance passes make
# that plain values -- smaller SPIR-V, shorter driver compiles, and on
# Qualcomm's driver the difference between a shader and a crash in its
# compiler. 2025.1 (Debian's release), with the SPIRV-Headers it pins.
ARG SPIRV_TOOLS_VER=v2025.1
ARG SPIRV_HEADERS_VER=vulkan-sdk-1.4.309.0
RUN git clone -q --depth 1 --branch ${SPIRV_HEADERS_VER} https://github.com/KhronosGroup/SPIRV-Headers.git /tmp/spirv-headers  && git clone -q --depth 1 --branch ${SPIRV_TOOLS_VER} https://github.com/KhronosGroup/SPIRV-Tools.git /tmp/spirv-tools  && build_spirv_tools() {         prefix=$1; shift;         cmake -S /tmp/spirv-headers -B /tmp/spirv-headers/build-$$ -G Ninja -DCMAKE_INSTALL_PREFIX=$prefix      && cmake --install /tmp/spirv-headers/build-$$ && rm -rf /tmp/spirv-headers/build-$$      && cmake -S /tmp/spirv-tools -B /tmp/spirv-tools/build -G Ninja "$@"             -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX=$prefix             -DSPIRV-Headers_SOURCE_DIR=/tmp/spirv-headers             -DSPIRV_SKIP_TESTS=ON -DSPIRV_SKIP_EXECUTABLES=ON -DSPIRV_WERROR=OFF -DBUILD_SHARED_LIBS=OFF      && cmake --build /tmp/spirv-tools/build && cmake --install /tmp/spirv-tools/build      && rm -rf /tmp/spirv-tools/build; }  && build_spirv_tools /opt/android-arm64         -DCMAKE_TOOLCHAIN_FILE=${ANDROID_NDK_HOME}/build/cmake/android.toolchain.cmake         -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=31 -DANDROID_STL=c++_static  && build_spirv_tools /opt/win64         -DCMAKE_TOOLCHAIN_FILE=/opt/toolchains/windows-x64-clang-cl.cmake -DXWIN_DIR=/opt/xwin         -DCMAKE_MSVC_RUNTIME_LIBRARY=MultiThreadedDLL  && build_spirv_tools /opt/arm64         -DCMAKE_TOOLCHAIN_FILE=/opt/toolchains/linux-arm64-clang.cmake  && rm -rf /tmp/spirv-headers /tmp/spirv-tools

# Inside this image: tools/dev.sh runs its command here instead of starting
# another container (the runner builds this way; no Docker inside).
ENV HDFURY_IN_CONTAINER=1

# ---------------------------------------------------------------------------
# The release runner: a self-hosted GitHub Actions runner on the toolchain.
# Its job (.github/workflows/release.yml) runs tools/build-release.sh here.
# Ephemeral and non-root, with no Docker socket; tools/runner/entrypoint.sh
# registers it for one job at a time. The runner updates itself when GitHub
# requires a newer one; this is only the version it starts from.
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
# Development: the toolchain with a non-root user matching the usual host UID.
FROM toolchain AS dev
RUN useradd -m -u 1000 -s /bin/bash dev && echo "dev ALL=(ALL) NOPASSWD:ALL" > /etc/sudoers.d/dev \
 && mkdir -p /ccache && chown dev:dev /ccache
USER dev
