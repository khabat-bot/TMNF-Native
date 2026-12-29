#!/usr/bin/env python3
"""Prepare the shader test cases for the vkd3d probe.

Extracts the HLSL/assembly self-test sources from App/Core/TMNFWin32.c,
then writes cleaned variants for the game-style sources:
  - profile-prefixed entry points (ps_2_0 psMain, vs_1_1 vsMain, ...) stripped
  - #include lines stripped
  - fpart/fpart4 typedefs (from Common.PHlsl.txt) added
  - GetFogInvIntens defined as the helper used by the current compiler (1 - x)
  - one entry variant selected from the multi-profile menu vertex shader
Also writes a synthetic shader with a user-defined helper called LightAD_Dir1.

Sources are selected by variable name and content signature instead of source
line numbers, so moving code in TMNFWin32.c does not break the harness.
"""
import os
import re
import sys


def extract(repo):
    src_path = os.path.join(repo, "App", "Core", "TMNFWin32.c")
    src = open(src_path, encoding="utf-8").read()
    pat = re.compile(r"static const char (\w+)\[\]\s*=\s*(.*?);\n", re.S)
    found = []
    for m in pat.finditer(src):
        name, body = m.group(1), m.group(2)
        line = src.count("\n", 0, m.start()) + 1
        parts = re.findall(r'"((?:[^"\\]|\\.)*)"', body, re.S)
        if not parts:
            continue
        text = "".join(bytes(p, "utf-8").decode("unicode_escape") for p in parts)
        if not any(k in text for k in ("sampler2D", "float4", "ps_2_0", "vs_1_1",
                                       "vs_2_0", "tex2D", "GetFogInvIntens")):
            continue
        found.append({"name": name, "line": line, "text": text})
    return found


def pick(found, name, needle=None):
    matches = [e for e in found
               if e["name"] == name and (needle is None or needle in e["text"])]
    if len(matches) != 1:
        available = ", ".join(f"{e['name']}@{e['line']}" for e in found if e["name"] == name)
        want = name + (f" containing {needle!r}" if needle else "")
        raise SystemExit(f"expected one {want}, found {len(matches)} "
                         f"(available: {available or 'none'})")
    return matches[0]["text"]


def strip_profile(s):
    s = re.sub(r"(?m)^\s*(?:ps_2_0|ps_2_a|vs_1_1|vs_2_0|vs_2_a|vs_3_0|ps_3_0)\s+(?=[A-Za-z_])", "", s)
    s = re.sub(r'(?m)^\s*#include\s*[<"][^>"]+[>"].*\n?', "", s)
    return s


def main():
    repo = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
    out_dir = sys.argv[1] if len(sys.argv) > 1 else "/tmp/vkd3d_shader_cases"
    src_dir = os.path.join(out_dir, "src")
    clean_dir = os.path.join(out_dir, "clean")
    os.makedirs(src_dir, exist_ok=True)
    os.makedirs(clean_dir, exist_ok=True)
    found = extract(repo)

    def write_src(name, text):
        open(os.path.join(src_dir, name), "w").write(text)

    def write_clean(name, text):
        open(os.path.join(clean_dir, name), "w").write(text)

    hlsl_ok = pick(found, "hlsl_ok_src")
    real = {
        "shader1": pick(found, "shader1", "psMain"),
        "shader2": pick(found, "shader2", "psMain"),
        "shader3": pick(found, "shader3"),
        "shader4": pick(found, "shader4"),
        "shader5": pick(found, "shader5"),
    }
    menu_vs = pick(found, "vs_src", "GbxSampler")
    extra_vs = pick(found, "vs_src", "Input.Position.xy * 0.5 + 0.5")
    matrix_vs = pick(found, "vs_src", "float4x4 GbxCam")
    extra_ps = pick(found, "ps_src", "GetFogInvIntens")

    write_src("hlsl_ok_src.hlsl", hlsl_ok)
    for name, text in real.items():
        write_src(f"{name}.hlsl", text)
    write_src("menu_vs.hlsl", menu_vs)
    write_src("extra_vs.hlsl", extra_vs)
    write_src("matrix_vs.hlsl", matrix_vs)
    write_src("extra_ps.hlsl", extra_ps)

    for name in ("shader1", "shader3"):
        write_clean(f"{name}.hlsl", strip_profile(real[name]))
    # shader2 and shader4 need fpart / fpart4 from Common.PHlsl.txt.
    for name in ("shader2", "shader4"):
        write_clean(f"{name}_types.hlsl",
                    "typedef float fpart;\ntypedef float4 fpart4;\n" +
                    strip_profile(real[name]))
    # shader5 has ps_2_0 and ps_2_a psMain wrappers; keep one psMain.
    text = strip_profile(real["shader5"])
    lines, seen = [], False
    for l in text.splitlines():
        if "PS_OUTPUT psMain" in l:
            if seen:
                continue
            seen = True
        lines.append(l)
    write_clean("shader5.hlsl", "\n".join(lines) + "\n")
    write_clean("extra_vs.hlsl", strip_profile(extra_vs))
    # Extra pixel shader uses the game helper GetFogInvIntens.
    text = strip_profile(extra_ps)
    text = text.replace("struct PS_INPUT",
                        "float GetFogInvIntens(float x) { return 1.0 - x; }\nstruct PS_INPUT", 1)
    write_clean("extra_ps.hlsl", text)
    write_clean("matrix_vs.hlsl", strip_profile(matrix_vs))
    # Menu vertex shader has vs_1_1 and vs_2_0 versions of vsMain.
    orig = menu_vs
    head = orig.split("vs_1_1")[0]
    v11 = orig.split("vs_1_1", 1)[1].split("vs_2_0", 1)[0]
    v20 = orig.split("vs_2_0", 1)[1]
    write_clean("menu_vs_11.hlsl", head + v11.strip() + "\n")
    write_clean("menu_vs_20.hlsl", head + "VS_OUTPUT vsMain" + v20)

    # Synthetic version of the reported LightAD_Dir1 failure.
    lightad = """struct PS_INPUT {
    float4 Color0 : COLOR0;
    float4 Tc : TEXCOORD0;
    float3 Normal : TEXCOORD1;
};
struct PS_OUTPUT { float4 Color : COLOR0; };
float3 LightAD_Dir1(float3 n, float3 l, float3 view)
{
    float3 h = normalize(l + view);
    return float3(dot(n, l) * 0.5 + 0.5, saturate(dot(n, h)), 0.25);
}
ps_2_0 PS_OUTPUT psMain(const PS_INPUT v)
{
    PS_OUTPUT o = (PS_OUTPUT)0;
    float3 c = LightAD_Dir1(normalize(v.Normal), normalize(float3(0.3, 0.5, 0.8)), float3(0, 0, 1));
    o.Color = float4(c * v.Color0.rgb, v.Color0.a);
    return o;
}
"""
    write_clean("lightad_prefixed.hlsl", lightad)
    write_clean("lightad_clean.hlsl", lightad.replace("ps_2_0 ", "", 1))
    print(f"cases written under {out_dir}")


if __name__ == "__main__":
    main()
