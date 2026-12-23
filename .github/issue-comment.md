The Direct3D 9 → Metal draw path is on `main` in commit `565ee92`. **Build unsigned IPA** passed (job 158308497119) and the artifact `TMNF-Native-unsigned-ipa` was uploaded. Version is now **0.8.0 (11)**.

**Synthetic D3D9 draw test**
The new `D3D9DrawTests` and the in-app Metal self-test both ran the synthetic scene (clear blue, red untextured triangle from a vertex buffer, green textured quad from the same vertex buffer via an index buffer) and printed:
```
D3D9 synthetic draw PASS: centre(32,32)=(0,255,0,255) tri(6,32)=(255,0,0,255) bg(56,56)=(0,0,255,255) draws=2 triangles=3
```
The existing Metal triangle self-test still passed: `Synthetic textured triangle PASS: center RGBA=(0,255,0,255) expected=(0,255,0,255)`. No input/UI files were touched (I stayed out of the `buffy/input-ui` files); no web view, no Files-app exposure, no game files added.

**What changed**
- Ported the D3D9 device methods to the native COM layer: `CreateVertexBuffer`/`Lock`/`Unlock`, `CreateIndexBuffer`/`Lock`/`Unlock`, `CreateVertexDeclaration`/`SetVertexDeclaration`/`SetFVF`, `SetStreamSource`, `SetIndices`, `DrawPrimitive`, `DrawIndexedPrimitive`, `DrawPrimitiveUP`, `DrawIndexedPrimitiveUP`, `CreateTexture`/`LockRect`/`UnlockRect`/`SetSamplerState`/`SetTexture`, `SetTransform`/`GetTransform`/`MultiplyTransform`, `SetViewport`/`GetViewport`, `SetRenderState`/`GetRenderState`, `Clear`, `BeginScene`/`EndScene`, `Present`, `Reset`, render targets, state blocks, queries, shader objects/constants.
- The Metal scene renderer (`TMNFMetalRenderer.m`) now renders the collected frame: interleaved vertex buffer, texture upload, sampler state, alpha blend mapping, viewport, clear colour and optional readback. Textures decode BGRA/BGR/R5G6B5/A4R4G4B4/A8L8 and DXT1/3/5 to RGBA8 before upload; FVF and `D3DVERTEXELEMENT9` vertex layouts are read directly from the guest buffers, with world/view/projection applied on the CPU.
- Methods not in the list above return a safe default and are logged once as `missing D3D9 method: ...`, with a `missing D3D9 method summary` at the end of startup (same pattern as the Win32 summary). Draws using vertex/pixel shaders currently use the fixed-function vertex layout and log `missing D3D9 method: ShaderPipeline::slot_0` once. Lighting/clip-plane/material methods are safe defaults and are listed in the summary if called.
- Startup log now also prints `missing D3D9 method summary: none` when nothing was missing.

**What to try when awake**
Install **0.8.0 (11)**, open the app, and look for `[metal] D3D9 synthetic draw PASS: centre(32,32)=(0,255,0,255) tri(6,32)=(255,0,0,255) bg(56,56)=(0,0,255,255) draws=2 triangles=3` in the log. Then import/run the real game as before: the startup log should show `D3D9 CreateVertexBuffer`/`CreateTexture` lines, `D3D9 Present #1 -> Metal: Metal scene ...`, and either a clean first-frame stop or a `missing D3D9 method`/`missing D3D9 method summary` naming the next blocker (plus the real game's draws using the fixed-function path until shaders are wired). Paste the log when you can.
