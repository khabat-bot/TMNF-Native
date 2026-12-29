# vkd3d-shader HLSL investigation: measured results

Environment: Linux x86_64 host, gcc 13.3, vkd3d 2.2 (libvkd3d-shader),
repo main at 2bd499c. Harness: `Tests/Vkd3dShaderProbe/run_cases.sh`.
The harness selects the shader sources by variable name and content (and
extracts the TMNFD3DX.c functions by name), so it can be re-run on newer
checkouts; the measurements below were taken at 2bd499c.

## Compilation and translation results

| Source | Entry/profile | vkd3d compile | vkd3d -> TMNFShader.c | Notes |
| --- | --- | --- | --- | --- |
| repo `hlsl_ok_src` | main / ps_2_0 | OK (55 tokens) | OK | CTAB=1, 1 sampler, 1 constant |
| game shader1 (as in log/test) | psMain / ps_2_0 | FAIL | - | `Unknown modifier "ps_2_0"` (in-source profile prefix) |
| game shader1 cleaned | psMain / ps_2_0 | OK (146 tokens) | OK | CTAB=1, samplers=2, constants=4 |
| game shader2 cleaned + fpart typedefs | psMain / ps_2_0 | OK (220 tokens) | OK | needs `fpart`/`fpart4` from Common.PHlsl.txt |
| game shader3 cleaned | psMain / ps_2_0 | OK (179 tokens) | OK | CTAB=1, samplers=3 |
| game shader4 cleaned + fpart typedefs | psMain / ps_2_0 | OK (248 tokens) | OK | CTAB=1, samplers=3 |
| game shader5 cleaned | psMain / ps_2_0 | FAIL | - | `Register r32 exceeds limits ... version 2.0` |
| game shader5 cleaned | psMain / ps_2_a | OK (494 tokens) | OK | version token 0xFFFF0201 |
| game shader5 cleaned | psMain / ps_3_0 | OK (490 tokens) | OK | version token 0xFFFF0300 |
| extra vs_1_1 cleaned | vsMain / vs_1_1 | OK (57 tokens) | OK | CTAB=1 |
| extra ps_2_0, GetFogInvIntens defined as 1-x | psMain / ps_2_0 | OK (58 tokens) | OK | user helper compiles |
| matrix vs_2_0 cleaned | vsMain / vs_2_0 | OK (96 tokens) | OK | CTAB=1 |
| menu vs_1_1 variant cleaned | vsMain / vs_1_1 | OK (49 tokens) | OK | |
| menu vs_2_0 variant with tex2D | vsMain / vs_2_0 | FAIL | - | `Instruction "texld" ... not supported for the current target` |
| menu variant with tex2Dlod, vs_3_0 | vsMain / vs_3_0 | OK (87 tokens) | OK | |
| synthetic LightAD_Dir1 helper, prefixed | psMain / ps_2_0 | FAIL | - | profile prefix rejected |
| synthetic LightAD_Dir1 helper, cleaned | psMain / ps_2_0 | OK (101 tokens) | OK | vkd3d compiles user function |
| synthetic LightAD_Dir1 helper, cleaned | psMain / ps_2_0 (current compiler) | FAIL | - | `unsupported HLSL function 'LightAD_Dir1'` |

## Comparison with the current compiler

- Repo sources with profile prefixes (`ps_2_0 psMain`, `vs_1_1 vsMain`), multiple
  profile variants of the same entry name, `#include <Common.PHlsl.txt>`,
  `fpart`/`fpart4`, and game helpers like `GetFogInvIntens` compile with the
  current hand-written compiler. vkd3d rejects them as-is and needs a small
  preprocessing layer (strip prefixes, select the requested entry variant,
  resolve/strip includes, define helper functions).
- vkd3d supports normal HLSL user-defined functions (the LightAD_Dir1 case);
  the current compiler only supports a tiny built-in function list plus one
  `return Main(...)` wrapper.
- vkd3d output is smaller for shader1 (146 vs 178 tokens) and still carries a
  D3D9 `CTAB` comment; `tmnf_d3dx_shader_samplers()` and
  `tmnf_d3dx_shader_constant_count()` accept it, and
  `tmnf_translate_dx9_shader()` translates it to MSL with no
  `// unimpl dx9 op` lines.
- vkd3d rejects `texld` in vs_2_0/vs_3_0 for `tex2D`; it accepts `tex2Dlod` with
  vs_3_0 into a texldl instruction, which the translator accepts. The current
  compiler emits vs_2_0 `texld` directly.
- vkd3d's ps_2_0 codegen exceeds the 32 temp register limit on the shader5
  loop/array source; ps_2_a and ps_3_0 compile and translate.
- The exact failing shader source that uses `LightAD_Dir1` is not in the repo.
  The app already logs `D3DXCompileShader source` (up to 4096 bytes); that log
  block, plus `Common.PHlsl.txt` if it is included, is the smallest thing
  needed to test the real shader.

## License note

libvkd3d-shader is LGPL-2.1-or-later. A static link into the iOS app binary
needs the LGPL text and copyright notice, and must let users replace the
library with a modified version (LGPL 2.1 section 6: ship the app object files
or equivalent build material/source so it can be relinked, not just source of
the library). Dynamic linking (embedded dylib/framework) still needs the
notice and license and must not prevent replacement; on iOS code signing makes
in-app replacement harder, so keep the relink path available. A public repo
with build scripts helps, but the app distribution should include the license
and a written offer for the library source and relinkable form.
