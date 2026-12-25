#!/bin/sh
# Fetches a small aarch64 cross compiler and qemu-user so the arm64 JIT can be
# built and exercised on a non-arm64 Linux host (for example the Freecode
# Linux sandbox). It is only used by Tests/JitHost/run.sh; the iOS app and its
# Xcode tests do not need any of this.
#
# Usage: fetch-toolchain.sh <dir>     (Debian/Ubuntu x86_64 host, network on)
set -eu
D="${1:?toolchain dir}"
mkdir -p "$D/x" "$D/lib"
cd "$D"

get() { curl -fsSL -m 60 -o "$2" "$1"; }

# bookworm (glibc 2.36) cross toolchain packages
POOL=https://deb.debian.org/debian/pool/main
get $POOL/g/gcc-12-cross/gcc-12-aarch64-linux-gnu_12.2.0-14cross1_amd64.deb gcc.deb
get $POOL/g/gcc-12-cross/cpp-12-aarch64-linux-gnu_12.2.0-14cross1_amd64.deb cpp.deb
get $POOL/g/gcc-12-cross/gcc-12-aarch64-linux-gnu-base_12.2.0-14cross1_amd64.deb base.deb
get $POOL/b/binutils/binutils-aarch64-linux-gnu_2.40-2_amd64.deb binutils.deb
get $POOL/b/binutils/libbinutils_2.40-2_amd64.deb libbinutils.deb
get $POOL/b/binutils/binutils-common_2.40-2_amd64.deb binutils-common.deb

for d in gcc.deb cpp.deb base.deb binutils.deb libbinutils.deb binutils-common.deb; do dpkg-deb -x "$d" x; done

# host-side shared libraries cc1 needs that bookworm images may lack
get $POOL/i/isl/libisl23_0.25-1.1_amd64.deb isl.deb || true
get $POOL/m/mpfr4/libmpfr6_4.2.0-1_amd64.deb mpfr.deb || true
get $POOL/m/mpclib3/libmpc3_1.3.1-1_amd64.deb mpc.deb || true
get $POOL/j/jansson/libjansson4_2.14-2_amd64.deb jansson.deb || true
for d in isl.deb mpfr.deb mpc.deb jansson.deb; do [ -f "$d" ] && dpkg-deb -x "$d" lib || true; done

# qemu-aarch64-static (one binary out of the multi-arch package)
get $POOL/q/qemu/qemu-user-static_7.2+dfsg-7+deb12u18+b3_amd64.deb qemu.deb
dpkg-deb --fsys-tarfile qemu.deb | tar -xO ./usr/bin/qemu-aarch64-static > qemu-aarch64-static
chmod +x qemu-aarch64-static

echo "toolchain ready in $D"
