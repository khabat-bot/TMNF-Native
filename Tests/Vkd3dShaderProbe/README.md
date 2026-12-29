# vkd3d-shader HLSL probe (off-device)

Small host harness for the investigation "can libvkd3d-shader replace the
hand-written HLSL compiler in App/Core/TMNFD3DX.c?".

It compiles HLSL with libvkd3d-shader 2.2 to Direct3D 9 (`d3dbc`) bytecode,
checks the D3DX compatibility helpers (CTAB present, sampler and constant
introspection), feeds the bytecode to `tmnf_translate_dx9_shader()` in
`App/Core/TMNFShader.c`, and compares with the existing compiler.

## Build vkd3d 2.2 (host, Linux)

```sh
curl -LO https://dl.winehq.org/vkd3d/source/vkd3d-2.2.tar.xz
tar xf vkd3d-2.2.tar.xz && cd vkd3d-2.2
# needs flex, bison, perl JSON, vulkan + SPIR-V headers; then:
./configure --disable-tests --disable-demos --prefix=/tmp/vkd3d-inst
make -j2 libvkd3d-shader.la
```

## Run

```sh
VKD3D_DIR=/tmp/vkd3d-2.2 sh Tests/Vkd3dShaderProbe/run_cases.sh
```

## Result summary

See the investigation report / `results.md`. In short: vkd3d handles standard
HLSL, user functions, and produces bytecode that the translator accepts with
CTAB and introspection intact. The game-style sources still need a compatibility
layer: strip in-source profile prefixes (`ps_2_0 psMain`), select one entry
variant, ignore or resolve `#include <Common.PHlsl.txt>` (which supplies
`fpart`/`fpart4` and `GetFogInvIntens`), and allow `ps_2_a`/`ps_3_0` when
vkd3d's ps_2_0 register allocator exceeds 32 temporaries.
