#!/bin/sh
# Builds the freestanding arm64 JIT tests with an aarch64 cross compiler and
# runs them under qemu-user. Dev-only helper; the app and Xcode tests need none
# of this. Usage: Tests/JitHost/run.sh [toolchain-dir]
set -eu
D="${1:-/tmp/tc}"
if [ ! -x "$D/qemu-aarch64-static" ] || [ ! -x "$D/x/usr/bin/aarch64-linux-gnu-gcc-12" ]; then
    sh "$(dirname "$0")/fetch-toolchain.sh" "$D"
fi
CC="$D/x/usr/bin/aarch64-linux-gnu-gcc-12"
BIN="${TMPDIR:-/tmp}/jit_host.bin"
export LD_LIBRARY_PATH="$D/lib/usr/lib/x86_64-linux-gnu:$D/x/usr/lib/x86_64-linux-gnu${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
"$CC" -B"$D/x/usr/bin" -B"$D/x/usr/lib/gcc-cross/aarch64-linux-gnu/12" \
    -ffreestanding -nostdlib -static -O1 -Wall -Wextra -Wno-unused-function \
    -DX86_JIT_HOST_FREESTANDING -I Tests/JitHost/include -I App/Core \
    -Wl,-e,_start -Wl,--build-id=none \
    App/Core/x86_core.c App/Core/x86_jit_arm64.c Tests/JitHost/jit_host.c \
    -o "$BIN"
exec "$D/qemu-aarch64-static" "$BIN"
