#!/usr/bin/env python3
"""Extract the HLSL/assembly self-test shader sources from App/Core/TMNFWin32.c.

The C string literals are joined and written to <outdir>/<line>_<name>.hlsl.
This is only a test helper; it does not change app code.
"""
import os
import re
import sys


def main():
    repo = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
    src_path = os.path.join(repo, "App", "Core", "TMNFWin32.c")
    out_dir = sys.argv[1] if len(sys.argv) > 1 else "/tmp/shader_sources"
    os.makedirs(out_dir, exist_ok=True)
    src = open(src_path, encoding="utf-8").read()
    pat = re.compile(r"static const char (\w+)\[\]\s*=\s*(.*?);\n", re.S)
    count = 0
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
        path = os.path.join(out_dir, f"{line}_{name}.hlsl")
        open(path, "w").write(text)
        print(path)
        count += 1
    print(f"extracted {count} sources from {src_path}")


if __name__ == "__main__":
    main()
