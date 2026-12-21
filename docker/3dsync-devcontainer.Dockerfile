# The mbedTLS and libcurl this image builds (mbedtls-builder, curl-builder)
# in place of devkitPro's 2.28.8 and 8.4.0.
ARG MBEDTLS_VERSION=3.6.8
ARG CURL_VERSION=8.24.0

# devkitPro's image already carries 3ds-dev and the portlibs 3DSync needs
# (3ds-zlib, and 3ds-curl and 3ds-mbedtls, which the builders replace), so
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

# Pinned to commits, like libsmb2: bannertool and makerom write the banner and
# the CIA, so a new upstream commit must not change the release by itself.
ARG BANNERTOOL_REF=734d33be79fd3f8c29c6296158f06ac7c5ca9dcb
ARG PROJECT_CTR_REF=d52c2b0e788c2d085763d7c5dcc4b2edd9ffb7d8

RUN git clone https://github.com/carstene1ns/3ds-bannertool.git /tmp/bannertool \
    && git -C /tmp/bannertool checkout "${BANNERTOOL_REF}" \
    && cmake -DCMAKE_BUILD_TYPE=Release -B /tmp/bannertool/build /tmp/bannertool \
    && cmake --build /tmp/bannertool/build -j$(nproc) \
    && install -m755 /tmp/bannertool/build/bannertool /usr/local/bin/bannertool

RUN git clone https://github.com/3DSGuy/Project_CTR.git /tmp/Project_CTR \
    && git -C /tmp/Project_CTR checkout "${PROJECT_CTR_REF}" \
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

# mbedTLS 3.6 LTS, which libcurl uses for TLS, replacing devkitPro's
# 3ds-mbedtls 2.28.8 (end of life; 2.28.10 fixed CVE-2025-27810 but was the
# last 2.28 release).  3.6 brings TLS 1.3 and drops TLS 1.0/1.1.  Built with
# devkitPro's 3DS config: the hardware entropy source, no platform entropy,
# no timing or self-test.  TLS 1.3 resumption only with a fresh (EC)DHE
# exchange, never plain PSK, so a leaked server ticket key cannot open
# recorded sessions.  docker/mbedtls-3.6-3ds.patch adds that source
# (sslcGenerateRandomData()), failing the seeding when it fails, which
# devkitPro's did not.  MBEDTLS_NET_C is off: libcurl does not use it with
# 3.2 or later, and its socket code is what devkitPro had to patch.  The
# release tarball is pinned by SHA-256 (Mbed-TLS's published sum).
FROM docker.io/devkitpro/devkitarm:latest@sha256:116afba8df8453961de2936ffab20dd441edf4d682856c1ec8b0e53d7ed0bbf5 AS mbedtls-builder

ARG MBEDTLS_VERSION
ARG MBEDTLS_SHA256=bc54b818e87f49c0b3281dd85d24adaede0e63b4e822e3fbd49c005a38b9595b

RUN apt-get update && apt-get install -y --no-install-recommends \
    cmake \
    build-essential \
    bzip2 \
    curl \
    ca-certificates \
    patch \
    python3 \
    && rm -rf /var/lib/apt/lists/*

COPY docker/mbedtls-3.6-3ds.patch /tmp/mbedtls-3ds.patch

# 3DS.cmake puts portlibs/3ds/include before the source tree: devkitPro's
# 2.28.8 headers would be compiled instead of these.
RUN rm -rf /opt/devkitpro/portlibs/3ds/include/mbedtls /opt/devkitpro/portlibs/3ds/include/psa \
        /opt/devkitpro/portlibs/3ds/lib/libmbed*.a \
    && cd /tmp \
    && curl -fsSL -o mbedtls.tar.bz2 "https://github.com/Mbed-TLS/mbedtls/releases/download/mbedtls-${MBEDTLS_VERSION}/mbedtls-${MBEDTLS_VERSION}.tar.bz2" \
    && echo "${MBEDTLS_SHA256}  mbedtls.tar.bz2" | sha256sum -c - \
    && tar xjf mbedtls.tar.bz2 \
    && cd "mbedtls-${MBEDTLS_VERSION}" \
    && patch -Np1 -i /tmp/mbedtls-3ds.patch \
    && python3 scripts/config.py set MBEDTLS_ENTROPY_HARDWARE_ALT \
    && python3 scripts/config.py set MBEDTLS_NO_PLATFORM_ENTROPY \
    && python3 scripts/config.py unset MBEDTLS_NET_C \
    && python3 scripts/config.py unset MBEDTLS_TIMING_C \
    && python3 scripts/config.py unset MBEDTLS_SELF_TEST \
    && python3 scripts/config.py unset MBEDTLS_SSL_TLS1_3_KEY_EXCHANGE_MODE_PSK_ENABLED \
    && . /opt/devkitpro/3dsvars.sh \
    && cmake -S . -B build \
        -DCMAKE_TOOLCHAIN_FILE=/opt/devkitpro/cmake/3DS.cmake \
        -DCMAKE_C_FLAGS="$CFLAGS $CPPFLAGS" \
        -DCMAKE_INSTALL_PREFIX=/opt/devkitpro/portlibs/3ds \
        -DENABLE_TESTING=OFF \
        -DENABLE_PROGRAMS=OFF \
    && cmake --build build -j$(nproc) \
    && DESTDIR=/staging cmake --install build \
    && install -Dm644 LICENSE /staging/opt/licenses/mbedtls-LICENSE \
    && rm -rf /tmp/mbedtls*

# libcurl, replacing devkitPro's 3ds-curl 8.4.0, built against the mbedTLS
# above the way devkitPro's PKGBUILD builds 8.4.0: its configure options and
# its patch, ported (docker/curl-3ds.patch: no TCP keepalive, no SO_ERROR
# check, socu's 8-byte ai_addrlen; no FD_CLOEXEC, which socu refuses, on
# connected and accepted sockets; and a failed TLS init that stays failed).  Current libcurl sends a TLS
# close_notify itself, which 8.4 never did.  The tarball is pinned by
# SHA-256, taken from the release whose GPG signature (Daniel Stenberg,
# 27EDEAF22F3ABCEB50DB9A125CC908FDB71E12C2) was checked.
FROM docker.io/devkitpro/devkitarm:latest@sha256:116afba8df8453961de2936ffab20dd441edf4d682856c1ec8b0e53d7ed0bbf5 AS curl-builder

ARG CURL_VERSION
ARG CURL_SHA256=fc2186817a3966cc99567da5d7284bcd5ed0538d654a634f666ebeeeebe4b174

RUN apt-get update && apt-get install -y --no-install-recommends \
    build-essential \
    xz-utils \
    curl \
    ca-certificates \
    patch \
    pkg-config \
    && rm -rf /var/lib/apt/lists/*

COPY docker/curl-3ds.patch /tmp/curl-3ds.patch
RUN rm -rf /opt/devkitpro/portlibs/3ds/include/mbedtls /opt/devkitpro/portlibs/3ds/include/psa \
        /opt/devkitpro/portlibs/3ds/lib/libmbed*.a \
        /opt/devkitpro/portlibs/3ds/include/curl /opt/devkitpro/portlibs/3ds/lib/libcurl.*
COPY --from=mbedtls-builder /staging/opt/devkitpro/portlibs/3ds/ /opt/devkitpro/portlibs/3ds/

RUN cd /tmp \
    && curl -fsSL -o curl.tar.xz "https://curl.se/download/curl-${CURL_VERSION}.tar.xz" \
    && echo "${CURL_SHA256}  curl.tar.xz" | sha256sum -c - \
    && tar xJf curl.tar.xz \
    && cd "curl-${CURL_VERSION}" \
    && patch -Np1 -i /tmp/curl-3ds.patch \
    && . /opt/devkitpro/3dsvars.sh \
    && ./configure CFLAGS="${CFLAGS}" CPPFLAGS="${CPPFLAGS}" \
        LDFLAGS="${LDFLAGS} -specs=3dsx.specs" \
        LIBS="-lmbedtls -lmbedx509 -lmbedcrypto -lctru" \
        --prefix=/opt/devkitpro/portlibs/3ds \
        --host=arm-none-eabi \
        --disable-shared \
        --enable-static \
        --disable-ipv6 \
        --disable-unix-sockets \
        --disable-threaded-resolver \
        --disable-manual \
        --disable-docs \
        --disable-socketpair \
        --with-mbedtls=/opt/devkitpro/portlibs/3ds \
        --with-zlib=/opt/devkitpro/portlibs/3ds \
        --without-libpsl \
        --without-brotli \
        --without-zstd \
        --without-libidn2 \
        --without-nghttp2 \
        --with-ca-bundle=sdmc:/config/ssl/cacert.pem \
    && make -C lib -j$(nproc) \
    && make DESTDIR=/staging -C lib install \
    && make DESTDIR=/staging -C include install \
    && make DESTDIR=/staging install-binSCRIPTS install-pkgconfigDATA \
    && install -Dm644 COPYING /staging/opt/licenses/curl-COPYING \
    && rm -rf /tmp/curl*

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

# mbedTLS 3.6 and libcurl over devkitPro's 2.28.8 and 8.4.0: headers, the
# libraries, libcurl's curl-config and .pc.  dkp-pacman still lists the old
# versions; the headers say what was built, and this checks it.
RUN rm -rf /opt/devkitpro/portlibs/3ds/include/mbedtls /opt/devkitpro/portlibs/3ds/include/psa \
        /opt/devkitpro/portlibs/3ds/lib/libmbed*.a \
        /opt/devkitpro/portlibs/3ds/include/curl /opt/devkitpro/portlibs/3ds/lib/libcurl.*
COPY --from=mbedtls-builder /staging/opt/devkitpro/portlibs/3ds/ /opt/devkitpro/portlibs/3ds/
COPY --from=mbedtls-builder /staging/opt/licenses/mbedtls-LICENSE /opt/licenses/mbedtls-LICENSE
COPY --from=curl-builder /staging/opt/devkitpro/portlibs/3ds/ /opt/devkitpro/portlibs/3ds/
COPY --from=curl-builder /staging/opt/licenses/curl-COPYING /opt/licenses/curl-COPYING
ARG MBEDTLS_VERSION
ARG CURL_VERSION
RUN grep -qF "\"${MBEDTLS_VERSION}\"" /opt/devkitpro/portlibs/3ds/include/mbedtls/build_info.h \
    && grep -qF "\"${CURL_VERSION}\"" /opt/devkitpro/portlibs/3ds/include/curl/curlver.h

COPY --from=mcp-azahar /usr/local/bin/mcp-azahar /usr/local/bin/mcp-azahar
COPY --from=mcp-azahar /usr/share/doc/mcp-azahar/LICENSE /opt/licenses/mcp-azahar-LICENSE
