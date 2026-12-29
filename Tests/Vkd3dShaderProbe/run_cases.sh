#!/bin/sh
# Build and run the off-device vkd3d-shader HLSL probe.
# Needs: gcc, a configured/built vkd3d 2.2 tree (VKD3D_DIR, default /tmp/vkd3d-2.2),
# and the repo's App/Core/TMNFD3DX.c + TMNFShader.c.
set -e
REPO=$(cd "$(dirname "$0")/../.." && pwd)
VKD3D_DIR=${VKD3D_DIR:-/tmp/vkd3d-2.2}
OUT=${OUT:-/tmp/vkd3d_shader_cases}
BUILD="$OUT/build"
mkdir -p "$BUILD/include" "$BUILD/obj"
touch "$BUILD/include/zlib.h"

# Host copy of the hand-written HLSL compiler (TMNFD3DX.c) and the shader
# introspection helpers, without the Win32/D3D9-dependent rest of the file.
# Functions are found by name so moving code in TMNFD3DX.c does not break this.
extract_fn() {
    awk -v fn="$1" '
        index($0, "int " fn "(") == 1 { print; inside = 1; next }
        inside { print; if ($0 == "}") exit; next }
    ' "$REPO/App/Core/TMNFD3DX.c"
}
{
    awk '
        /^int tmnf_d3dx_compile_hlsl_to_tokens\(/ { print; inside = 1; next }
        inside { print; if ($0 == "}") exit; next }
        { print }
    ' "$REPO/App/Core/TMNFD3DX.c"
    extract_fn tmnf_d3dx_shader_samplers
    extract_fn tmnf_d3dx_shader_constant_count
} > "$BUILD/tmnfd3dx_host.c"

gcc -O2 -I"$REPO/App/Core" -I"$BUILD/include" -c "$BUILD/tmnfd3dx_host.c" -o "$BUILD/tmnfd3dx_host.o"
gcc -O2 -I"$VKD3D_DIR/include" -I"$REPO/App/Core" -I"$BUILD/include" \
    "$REPO/Tests/Vkd3dShaderProbe/vkd3d_probe.c" "$REPO/App/Core/TMNFShader.c" \
    "$BUILD/tmnfd3dx_host.o" \
    "$VKD3D_DIR/.libs/libvkd3d-shader.a" "$VKD3D_DIR/.libs/libvkd3d-common.a" \
    -lm -lpthread -ldl -o "$BUILD/vkd3d_probe"
gcc -O2 -I"$REPO/App/Core" \
    "$REPO/Tests/Vkd3dShaderProbe/current_probe.c" "$REPO/App/Core/TMNFShader.c" \
    "$BUILD/tmnfd3dx_host.o" -lm -o "$BUILD/current_probe"

python3 "$REPO/Tests/Vkd3dShaderProbe/prepare_cases.py" "$OUT"

run() {
    label=$1; shift
    echo "##### $label"
    "$@" || true
    echo
}

S="$OUT/src"; C="$OUT/clean"; B="$BUILD"
run "standard ps_2_0 (repo hlsl_ok_src)" \
    "$B/vkd3d_probe" "$S/hlsl_ok_src.hlsl" main ps_2_0 "$OUT/hlsl_ok.msl"
run "game ps_2_0 shader1 prefixed source" \
    "$B/vkd3d_probe" "$S/shader1.hlsl" psMain ps_2_0 "$OUT/shader1_prefixed.msl"
run "game ps_2_0 shader1 cleaned source" \
    "$B/vkd3d_probe" "$C/shader1.hlsl" psMain ps_2_0 "$OUT/shader1.msl"
run "game ps_2_0 shader2 cleaned + fpart typedefs" \
    "$B/vkd3d_probe" "$C/shader2_types.hlsl" psMain ps_2_0 "$OUT/shader2.msl"
run "game ps_2_0 shader3 cleaned source" \
    "$B/vkd3d_probe" "$C/shader3.hlsl" psMain ps_2_0 "$OUT/shader3.msl"
run "game ps_2_0 shader4 cleaned + fpart typedefs" \
    "$B/vkd3d_probe" "$C/shader4_types.hlsl" psMain ps_2_0 "$OUT/shader4.msl"
run "game shader5 cleaned, ps_2_0" \
    "$B/vkd3d_probe" "$C/shader5.hlsl" psMain ps_2_0 "$OUT/shader5_20.msl"
run "game shader5 cleaned, ps_2_a" \
    "$B/vkd3d_probe" "$C/shader5.hlsl" psMain ps_2_a "$OUT/shader5_2a.msl"
run "extra vs_1_1 cleaned" \
    "$B/vkd3d_probe" "$C/extra_vs.hlsl" vsMain vs_1_1 "$OUT/extra_vs.msl"
run "extra ps_2_0 with GetFogInvIntens defined" \
    "$B/vkd3d_probe" "$C/extra_ps.hlsl" psMain ps_2_0 "$OUT/extra_ps.msl"
run "matrix vs_2_0 cleaned" \
    "$B/vkd3d_probe" "$C/matrix_vs.hlsl" vsMain vs_2_0 "$OUT/matrix_vs.msl"
run "menu vs_1_1 variant cleaned" \
    "$B/vkd3d_probe" "$C/menu_vs_11.hlsl" vsMain vs_1_1 "$OUT/menu_vs_11.msl"
run "menu vs_2_0 variant with tex2D" \
    "$B/vkd3d_probe" "$C/menu_vs_20.hlsl" vsMain vs_2_0 "$OUT/menu_vs_20.msl"
run "LightAD_Dir1 helper, prefixed source (vkd3d)" \
    "$B/vkd3d_probe" "$C/lightad_prefixed.hlsl" psMain ps_2_0 "$OUT/lightad_prefixed.msl"
run "LightAD_Dir1 helper, cleaned source (vkd3d)" \
    "$B/vkd3d_probe" "$C/lightad_clean.hlsl" psMain ps_2_0 "$OUT/lightad_clean.msl"
run "LightAD_Dir1 helper, cleaned source (current compiler)" \
    "$B/current_probe" "$C/lightad_clean.hlsl" psMain ps_2_0 "$OUT/lightad_current.msl"
run "game shader1 prefixed source (current compiler)" \
    "$B/current_probe" "$S/shader1.hlsl" psMain ps_2_0 "$OUT/shader1_current.msl"
