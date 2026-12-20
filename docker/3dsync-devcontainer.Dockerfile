# The mbedTLS this image builds (mbedtls-builder) in place of devkitPro's.
ARG MBEDTLS_VERSION=2.28.10

# devkitPro's image already carries 3ds-dev and the portlibs 3DSync needs
# (3ds-curl, 3ds-zlib, and 3ds-mbedtls, which mbedtls-builder replaces), so
# nothing here runs dkp-pacman: its
# package server bans CI infrastructure that installs per build and asks CI
# to use these images (devkitPro/pacman#31), and GitHub's runners got 403.
# Pinned by digest, like libsmb2 and mcp-azahar: a new toolchain comes in
# by changing this digest (all three stages), never by itself.
FROM docker.io/devkitpro/devkitarm:latest@sha256:116afba8df8453961de2936ffab20dd441edf4d682856c1ec8b0e53d7ed0bbf5 AS tools-builder

# Build dependencies used only for bannertool and makerom.
RUN apt-get update && apt-get install -y --no-install-recommends \
    cmake \
    build-essential \
    git \
    && rm -rf /var/lib/apt/lists/*

RUN git clone --depth=1 https://github.com/carstene1ns/3ds-bannertool.git /tmp/bannertool \
    && cmake -DCMAKE_BUILD_TYPE=Release -B /tmp/bannertool/build /tmp/bannertool \
    && cmake --build /tmp/bannertool/build -j$(nproc) \
    && install -m755 /tmp/bannertool/build/bannertool /usr/local/bin/bannertool

RUN git clone --depth=1 https://github.com/3DSGuy/Project_CTR.git /tmp/Project_CTR \
    && make -C /tmp/Project_CTR/makerom deps \
    && make -C /tmp/Project_CTR/makerom -j$(nproc) \
    && install -m755 /tmp/Project_CTR/makerom/bin/makerom /usr/local/bin/makerom

# libsmb2 provides the SMB2/SMB3 client for the [SMB] remote.  devkitPro ships
# no package for it, so it is cross-compiled here and dropped into portlibs.
# Pinned to a commit so an image rebuild cannot silently change the library.
FROM docker.io/devkitpro/devkitarm:latest@sha256:116afba8df8453961de2936ffab20dd441edf4d682856c1ec8b0e53d7ed0bbf5 AS smb2-builder

ARG LIBSMB2_REF=3f265f98ac232cbb1396594f13c1b5552a77945c

RUN apt-get update && apt-get install -y --no-install-recommends \
    cmake \
    build-essential \
    git \
    && rm -rf /var/lib/apt/lists/*

RUN git clone https://github.com/sahlberg/libsmb2.git /tmp/libsmb2 \
    && git -C /tmp/libsmb2 checkout "${LIBSMB2_REF}" \
    && cmake -S /tmp/libsmb2 -B /tmp/libsmb2/build \
        -DCMAKE_TOOLCHAIN_FILE=/opt/devkitpro/cmake/3DS.cmake \
        -DCMAKE_INSTALL_PREFIX=/opt/devkitpro/portlibs/3ds \
        -DBUILD_SHARED_LIBS=OFF \
        -DENABLE_EXAMPLES=OFF \
        -DENABLE_LIBKRB5=OFF \
        -DENABLE_GSSAPI=OFF \
        -DENABLE_LIBDCERPC=OFF \
    && cmake --build /tmp/libsmb2/build -j$(nproc) \
    && cmake --install /tmp/libsmb2/build \
    && install -Dm644 /tmp/libsmb2/COPYING /opt/licenses/libsmb2-COPYING \
    && rm -rf /tmp/libsmb2

# mbedTLS, which libcurl uses for TLS, replacing devkitPro's 3ds-mbedtls
# 2.28.8: 2.28.10 fixes CVE-2025-27810 (a Finished message built from
# uninitialised memory after a failed allocation) and is the last 2.28
# release.  Same 2.28 API and ABI, so the image's libcurl links against it
# unchanged.  Built the way devkitPro's PKGBUILD builds 2.28.8: its patch
# (the 3DS entropy source, two #if guards), its config and 3dsvars.sh's
# flags.  The release tarball and the patch are pinned by SHA-256.  Ours,
# docker/mbedtls-3ds-entropy-check.patch, makes a failing 3DS random source
# fail the seeding: devkitPro's ignores sslcGenerateRandomData()'s result.
FROM docker.io/devkitpro/devkitarm:latest@sha256:116afba8df8453961de2936ffab20dd441edf4d682856c1ec8b0e53d7ed0bbf5 AS mbedtls-builder

ARG MBEDTLS_VERSION
ARG MBEDTLS_SHA256=19e5b81fdac0fe22009b9e2bdcd52d7dcafbf62bc67fc59cf0a76b5b5540d149
ARG MBEDTLS_PATCH_URL=https://raw.githubusercontent.com/devkitPro/pacman-packages/eb53bd49cb75a713e25f0bd6154209255e15d37c/3ds/mbedtls/mbedtls-2.28.8.patch
ARG MBEDTLS_PATCH_SHA256=84892ec63ab68804a582364d8c4bd6c8dfd0d697ed175bddcd5b7339cce35563

RUN apt-get update && apt-get install -y --no-install-recommends \
    cmake \
    build-essential \
    bzip2 \
    curl \
    ca-certificates \
    patch \
    perl \
    && rm -rf /var/lib/apt/lists/*

COPY docker/mbedtls-3ds-entropy-check.patch /tmp/mbedtls-3ds-entropy-check.patch

# 3DS.cmake puts portlibs/3ds/include before the source tree: devkitPro's
# 2.28.8 headers would be compiled instead of these.
RUN rm -rf /opt/devkitpro/portlibs/3ds/include/mbedtls /opt/devkitpro/portlibs/3ds/include/psa \
        /opt/devkitpro/portlibs/3ds/lib/libmbed*.a \
    && cd /tmp \
    && curl -fsSL -o mbedtls.tar.bz2 "https://github.com/Mbed-TLS/mbedtls/releases/download/mbedtls-${MBEDTLS_VERSION}/mbedtls-${MBEDTLS_VERSION}.tar.bz2" \
    && curl -fsSL -o mbedtls-3ds.patch "${MBEDTLS_PATCH_URL}" \
    && echo "${MBEDTLS_SHA256}  mbedtls.tar.bz2" | sha256sum -c - \
    && echo "${MBEDTLS_PATCH_SHA256}  mbedtls-3ds.patch" | sha256sum -c - \
    && tar xjf mbedtls.tar.bz2 \
    && cd "mbedtls-${MBEDTLS_VERSION}" \
    && patch -Np1 -i /tmp/mbedtls-3ds.patch \
    && patch -Np1 -i /tmp/mbedtls-3ds-entropy-check.patch \
    && ./scripts/config.pl set MBEDTLS_ENTROPY_HARDWARE_ALT \
    && ./scripts/config.pl set MBEDTLS_NO_PLATFORM_ENTROPY \
    && ./scripts/config.pl set MBEDTLS_CMAC_C \
    && ./scripts/config.pl unset MBEDTLS_SELF_TEST \
    && ./scripts/config.pl unset MBEDTLS_TIMING_C \
    && . /opt/devkitpro/3dsvars.sh \
    && cmake -S . -B build \
        -DCMAKE_TOOLCHAIN_FILE=/opt/devkitpro/cmake/3DS.cmake \
        -DCMAKE_C_FLAGS="$CFLAGS $CPPFLAGS" \
        -DCMAKE_INSTALL_PREFIX=/opt/devkitpro/portlibs/3ds \
        -DZLIB_ROOT=/opt/devkitpro/portlibs/3ds \
        -DENABLE_ZLIB_SUPPORT=ON \
        -DENABLE_TESTING=OFF \
        -DENABLE_PROGRAMS=OFF \
    && cmake --build build -j$(nproc) \
    && DESTDIR=/staging cmake --install build \
    && install -Dm644 LICENSE /staging/opt/licenses/mbedtls-LICENSE \
    && rm -rf /tmp/mbedtls*

# mcp-azahar drives the Azahar emulator over its RPC port.  Only its CLI is
# taken (a static Go binary): Azahar itself needs a newer glibc than this
# Debian 12 base and runs in its own container (.devcontainer/compose.yaml,
# which pins the same image).  Pinned by digest, like libsmb2 by commit.
# 0.1.1 or later: testinfra/emulator/run.sh needs launch --sdmc.
FROM ghcr.io/michvllni/mcp-azahar:0.1.1@sha256:17f283a0083966f4eef5eb0de016d52f2e5e16b1a1cbc203b56d792d1d3f845a AS mcp-azahar

FROM docker.io/devkitpro/devkitarm:latest@sha256:116afba8df8453961de2936ffab20dd441edf4d682856c1ec8b0e53d7ed0bbf5

# Install runtime utilities used by Codespaces and the Makefile.  smbclient
# reads and writes the devcontainer's SMB test server (testinfra/), to set up
# or check what a sync in Azahar did; curl's SMB is SMB1 only.
RUN apt-get update && apt-get install -y --no-install-recommends \
    git \
    git-lfs \
    gh \
    openssh-client \
    smbclient \
    && git lfs install \
    && rm -rf /var/lib/apt/lists/*

COPY --from=tools-builder /usr/local/bin/bannertool /usr/local/bin/bannertool
COPY --from=tools-builder /usr/local/bin/makerom /usr/local/bin/makerom

# libsmb2 (LGPL-2.1) — headers, static library and its licence text.
COPY --from=smb2-builder /opt/devkitpro/portlibs/3ds/include/smb2 /opt/devkitpro/portlibs/3ds/include/smb2
COPY --from=smb2-builder /opt/devkitpro/portlibs/3ds/lib/libsmb2.a /opt/devkitpro/portlibs/3ds/lib/libsmb2.a
COPY --from=smb2-builder /opt/licenses/libsmb2-COPYING /opt/licenses/libsmb2-COPYING

# mbedTLS 2.28.10 over devkitPro's 2.28.8: headers and the three libraries.
# dkp-pacman still lists 3ds-mbedtls 2.28.8; MBEDTLS_VERSION_STRING in
# mbedtls/version.h is what was built.
RUN rm -rf /opt/devkitpro/portlibs/3ds/include/mbedtls /opt/devkitpro/portlibs/3ds/include/psa \
        /opt/devkitpro/portlibs/3ds/lib/libmbed*.a
COPY --from=mbedtls-builder /staging/opt/devkitpro/portlibs/3ds/ /opt/devkitpro/portlibs/3ds/
COPY --from=mbedtls-builder /staging/opt/licenses/mbedtls-LICENSE /opt/licenses/mbedtls-LICENSE
ARG MBEDTLS_VERSION
RUN grep -qF "\"${MBEDTLS_VERSION}\"" /opt/devkitpro/portlibs/3ds/include/mbedtls/version.h

COPY --from=mcp-azahar /usr/local/bin/mcp-azahar /usr/local/bin/mcp-azahar
COPY --from=mcp-azahar /usr/share/doc/mcp-azahar/LICENSE /opt/licenses/mcp-azahar-LICENSE
