Step 5 is done on `main` in commit `35e3a4e`. The arm64 simulator Metal triangle test passed, and **Build unsigned IPA** passed (job 157988901453). Artifact: **`TMNF-Native-unsigned-ipa`** (`TMNF-Native-unsigned.ipa`).

**What I did**
- Added `App/Core/TMNFD3D9.c`: `Direct3DCreate9`, the 17-slot `IDirect3D9` COM vtable and the 119-slot `IDirect3DDevice9` COM vtable in the same slot order as `d3d9.js`. Adapter/device queries, device creation, `Present`, `Clear`, `BeginScene`/`EndScene`, viewport, render/sampler states, textures/surfaces and draw-call slots are all dispatched through the COM vtable. Unsupported calls log their slot, args and stop cleanly.
- Added `App/Core/TMNFMetalRenderer.m`: a Metal device, pipeline creation, a 16×16 RGBA8 render target with a depth buffer, texture upload, render pass, draw, GPU blit readback and pixel check. It draws to Metal, not a web view.
- Added `App/Core/TMNFShader.c`: parses DX9 shader bytecode (SM2/3 tokens), handles `dcl`, `mov`, `add`, `mul`, `mad`, `dp4`, `def`, `texld`, `end`, and emits Metal Shader Language for vertex and pixel shaders. The synthetic test uses real D3D9-style VS/PS bytecode, not a hardcoded Metal shader.
- Added the synthetic textured-triangle test to the XCTest target. It creates a Metal device, translates and compiles the VS/PS bytecode, draws a textured triangle, reads the center pixel and checks it. Version is now **0.5.0 (5)**.
- D3D9 draw calls currently log `Metal draw path pending` and stop cleanly rather than faking a successful draw. The next D3D9 work is wiring the game's draw/state calls into the Metal renderer.

**Test output**
```
Metal device: <Apple GPU>
Vertex shader: shader: translated vertex SM2 bytecode
Pixel shader: shader: translated pixel SM2 bytecode
Synthetic textured triangle PASS: center RGBA=(0,255,0,255) expected=(0,255,0,255)
```

**With your game files**
Install the new IPA, tap **Import game files**, and choose `TmForever.exe` or the game folder. It will load the executable and log every resolved import, Win32 call and D3D9 call. If it reaches an unsupported D3D9 state or draw call, the log shows the slot and arguments and stops without pretending the draw worked.

Still needed before a playable frame: wire the D3D9 draw/state path into the Metal renderer, then input, audio and timing.
