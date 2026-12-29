#!/usr/bin/env bash
# Build mbedTLS 2.28.9 for the native online layer (App/Core/TMNFNet.c).
#
# Legacy TLS 1.0 / 1.1 + RC4 is enabled for the 2008 Nadeo master servers, the
# same configuration as the upstream tmnf-wasm online relay.
#
# Outputs (generated, not committed):
#   NetBuild/include/                       mbedTLS headers
#   NetBuild/iphoneos/libmbedtls.a          arm64 device
#   NetBuild/iphonesimulator/libmbedtls.a   arm64 + x86_64 simulator
#
# Needs: curl, tar, macOS with Xcode (xcrun). Env: MBEDTLS_WORK (work dir).
set -euo pipefail

cd "$(dirname "$0")/.."
ROOT="$(pwd)"
MBEDTLS_URL="https://github.com/Mbed-TLS/mbedtls/archive/refs/tags/v2.28.9.tar.gz"
MBEDTLS_VER="2.28.9"
WORK="${MBEDTLS_WORK:-$ROOT/NetBuild/.work}"
MIN_IOS="16.4"

if [ -f "$ROOT/NetBuild/iphoneos/libmbedtls.a" ] && \
   [ -f "$ROOT/NetBuild/iphonesimulator/libmbedtls.a" ] && \
   [ -f "$ROOT/NetBuild/include/mbedtls/ssl.h" ]; then
  echo "mbedTLS libraries are already built in NetBuild/."
  exit 0
fi

mkdir -p "$WORK"
MBED="$WORK/mbedtls-$MBEDTLS_VER"
if [ ! -f "$MBED/library/ssl_tls.c" ]; then
  echo "Fetching mbedTLS $MBEDTLS_VER..."
  rm -rf "$MBED" "$WORK/mbedtls.tar.gz"
  curl -fsSL "$MBEDTLS_URL" -o "$WORK/mbedtls.tar.gz"
  tar -xzf "$WORK/mbedtls.tar.gz" -C "$WORK"
fi
test -f "$MBED/library/ssl_tls.c"

if ! grep -q "TMNF_NET_TLS1" "$MBED/include/mbedtls/config.h"; then
  cat >> "$MBED/include/mbedtls/config.h" << 'EOF'

/* TMNF_NET_TLS1: legacy TLS 1.0/1.1 + RC4 for 2008 Nadeo master servers */
#ifndef MBEDTLS_SSL_PROTO_TLS1
#define MBEDTLS_SSL_PROTO_TLS1
#endif
#ifndef MBEDTLS_SSL_PROTO_TLS1_1
#define MBEDTLS_SSL_PROTO_TLS1_1
#endif
#ifndef MBEDTLS_SSL_PROTO_TLS1_2
#define MBEDTLS_SSL_PROTO_TLS1_2
#endif
#ifndef MBEDTLS_ARC4_C
#define MBEDTLS_ARC4_C
#endif
#ifndef MBEDTLS_SSL_RENEGOTIATION
#define MBEDTLS_SSL_RENEGOTIATION
#endif
EOF
fi

jobs_count() {
  local n=""
  n="$(sysctl -n hw.ncpu 2>/dev/null || true)"
  if [ -z "$n" ] || ! [ "$n" -gt 0 ] 2>/dev/null; then n="$(nproc 2>/dev/null || true)"; fi
  if [ -z "$n" ] || ! [ "$n" -gt 0 ] 2>/dev/null; then n=2; fi
  echo "$n"
}

compile_objects() {
  local out="$1"; shift
  local cc_cmd=("$@")
  mkdir -p "$out/mbed"
  export MBED_INC="$MBED/include"
  export OUT_DIR="$out"
  export CC_CMD="${cc_cmd[*]}"
  ls "$MBED"/library/*.c | xargs -P "$(jobs_count)" -I{} bash -euo pipefail -c '
    src="$1"
    base="$(basename "${src%.c}")"
    ${CC_CMD} -O2 -I"$MBED_INC" -Wno-unused-function -Wno-deprecated-declarations \
      -c "$src" -o "$OUT_DIR/mbed/$base.o"
  ' _ {}
}

if ! command -v xcrun >/dev/null 2>&1; then
  echo "xcrun not found: the mbedTLS iOS libraries need macOS with Xcode." >&2
  exit 1
fi

DEV="$WORK/ios-iphoneos-arm64"
rm -rf "$DEV" "$ROOT/NetBuild/iphoneos"
mkdir -p "$DEV" "$ROOT/NetBuild/iphoneos"
echo "Building mbedTLS for iphoneos arm64..."
compile_objects "$DEV" xcrun --sdk iphoneos clang -arch arm64 -miphoneos-version-min="$MIN_IOS"
xcrun libtool -static -o "$ROOT/NetBuild/iphoneos/libmbedtls.a" "$DEV"/mbed/*.o

SIM_LIPO_ARGS=()
for ARCH in arm64 x86_64; do
  SIM="$WORK/ios-iphonesimulator-$ARCH"
  rm -rf "$SIM"
  mkdir -p "$SIM"
  echo "Building mbedTLS for iphonesimulator $ARCH..."
  compile_objects "$SIM" xcrun --sdk iphonesimulator clang -arch "$ARCH" -mios-simulator-version-min="$MIN_IOS"
  xcrun libtool -static -o "$SIM/libmbedtls.a" "$SIM"/mbed/*.o
  SIM_LIPO_ARGS+=("$SIM/libmbedtls.a")
done
rm -rf "$ROOT/NetBuild/iphonesimulator"
mkdir -p "$ROOT/NetBuild/iphonesimulator"
xcrun lipo -create "${SIM_LIPO_ARGS[@]}" -output "$ROOT/NetBuild/iphonesimulator/libmbedtls.a"

rm -rf "$ROOT/NetBuild/include"
mkdir -p "$ROOT/NetBuild/include"
cp -R "$MBED/include/mbedtls" "$ROOT/NetBuild/include/"

ls -l "$ROOT/NetBuild/iphoneos/libmbedtls.a" "$ROOT/NetBuild/iphonesimulator/libmbedtls.a"
echo "mbedTLS libraries are ready."
