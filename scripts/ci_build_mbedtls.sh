#!/bin/sh
# Build and install a static Mbed TLS 4.x (PSA) for CI jobs whose distro only ships 3.6.
# Usage: ci_build_mbedtls.sh <install-prefix>
# The tarball is pinned by SHA-256, so a changed or tampered download fails the job.
set -eu

PREFIX="${1:?usage: $0 <install-prefix>}"
VERSION="4.1.2"
SHA256="392215e5e4846df04e2f4c4516079303bd73edde837d8f3e68fb4d4d7ddf0126"
URL="https://github.com/Mbed-TLS/mbedtls/releases/download/mbedtls-${VERSION}/mbedtls-${VERSION}.tar.bz2"

WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT INT TERM

curl -fsSL --retry 3 -o "$WORK/mbedtls.tar.bz2" "$URL"
echo "${SHA256}  $WORK/mbedtls.tar.bz2" | sha256sum -c -
tar -xjf "$WORK/mbedtls.tar.bz2" -C "$WORK"

cmake -S "$WORK/mbedtls-${VERSION}" -B "$WORK/build" \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_INSTALL_PREFIX="$PREFIX" \
    -DCMAKE_INSTALL_LIBDIR=lib \
    -DUSE_SHARED_MBEDTLS_LIBRARY=Off \
    -DUSE_STATIC_MBEDTLS_LIBRARY=On \
    -DENABLE_TESTING=Off \
    -DENABLE_PROGRAMS=Off
cmake --build "$WORK/build" -j "$(nproc)"
cmake --install "$WORK/build"
