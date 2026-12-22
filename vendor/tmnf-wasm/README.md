# TrackMania Nations Forever — Static Browser WASM Runtime

A **100% static, zero-server, clean-room** WebAssembly + WebGL2 + Web Audio runtime that runs TrackMania Nations Forever (`TmForever.exe`) directly in the browser — designed for GitHub Pages.

**Zero copyrighted game files, binaries, or recompiled game code are stored or served in this repository.** Users supply their own official `tmnationsforever_setup.exe` in the browser.

## Features

- **Zero-Server Offline Play & Optional Online Multiplayer** — Solo Campaign, Time Attack, Track Editor, Replays, and Hotseat work completely offline on static GitHub Pages. Online multiplayer works via a tiny local helper binary (`tmnf-relay.com`) or `npm run relay`.
- **Native-Quality Graphics (`PC0` Low → `PC3` Ultra)** — Direct3D 9 Shader Model 1.1/2.0/3.0 bytecode compiled to GLSL ES 3.00 with HDR/float render targets (`RGB10_A2`, `R16F`/`RGBA16F`, `R32F`), HDR bloom, atmospheric distance fog, 6-mip hardware S3TC & dynamic cubemap reflections, real WebGL2 occlusion queries (sun glare/corona), exact alpha testing, depth bias, stencil, per-sampler `WebGLSampler` filtering, configurable MSAA (`Auto / Off / 2× / 4×`), and up to 16× anisotropic filtering.
- **Retina & Zero-Black-Bar Fullscreen Display Support** — Defaults to **Auto (Fit Screen)** (detecting exact below-notch `16:10` Retina resolutions such as `3024×1890` on 14" MacBook Pro and `3456×2160` on 16" MacBook Pro), includes MacBook Retina, 4K, Ultrawide, HD, Classic, and custom `W×H` resolution presets, and fills notched macOS displays edge-to-edge in fullscreen without black bars.
- **Live Performance Overlay** — Header FPS badge plus an **Advanced Stats** overlay (works in both windowed and fullscreen modes) showing FPS, MIPS, draw calls, key latency, compiled JIT functions, shaders, textures, and total x86 instructions.

## Architecture & How It Works

1. **Client-Side Installer Unpacking (`src/runtime/inno_extractor.js` + `public/wasm/lzma_dec.wasm`)**
   - Unpacks the official `tmnationsforever_setup.exe` (7-Zip SFX → Inno Setup 5.2.3 + LZMA1 + x86 CallInstructionOptimized filter + MSZIP CAB extraction for `d3dx9_30.dll`) completely inside a Web Worker.
   - Pre-generates TrackMania's `Config\checksum.txt` directly from the installer's embedded MD5 table so skin scanning is instant on launch.
   - Persists extracted files and player saves (profiles, medals, replays) in the browser's **Origin Private File System (OPFS)** so repeat launches boot in ~2–3 seconds. Automatically regenerates `Config\Default.SystemConfig.Gbx` whenever resolution, quality, or AA settings change.

2. **OPFS Byte-Range VFS & Background Warming (`src/runtime/opfs_store.js` + `src/runtime/browser_vfs.js`)**
   - Streams byte ranges directly from disk-backed OPFS `File` handles via `File.slice()` + Blob URLs (zero Service Worker dependency, zero COOP/COEP headers, minimal memory footprint).
   - Preloads campaign `.Challenge.Gbx` tracks at startup and warms `Packs/Stadium.pak`, `Packs/Game.pak`, moods, and vehicle assets in the background after the menu renders for fast track loading.

3. **Clean-Room x86-32 WASM Core + Dynamic Browser JIT (`src/wasm/x86_core.c`, `src/wasm/x86_jit_rt.h`, `src/wasm/x86_hle.h`, `src/runtime/x86_jit.js`)**
   - `public/wasm/x86_core.wasm` (~115 KB) is a 100% clean-room x86-32 + x87 FPU + SSE/SSE2 emulator with zero-crossing in-WASM D3D9/math/memory HLE fast paths and guarded 5-byte trampoline hooks.
   - `src/runtime/x86_jit.js` dynamically compiles hot x86-32 functions from guest memory into native WebAssembly modules at runtime and registers them in a 131K-slot linear-memory dispatch table (`__indirect_function_table` `call_indirect`), with:
     - Native `br_table` lifting for MSVC switch jump tables (with 2-level outer dispatch for large functions up to 8,192 instructions),
     - Basic-block virtual x87 FPU register stack in native WASM `f64` locals,
     - Inline 1-probe indirect `call_rm` fast path for C++ virtual calls and comparators,
     - Bulk-memory `REP MOVS`/`STOS`, SSE/SSE2, `FS:` TEB access, leaf-call inlining, and deferred instruction counting.
   - Sustains ~60 FPS in both 3024×1890 Retina Ultra single-player and 15-player live multiplayer (~415+ MIPS).

4. **Direct3D 9 → WebGL2, DirectInput → DOM, OpenAL → Web Audio (`src/runtime/d3d9.js`, `src/runtime/dx9_shader.js`, `src/runtime/dxt.js`, `src/runtime/webgl2_renderer.js`, `src/runtime/dinput8.js`, `src/runtime/openal.js`)**
   - **Shader Transpiler (`dx9_shader.js`)**: Compiles `vs_1_1..vs_3_0` and `ps_1_1..ps_3_0` bytecode to GLSL ES 3.00 with async precompilation, offscreen RT `u_flipY` orientation, atmospheric fog (`oFog` + `D3DRS_FOGENABLE`), `SetPixelShaderConstantI` (`u_pic`), `DEFB`, separate `aL` loop counter, `vPos`, `gl_FragDepth`, `gl_PointSize`, NaN-safe `NRM`, `POSITIONT`, all-location `D3DCOLOR` BGRA swizzling, and `sampler2DShadow` support.
   - **WebGL2 Backend (`webgl2_renderer.js`)**: Per-VB WebGL2 VAO cache, D3D9 dirty-bit state filtering, cached `WebGLSampler` objects, true 10-bit/FP16/FP32 HDR & float render targets, 6-mip hardware S3TC & dynamic RT cubemaps, 16-bit `RG16F` (`D3DFMT_G16R16`) lookup cubemaps, `RGBA8_SNORM` signed bump/normal maps (`V8U8`/`Q8W8V8U8`/`CxV8U8`) and `ATI2` decoding, 2×2 box/bilinear mipmap generation, non-stalling `ANY_SAMPLES_PASSED` occlusion queries, depth bias (`gl.polygonOffset`), blend ops/separate alpha, and stencil state tracking.
   - **Input & Audio**: Low-latency capture-phase keyboard/mouse input bridge and streaming Web Audio OpenAL implementation.

5. **Optional Online Multiplayer Relay (`src/relay/tmnf_relay.c` / `tmnf-relay.com`)**
   - Because browsers cannot open raw TCP/UDP/TLS 1.0 sockets, optional online multiplayer can be enabled via **Set up online gameplay** in the launch modal: download the single universal [`tmnf-relay.com`](https://github.com/rstreefland/tmnf-wasm/releases/latest/download/tmnf-relay.com) binary (an Actually Portable Executable compiled with Cosmopolitan Libc + mbedTLS 2.28 that runs natively on Windows, macOS Apple Silicon & Intel, Linux x64/arm64, and BSDs), run it, and paste the printed Relay URL (`http://127.0.0.1:8090`). You can also run the Node.js relay (`npm run relay`).

## URL Query Parameters

Settings are saved in `localStorage` and can also be overridden via URL parameters:

| Parameter | Values | Example |
| --- | --- | --- |
| `res` | `auto` or `<W>x<H>` (even dimensions) | `?res=3024x1890` |
| `quality` | `pc0` (Low), `pc1` (Medium), `pc2` (High), `pc3` (Ultra) | `?quality=pc3` |
| `aa` | `auto`, `0`, `2`, `4` | `?aa=auto` |
| `relay` | Local/remote relay URL for online multiplayer | `?relay=http://127.0.0.1:8090` |

## Development & Deployment

```bash
# Build static GitHub Pages bundle into dist/
npm run build:pages

# Preview dist/ locally (zero backend APIs)
npm run preview
# Open http://127.0.0.1:8088/

# Test GitHub Pages project subpath locally
BASE_PATH=/tmnf-wasm npm run preview

# Run clean-room & unit verification suite
npm test

# Run full end-to-end test (unpack + boot) using your local setup installer
TMNF_SETUP_EXE=/path/to/tmnationsforever_setup.exe npm test

# Run optional Node.js multiplayer relay locally
npm run relay

# (Optional) Rebuild WASM binaries from C sources (requires LLVM clang + wasm-ld)
npm run build:wasm
```

### GitHub Pages Setup

Push to `main` and enable **Settings → Pages → Source: GitHub Actions**. The included [`.github/workflows/deploy-pages.yml`](.github/workflows/deploy-pages.yml) builds `dist/`, runs the test suite, and publishes directly to GitHub Pages.
