import { decodeSurfaceToRGBA, resampleRGBA } from './dxt.js';
import { D3D9_STATE_ADDR } from './memory.js';

// Direct3D 9 COM Runtime + Full Device State Tracking + Backend Renderer Dispatch
// Exact Microsoft d3d9.h COM vtable layouts & stdcall arg counts.

export function bytesPerPixelForD3DFormat(fmt) {
  switch (fmt) {
    case 20: return 3; // R8G8B8
    case 21: case 22: case 31: case 32: case 33: case 34: case 35: case 36:
    case 62: case 63: case 64: case 75: case 77: case 80: return 4; // A8R8G8B8, X8R8G8B8, A2B10G10R10, G16R16, X8L8V8U8, Q8W8V8U8, V16U16, D24S8
    case 23: case 24: case 25: case 26: case 51: case 60: case 61: case 70: case 81: case 117: return 2; // R5G6B5, A1R5G5B5, A4R4G4B4, A8L8, V8U8, L6V5U5, D16, L16, CxV8U8
    case 28: case 50: return 1; // A8, L8
    case 111: return 2; // R16F
    case 112: case 114: return 4; // G16R16F, R32F
    case 113: case 115: return 8; // A16B16G16R16F, G32R32F
    case 116: return 16; // A32B32G32R32F
    default: return 4;
  }
}

export function surfaceByteSize(w, h, fmt) {
  // DXT1 = 0x31545844, DXT3 = 0x33545844, DXT5 = 0x35545844, ATI2 = 0x32495441
  if (fmt === 0x31545844) {
    return Math.max(1, (w + 3) >> 2) * Math.max(1, (h + 3) >> 2) * 8;
  }
  if (fmt === 0x33545844 || fmt === 0x35545844 || fmt === 0x32495441) {
    return Math.max(1, (w + 3) >> 2) * Math.max(1, (h + 3) >> 2) * 16;
  }
  return w * h * bytesPerPixelForD3DFormat(fmt);
}

export function surfaceRowPitch(w, fmt) {
  if (fmt === 0x31545844) return Math.max(1, (w + 3) >> 2) * 8;
  if (fmt === 0x33545844 || fmt === 0x35545844 || fmt === 0x32495441) return Math.max(1, (w + 3) >> 2) * 16;
  return w * bytesPerPixelForD3DFormat(fmt);
}

function writeD3DCaps9(mem, p, quality = 'pc2') {
  const isPC3 = quality === 'pc3';
  const isPC0 = quality === 'pc0';
  // D3DCAPS9 is 304 bytes
  mem.u8.fill(0, p, p + 304);
  mem.w32(p + 0, 1);          // DeviceType = D3DDEVTYPE_HAL
  mem.w32(p + 4, 0);          // AdapterOrdinal = 0
  mem.w32(p + 8, 0x00020000); // Caps = D3DCAPS_READ_SCANLINE
  mem.w32(p + 12, 0x60020000); // Caps2 = DYNAMICTEXTURES | CANAUTOGENMIPMAP
  mem.w32(p + 16, 0x000003A0); // Caps3
  mem.w32(p + 20, 0x80000001); // PresentationIntervals = IMMEDIATE | ONE
  mem.w32(p + 24, 1);          // CursorCaps
  // DevCaps: EXECUTESYSTEMMEMORY | EXECUTEVIDEOMEMORY | TLVERTEXSYSTEMMEMORY | HWTRANSFORMANDLIGHT | PUREDEVICE | DRAWPRIMITIVES2EX
  mem.w32(p + 28, 0x001BBEF0);
  // PrimitiveMiscCaps
  mem.w32(p + 32, 0x000FCCF2);
  // RasterCaps
  mem.w32(p + 36, 0x07732191);
  // ZCmpCaps / SrcBlendCaps / DestBlendCaps / AlphaCmpCaps
  mem.w32(p + 40, 0x000000FF);
  mem.w32(p + 44, 0x00003FFF);
  mem.w32(p + 48, 0x00003FFF);
  mem.w32(p + 52, 0x000000FF);
  // ShadeCaps / TextureCaps / TextureFilterCaps / CubeTextureFilterCaps / VolumeTextureFilterCaps
  mem.w32(p + 56, 0x00084208);
  mem.w32(p + 60, 0x00014CC5); // PERSPECTIVE | ALPHA | MIPMAP | CUBEMAP | NON-SQUARE OK (no VOLUMEMAP)
  mem.w32(p + 64, 0x03030700);
  mem.w32(p + 68, 0x03030700);
  mem.w32(p + 72, 0x03030700);
  // TextureAddressCaps / VolumeTextureAddressCaps / LineCaps
  mem.w32(p + 76, 0x0000003F);
  mem.w32(p + 80, 0x0000003F);
  mem.w32(p + 84, 0x0000001F);
  // MaxTextureWidth, MaxTextureHeight, MaxVolumeExtent, MaxTextureRepeat, MaxTextureAspectRatio, MaxAnisotropy
  mem.w32(p + 88, 4096);
  mem.w32(p + 92, 4096);
  mem.w32(p + 96, 512);
  mem.w32(p + 100, 8192);
  mem.w32(p + 104, 4096);
  mem.w32(p + 108, 16);
  mem.wf32(p + 112, 1e10); // MaxVertexW
  mem.wf32(p + 116, -8192); // GuardBandLeft
  mem.wf32(p + 120, -8192); // GuardBandTop
  mem.wf32(p + 124, 8192);  // GuardBandRight
  mem.wf32(p + 128, 8192);  // GuardBandBottom
  mem.wf32(p + 132, 0);     // ExtentsAdjust
  mem.w32(p + 136, 0x000001FF); // StencilCaps
  mem.w32(p + 140, 0x00180008); // FVFCaps (8 texcoords)
  mem.w32(p + 144, 0x03FFFFFF); // TextureOpCaps
  mem.w32(p + 148, 8);          // MaxTextureBlendStages
  mem.w32(p + 152, 8);          // MaxSimultaneousTextures
  mem.w32(p + 156, 0x0000013F); // VertexProcessingCaps
  mem.w32(p + 160, 8);          // MaxActiveLights
  mem.w32(p + 164, 6);          // MaxUserClipPlanes
  mem.w32(p + 168, 4);          // MaxVertexBlendMatrices
  mem.w32(p + 172, 256);        // MaxVertexBlendMatrixIndex
  mem.wf32(p + 176, 64.0);      // MaxPointSize
  mem.w32(p + 180, 1048576);    // MaxPrimitiveCount
  mem.w32(p + 184, 1048576);    // MaxVertexIndex
  mem.w32(p + 188, 16);         // MaxStreams
  mem.w32(p + 192, 256);        // MaxStreamStride
  mem.w32(p + 196, isPC3 ? 0xFFFE0300 : (isPC0 ? 0xFFFE0101 : 0xFFFE0200)); // VertexShaderVersion
  mem.w32(p + 200, 256);        // MaxVertexShaderConst
  mem.w32(p + 204, isPC3 ? 0xFFFF0300 : (isPC0 ? 0xFFFF0101 : 0xFFFF0200)); // PixelShaderVersion
  mem.wf32(p + 208, 65535.0);   // PixelShader1xMaxValue
  mem.w32(p + 212, 0x00000051); // DevCaps2
  mem.wf32(p + 216, 1.0);
  mem.wf32(p + 220, 1.0);
  mem.w32(p + 228, 1);          // NumSimultaneousRTs = 1
  mem.w32(p + 232, 0x03000300); // StretchRectFilterCaps
  // VS20Caps (236..251)
  mem.w32(p + 236, 1); mem.w32(p + 240, 24); mem.w32(p + 244, 32); mem.w32(p + 248, 4);
  // PS20Caps (252..267)
  mem.w32(p + 252, 0x1F); mem.w32(p + 256, 24); mem.w32(p + 260, 32); mem.w32(p + 264, 512);
  mem.w32(p + 272, isPC3 ? 65535 : 512);  // MaxVShaderInstructionsExecuted
  mem.w32(p + 276, isPC3 ? 65535 : 512);  // MaxPShaderInstructionsExecuted
  mem.w32(p + 280, isPC3 ? 4096 : 512);   // MaxVertexShader30InstructionSlots
  mem.w32(p + 284, isPC3 ? 4096 : 512);   // MaxPixelShader30InstructionSlots
}

export function registerD3D9(runtime) {
  const { mem, thunks, com, log } = runtime;

  const d3d = runtime.d3d9 = {
    backend: runtime.renderer || null,
    device: null,
    drawCalls: 0,
    frames: 0,
    shadersCreated: { vs: 0, ps: 0 },
    texturesCreated: 0,
    nextBufId: 1,
  };
  const markDirty = (bits) => {
    const dev = d3d.device;
    if (dev) dev.sharedU32[13] = (dev.sharedU32[13] | bits) >>> 0;
  };

  const unbindResourcePtr = (ptr) => {
    const dev = d3d.device;
    if (!dev || !ptr) return;
    ptr >>>= 0;
    for (let i = 0; i < dev.textures.length; i++) {
      if (dev.textures[i] === ptr) dev.textures[i] = 0;
    }
    for (let i = 0; i < 16; i++) {
      if (dev.streamsU32[i * 3] === ptr) dev.streamsU32[i * 3] = 0;
    }
    if (dev.ibPtr === ptr) dev.ibPtr = 0;
    if (dev.vdeclPtr === ptr) dev.vdeclPtr = 0;
    for (let i = 0; i < dev.renderTargets.length; i++) {
      if (dev.renderTargets[i] === ptr) dev.renderTargets[i] = (i === 0 ? dev.backBufferPtr : 0);
    }
    if (dev.depthStencilPtr === ptr) dev.depthStencilPtr = 0;
  };

  const disposeSurface = (surf, surfPtr, destroyObj = true) => {
    if (!surf || surf.persistent) return;
    unbindResourcePtr(surfPtr);
    if (surf.bufPtr) {
      mem.heapFree(surf.bufPtr);
      surf.bufPtr = 0;
      surf.byteSize = 0;
    }
    surf.rgba = null;
    if (d3d.backend?.deleteSurfaceFbo) d3d.backend.deleteSurfaceFbo(surfPtr);
    if (destroyObj) {
      mem.w32(surfPtr + 4, 0); // clear SURF_MAGIC_FAST
      com.destroyObject(surfPtr);
    }
  };

  const detachOrDisposeChildSurface = (sp) => {
    const surf = com.get(sp);
    if (!surf) return;
    surf.ownerTex = null;
    const extRefs = mem.r32(sp + 8);
    if (extRefs <= 1) {
      disposeSurface(surf, sp, true);
    } else {
      // External holder still has a reference: disable fast-path so its final Release() frees it in JS
      mem.w32(sp + 4, 0);
      surf._refCount = extRefs - 1;
      mem.w32(sp + 8, surf._refCount);
      if (d3d.backend?.deleteSurfaceFbo) d3d.backend.deleteSurfaceFbo(sp);
    }
  };

  const baseResource = (onDestroy = null) => [
    { name: 'QueryInterface', nArgs: 2, fn: (_, p) => { mem.w32(mem.arg(2), p); return 0; } },
    { name: 'AddRef', nArgs: 0, fn: (s) => (s ? ++s._refCount : 0) },
    { name: 'Release', nArgs: 0, fn: (s, ptr) => {
      if (!s) return 0;
      const next = Math.max(0, --s._refCount);
      if (next === 0 && onDestroy) onDestroy(s, ptr);
      return next;
    }},
    { name: 'GetDevice', nArgs: 1, fn: (s) => { mem.w32(mem.arg(1), s.devPtr || 0); return 0; } },
    { name: 'SetPrivateData', nArgs: 4, fn: () => 0 },
    { name: 'GetPrivateData', nArgs: 3, fn: () => 0x8876086C },
    { name: 'FreePrivateData', nArgs: 1, fn: () => 0 },
    { name: 'SetPriority', nArgs: 1, fn: () => 0 },
    { name: 'GetPriority', nArgs: 0, fn: () => 0 },
    { name: 'PreLoad', nArgs: 0, fn: () => 0 },
    { name: 'GetType', nArgs: 0, fn: (s) => s.resType || 1 },
  ];

  // ---- IDirect3DSurface9 (17 slots) ----
  com.defineInterface('IDirect3DSurface9', [
    ...baseResource((s, ptr) => {
      if (!s.persistent && !s.ownerTex) disposeSurface(s, ptr, true);
    }),
    { name: 'GetContainer', nArgs: 2, fn: (s) => { mem.w32(mem.arg(2), s.containerPtr || 0); return s.containerPtr ? 0 : 0x80004005; } },
    { name: 'GetDesc', nArgs: 1, fn: (s) => {
      const p = mem.arg(1);
      mem.w32(p + 0, s.format || 21);
      mem.w32(p + 4, 1); // D3DRTYPE_SURFACE
      mem.w32(p + 8, s.usage || 0);
      mem.w32(p + 12, s.pool || 0);
      mem.w32(p + 16, 0); // MultiSampleType
      mem.w32(p + 20, 0); // MultiSampleQuality
      mem.w32(p + 24, s.width || 256);
      mem.w32(p + 28, s.height || 256);
      return 0;
    }},
    { name: 'LockRect', nArgs: 3, fn: (s) => {
      const lockedPtr = mem.arg(1);
      if (!s.bufPtr) {
        s.pitch = surfaceRowPitch(s.width, s.format);
        s.byteSize = Math.max(16, surfaceByteSize(s.width, s.height, s.format));
        s.bufPtr = mem.heapAlloc(s.byteSize, true);
      }
      mem.w32(lockedPtr + 0, s.pitch);
      mem.w32(lockedPtr + 4, s.bufPtr);
      return 0;
    }},
    { name: 'UnlockRect', nArgs: 0, fn: (s) => {
      s.dirty = true;
      if (s.ownerTex) {
        s.ownerTex.dirty = true;
        markDirty(16);
      }
      return 0;
    }},
    { name: 'GetDC', nArgs: 1, fn: () => { mem.w32(mem.arg(1), 0x00200001); return 0; } },
    { name: 'ReleaseDC', nArgs: 1, fn: () => 0 },
  ]);

  const makeSurface = (devPtr, w, h, fmt, usage, pool, ownerTex = null, level = 0, face = 0, persistent = false) => {
    const ptr = com.createObject('IDirect3DSurface9', {
      devPtr, width: Math.max(1, w), height: Math.max(1, h), format: fmt, usage, pool,
      ownerTex, level, face, persistent, bufPtr: 0, pitch: 0, byteSize: 0, dirty: true, resType: 1,
    }, 16);
    // Fast in-WASM AddRef/Release only for texture-owned & persistent surfaces;
    // standalone offscreen/RT surfaces go through JS Release() so guest bufPtr + FBO are reclaimed immediately!
    if (ownerTex || persistent) {
      mem.w32(ptr + 4, 0x53524639); // SURF_MAGIC_FAST
    }
    mem.w32(ptr + 8, 1);          // refcount
    return ptr;
  };

  // ---- IDirect3DTexture9 (22 slots) ----
  com.defineInterface('IDirect3DTexture9', [
    ...baseResource((s, ptr) => {
      unbindResourcePtr(ptr);
      if (s.levels) {
        for (const sp of s.levels) detachOrDisposeChildSurface(sp);
        s.levels.length = 0;
      }
      if (s.glTex) {
        d3d.backend?.deleteTexture?.(s.glTex);
        s.glTex = null;
      }
      com.destroyObject(ptr);
    }),
    { name: 'SetLOD', nArgs: 1, fn: () => 0 },
    { name: 'GetLOD', nArgs: 0, fn: () => 0 },
    { name: 'GetLevelCount', nArgs: 0, fn: (s) => s.levels.length },
    { name: 'SetAutoGenFilterType', nArgs: 1, fn: () => 0 },
    { name: 'GetAutoGenFilterType', nArgs: 0, fn: () => 2 },
    { name: 'GenerateMipSubLevels', nArgs: 0, fn: (s) => {
      if (d3d.backend?.generateMipmaps) d3d.backend.generateMipmaps(s);
      return 0;
    }},
    { name: 'GetLevelDesc', nArgs: 2, fn: (s) => {
      const lvl = mem.arg(1), p = mem.arg(2);
      const surf = com.get(s.levels[lvl] || s.levels[0]);
      mem.w32(p + 0, surf.format); mem.w32(p + 4, 3); mem.w32(p + 8, surf.usage);
      mem.w32(p + 12, surf.pool); mem.w32(p + 16, 0); mem.w32(p + 20, 0);
      mem.w32(p + 24, surf.width); mem.w32(p + 28, surf.height);
      return 0;
    }},
    { name: 'GetSurfaceLevel', nArgs: 2, fn: (s) => {
      const lvl = mem.arg(1), out = mem.arg(2);
      const sp = s.levels[lvl] || s.levels[0];
      const surf = com.get(sp);
      if (surf) {
        surf._refCount++;
        mem.w32(sp + 8, (mem.r32(sp + 8) + 1) >>> 0);
      }
      mem.w32(out, sp);
      return 0;
    }},
    { name: 'LockRect', nArgs: 4, fn: (s) => {
      const lvl = mem.arg(1), lockedPtr = mem.arg(2);
      const surf = com.get(s.levels[lvl] || s.levels[0]);
      if (!surf.bufPtr) {
        surf.pitch = surfaceRowPitch(surf.width, surf.format);
        surf.byteSize = Math.max(16, surfaceByteSize(surf.width, surf.height, surf.format));
        surf.bufPtr = mem.heapAlloc(surf.byteSize, true);
      }
      mem.w32(lockedPtr + 0, surf.pitch);
      mem.w32(lockedPtr + 4, surf.bufPtr);
      return 0;
    }},
    { name: 'UnlockRect', nArgs: 1, fn: (s) => {
      const lvl = mem.arg(1);
      const sp = s.levels[lvl] || s.levels[0];
      const surf = sp ? com.get(sp) : null;
      if (surf) surf.dirty = true;
      s.dirty = true;
      markDirty(16);
      return 0;
    }},
    { name: 'AddDirtyRect', nArgs: 1, fn: () => 0 },
  ]);

  // ---- IDirect3DCubeTexture9 (22 slots) ----
  com.defineInterface('IDirect3DCubeTexture9', [
    ...baseResource((s, ptr) => {
      unbindResourcePtr(ptr);
      if (s.faces) {
        for (const sp of s.faces.values()) detachOrDisposeChildSurface(sp);
        s.faces.clear();
      }
      if (s.glTex) {
        d3d.backend?.deleteTexture?.(s.glTex);
        s.glTex = null;
      }
      com.destroyObject(ptr);
    }),
    { name: 'SetLOD', nArgs: 1, fn: () => 0 },
    { name: 'GetLOD', nArgs: 0, fn: () => 0 },
    { name: 'GetLevelCount', nArgs: 0, fn: (s) => s.levelCount },
    { name: 'SetAutoGenFilterType', nArgs: 1, fn: () => 0 },
    { name: 'GetAutoGenFilterType', nArgs: 0, fn: () => 2 },
    { name: 'GenerateMipSubLevels', nArgs: 0, fn: (s) => {
      if (d3d.backend?.generateMipmaps) d3d.backend.generateMipmaps(s);
      return 0;
    }},
    { name: 'GetLevelDesc', nArgs: 2, fn: (s) => {
      const lvl = mem.arg(1), p = mem.arg(2);
      const sz = Math.max(1, s.edge >> lvl);
      mem.w32(p + 0, s.format); mem.w32(p + 4, 5); mem.w32(p + 8, s.usage);
      mem.w32(p + 12, s.pool); mem.w32(p + 16, 0); mem.w32(p + 20, 0);
      mem.w32(p + 24, sz); mem.w32(p + 28, sz);
      return 0;
    }},
    { name: 'GetCubeMapSurface', nArgs: 3, fn: (s) => {
      const face = mem.arg(1), lvl = mem.arg(2), out = mem.arg(3);
      const key = `${face}_${lvl}`;
      if (!s.faces.has(key)) {
        const sz = Math.max(1, s.edge >> lvl);
        s.faces.set(key, makeSurface(s.devPtr, sz, sz, s.format, s.usage, s.pool, s, lvl, face));
      }
      const sp = s.faces.get(key);
      const surf = com.get(sp);
      if (surf) {
        surf._refCount++;
        mem.w32(sp + 8, (mem.r32(sp + 8) + 1) >>> 0);
      }
      mem.w32(out, sp);
      return 0;
    }},
    { name: 'LockRect', nArgs: 5, fn: (s) => {
      const face = mem.arg(1), lvl = mem.arg(2), lockedPtr = mem.arg(3);
      const key = `${face}_${lvl}`;
      if (!s.faces.has(key)) {
        const sz = Math.max(1, s.edge >> lvl);
        s.faces.set(key, makeSurface(s.devPtr, sz, sz, s.format, s.usage, s.pool, s, lvl, face));
      }
      const surf = com.get(s.faces.get(key));
      if (!surf.bufPtr) {
        surf.pitch = surfaceRowPitch(surf.width, surf.format);
        surf.byteSize = Math.max(16, surfaceByteSize(surf.width, surf.height, surf.format));
        surf.bufPtr = mem.heapAlloc(surf.byteSize, true);
      }
      mem.w32(lockedPtr + 0, surf.pitch);
      mem.w32(lockedPtr + 4, surf.bufPtr);
      return 0;
    }},
    { name: 'UnlockRect', nArgs: 2, fn: (s) => {
      const face = mem.arg(1), lvl = mem.arg(2);
      const sp = s.faces.get(`${face}_${lvl}`);
      const surf = sp ? com.get(sp) : null;
      if (surf) surf.dirty = true;
      s.dirty = true;
      markDirty(16);
      return 0;
    }},
    { name: 'AddDirtyRect', nArgs: 2, fn: () => 0 },
  ]);

  // ---- IDirect3DVertexBuffer9 (14 slots) ----
  com.defineInterface('IDirect3DVertexBuffer9', [
    ...baseResource((s, ptr) => {
      unbindResourcePtr(ptr);
      mem.w32(ptr + 4, 0); // clear VB_MAGIC_FAST
      if (s.bufPtr) { mem.heapFree(s.bufPtr); s.bufPtr = 0; }
      if (s.glBuf) { d3d.backend?.deleteBuffer?.(s.glBuf, s); s.glBuf = null; }
      com.destroyObject(ptr);
    }),
    { name: 'Lock', nArgs: 4, fn: (s) => {
      const off = mem.arg(1), size = mem.arg(2), out = mem.arg(3);
      const sz = size === 0 ? Math.max(0, s.length - off) : Math.min(size, Math.max(0, s.length - off));
      if (s.dirtyMin === undefined || off < s.dirtyMin) s.dirtyMin = off;
      if (s.dirtyMax === undefined || off + sz > s.dirtyMax) s.dirtyMax = off + sz;
      mem.w32(out, (s.bufPtr + off) >>> 0);
      return 0;
    }},
    { name: 'Unlock', nArgs: 0, fn: (s) => {
      s.dirty = true;
      return 0;
    }},
    { name: 'GetDesc', nArgs: 1, fn: (s) => {
      const p = mem.arg(1);
      mem.w32(p + 0, 100); mem.w32(p + 4, 6); mem.w32(p + 8, s.usage);
      mem.w32(p + 12, s.pool); mem.w32(p + 16, s.length); mem.w32(p + 20, s.fvf);
      return 0;
    }},
  ]);

  // ---- IDirect3DIndexBuffer9 (14 slots) ----
  com.defineInterface('IDirect3DIndexBuffer9', [
    ...baseResource((s, ptr) => {
      unbindResourcePtr(ptr);
      if (s.bufPtr) { mem.heapFree(s.bufPtr); s.bufPtr = 0; }
      if (s.glBuf) { d3d.backend?.deleteBuffer?.(s.glBuf, s); s.glBuf = null; }
      com.destroyObject(ptr);
    }),
    { name: 'Lock', nArgs: 4, fn: (s) => {
      const off = mem.arg(1), size = mem.arg(2), out = mem.arg(3);
      const sz = size === 0 ? Math.max(0, s.length - off) : Math.min(size, Math.max(0, s.length - off));
      if (s.dirtyMin === undefined || off < s.dirtyMin) s.dirtyMin = off;
      if (s.dirtyMax === undefined || off + sz > s.dirtyMax) s.dirtyMax = off + sz;
      mem.w32(out, (s.bufPtr + off) >>> 0);
      return 0;
    }},
    { name: 'Unlock', nArgs: 0, fn: (s) => {
      s.dirty = true;
      return 0;
    }},
    { name: 'GetDesc', nArgs: 1, fn: (s) => {
      const p = mem.arg(1);
      mem.w32(p + 0, s.format); mem.w32(p + 4, 7); mem.w32(p + 8, s.usage);
      mem.w32(p + 12, s.pool); mem.w32(p + 16, s.length);
      return 0;
    }},
  ]);

  // ---- IDirect3DVertexDeclaration9 (5 slots) ----
  com.defineInterface('IDirect3DVertexDeclaration9', [
    { name: 'QueryInterface', nArgs: 2, fn: (_, p) => { mem.w32(mem.arg(2), p); return 0; } },
    { name: 'AddRef', nArgs: 0, fn: (s) => ++s._refCount },
    { name: 'Release', nArgs: 0, fn: (s, ptr) => {
      if (!s) return 0;
      const next = Math.max(0, --s._refCount);
      if (next === 0) { unbindResourcePtr(ptr); com.destroyObject(ptr); }
      return next;
    }},
    { name: 'GetDevice', nArgs: 1, fn: (s) => { mem.w32(mem.arg(1), s.devPtr); return 0; } },
    { name: 'GetDeclaration', nArgs: 2, fn: (s) => {
      const out = mem.arg(1), cntPtr = mem.arg(2);
      if (cntPtr) mem.w32(cntPtr, s.elements.length + 1);
      if (out) {
        for (let i = 0; i < s.elements.length; i++) {
          const e = s.elements[i], b = out + i * 8;
          mem.w16(b, e.stream); mem.w16(b + 2, e.offset);
          mem.w8(b + 4, e.type); mem.w8(b + 5, e.method);
          mem.w8(b + 6, e.usage); mem.w8(b + 7, e.usageIndex);
        }
        const b = out + s.elements.length * 8;
        mem.w16(b, 0xFF); mem.w16(b + 2, 0); mem.w8(b + 4, 17); mem.w8(b + 5, 0); mem.w8(b + 6, 0); mem.w8(b + 7, 0);
      }
      return 0;
    }},
  ]);

  // ---- IDirect3DVertexShader9 / IDirect3DPixelShader9 (5 slots) ----
  const shaderIf = [
    { name: 'QueryInterface', nArgs: 2, fn: (_, p) => { mem.w32(mem.arg(2), p); return 0; } },
    { name: 'AddRef', nArgs: 0, fn: (s) => ++s._refCount },
    { name: 'Release', nArgs: 0, fn: (s) => Math.max(0, --s._refCount) },
    { name: 'GetDevice', nArgs: 1, fn: (s) => { mem.w32(mem.arg(1), s.devPtr); return 0; } },
    { name: 'GetFunction', nArgs: 2, fn: (s) => {
      const out = mem.arg(1), szPtr = mem.arg(2);
      const byteLen = s.tokens.byteLength;
      if (szPtr) mem.w32(szPtr, byteLen);
      if (out) mem.u8.set(new Uint8Array(s.tokens.buffer, s.tokens.byteOffset, byteLen), out);
      return 0;
    }},
  ];
  com.defineInterface('IDirect3DVertexShader9', shaderIf);
  com.defineInterface('IDirect3DPixelShader9', shaderIf);

  // ---- IDirect3DStateBlock9 (6 slots) ----
  com.defineInterface('IDirect3DStateBlock9', [
    { name: 'QueryInterface', nArgs: 2, fn: (_, p) => { mem.w32(mem.arg(2), p); return 0; } },
    { name: 'AddRef', nArgs: 0, fn: (s) => ++s._refCount },
    { name: 'Release', nArgs: 0, fn: (s, ptr) => {
      if (!s) return 0;
      const next = Math.max(0, --s._refCount);
      if (next === 0) com.destroyObject(ptr);
      return next;
    }},
    { name: 'GetDevice', nArgs: 1, fn: (s) => { mem.w32(mem.arg(1), s.devPtr); return 0; } },
    { name: 'Capture', nArgs: 0, fn: () => 0 },
    { name: 'Apply', nArgs: 0, fn: () => 0 },
  ]);

  // ---- IDirect3DQuery9 (8 slots) ----
  com.defineInterface('IDirect3DQuery9', [
    { name: 'QueryInterface', nArgs: 2, fn: (_, p) => { mem.w32(mem.arg(2), p); return 0; } },
    { name: 'AddRef', nArgs: 0, fn: (s) => ++s._refCount },
    { name: 'Release', nArgs: 0, fn: (s, ptr) => {
      if (!s) return 0;
      const next = Math.max(0, --s._refCount);
      if (next === 0) {
        if (d3d.backend?.deleteQuery) d3d.backend.deleteQuery(s);
        com.destroyObject(ptr);
      }
      return next;
    }},
    { name: 'GetDevice', nArgs: 1, fn: (s) => { mem.w32(mem.arg(1), s.devPtr); return 0; } },
    { name: 'GetType', nArgs: 0, fn: (s) => s.qType },
    { name: 'GetDataSize', nArgs: 0, fn: () => 4 },
    { name: 'Issue', nArgs: 1, fn: (s) => {
      if (s.qType === 9 && d3d.backend?.issueOcclusionQuery) {
        d3d.backend.issueOcclusionQuery(s, mem.arg(1));
      }
      return 0;
    }},
    { name: 'GetData', nArgs: 3, fn: (s) => {
      const p = mem.arg(1), sz = mem.arg(2);
      let val = 1;
      if (s.qType === 9 && d3d.backend?.getOcclusionQueryData) {
        val = d3d.backend.getOcclusionQueryData(s);
      }
      if (p && sz >= 4) mem.w32(p, val >>> 0);
      return 0; // S_OK (non-stalling)
    }},
  ]);

  // Read DX9 shader token stream ending in 0x0000FFFF
  function readShaderTokens(ptr) {
    const out = [];
    for (let i = 0; i < 65536; i++) {
      const tok = mem.r32(ptr + i * 4);
      out.push(tok);
      if (tok === 0x0000FFFF) break;
    }
    return new Uint32Array(out);
  }

  const quality = (runtime.options?.quality || 'pc2').toLowerCase();

  // ---- IDirect3DDevice9 (119 slots) ----
  const devMethods = new Array(119);
  const M = (idx, name, nArgs, fn) => { devMethods[idx] = { name, nArgs, fn }; };

  M(0, 'QueryInterface', 2, (_, p) => { mem.w32(mem.arg(2), p); return 0; });
  M(1, 'AddRef', 0, (s) => ++s._refCount);
  M(2, 'Release', 0, (s) => Math.max(0, --s._refCount));
  M(3, 'TestCooperativeLevel', 0, () => 0);
  M(4, 'GetAvailableTextureMem', 0, () => (quality === 'pc3' ? 1024 : (quality === 'pc2' ? 512 : 256)) * 1024 * 1024);
  M(5, 'EvictManagedResources', 0, () => 0);
  M(6, 'GetDirect3D', 1, (s) => { mem.w32(mem.arg(1), s.d3dPtr); return 0; });
  M(7, 'GetDeviceCaps', 1, () => { writeD3DCaps9(mem, mem.arg(1), quality); return 0; });
  M(8, 'GetDisplayMode', 2, (s) => {
    const p = mem.arg(2);
    mem.w32(p, s.width); mem.w32(p + 4, s.height); mem.w32(p + 8, 60); mem.w32(p + 12, 22);
    return 0;
  });
  M(9, 'GetCreationParameters', 1, (s) => {
    const p = mem.arg(1);
    mem.w32(p, 0); mem.w32(p + 4, 1); mem.w32(p + 8, s.hwnd); mem.w32(p + 12, 0x40);
    return 0;
  });
  M(10, 'SetCursorProperties', 3, () => 0);
  M(11, 'SetCursorPosition', 3, () => 0);
  M(12, 'ShowCursor', 1, () => 1);
  M(13, 'CreateAdditionalSwapChain', 2, () => 0x80004001);
  M(14, 'GetSwapChain', 2, () => 0x80004001);
  M(15, 'GetNumberOfSwapChains', 0, () => 1);
  M(16, 'Reset', 1, (s) => {
    const pp = mem.arg(1);
    const w = mem.r32(pp), h = mem.r32(pp + 4);
    if (w > 0 && h > 0) {
      s.width = w; s.height = h; runtime.width = w; runtime.height = h;
      const bb = com.get(s.backBufferPtr);
      if (bb) { bb.width = w; bb.height = h; }
      const ds = com.get(s.depthStencilPtr);
      if (ds) { ds.width = w; ds.height = h; }
      s.viewportU32[0] = 0; s.viewportU32[1] = 0; s.viewportU32[2] = w; s.viewportU32[3] = h;
      s.viewportF32[4] = 0; s.viewportF32[5] = 1;
      s.sharedU32[12] = (s.sharedU32[12] + 1) >>> 0;
      s.sharedU32[13] = 0x1FF;
      s.scissorRect = { l: 0, t: 0, r: w, b: h };
    }
    log(`[D3D9] Reset(${s.width}x${s.height})`);
    return 0;
  });
  M(17, 'Present', 4, (s) => {
    d3d.frames++;
    if (d3d.backend) d3d.backend.present(s);
    s.sharedU32[13] |= (1 | 64);
    const lat = runtime.inputLatency;
    if (lat && lat.pendingGameTs > 0) {
      const now = (typeof performance !== 'undefined' ? performance.now() : Date.now());
      lat.gameToPresentMs = Math.max(0, now - lat.pendingGameTs);
      lat.totalMs = Math.max(0, now - lat.pendingHwTs);
      lat.samples++;
      lat.avgTotalMs = lat.samples === 1 ? lat.totalMs : (lat.avgTotalMs * 0.85 + lat.totalMs * 0.15);
      if (lat.totalMs > lat.maxTotalMs) lat.maxTotalMs = lat.totalMs;
      lat.pendingHwTs = 0;
      lat.pendingJsTs = 0;
      lat.pendingGameTs = 0;
    }
    runtime.win32.shouldYield = true;
    return 0;
  });
  M(18, 'GetBackBuffer', 4, (s) => {
    const out = mem.arg(4);
    com.get(s.backBufferPtr)._refCount++;
    mem.w32(out, s.backBufferPtr);
    return 0;
  });
  M(19, 'GetRasterStatus', 2, () => { const p = mem.arg(2); mem.w32(p, 0); mem.w32(p + 4, 0); return 0; });
  M(20, 'SetDialogBoxMode', 1, () => 0);
  M(21, 'SetGammaRamp', 3, () => 0);
  M(22, 'GetGammaRamp', 2, () => 0);

  M(23, 'CreateTexture', 8, (s, devPtr) => {
    const w = mem.arg(1), h = mem.arg(2), reqLvls = mem.arg(3), usage = mem.arg(4), fmt = mem.arg(5), pool = mem.arg(6), out = mem.arg(7);
    let lvls = reqLvls;
    if (lvls === 0) {
      lvls = 1;
      let mw = w, mh = h;
      while (mw > 1 || mh > 1) { mw = Math.max(1, mw >> 1); mh = Math.max(1, mh >> 1); lvls++; }
    }
    const texState = { devPtr, width: w, height: h, format: fmt, usage, pool, levels: [], dirty: true, resType: 3, glTex: null };
    const texPtr = com.createObject('IDirect3DTexture9', texState);
    let cw = w, ch = h;
    for (let i = 0; i < lvls; i++) {
      texState.levels.push(makeSurface(devPtr, cw, ch, fmt, usage, pool, texState, i, 0));
      cw = Math.max(1, cw >> 1); ch = Math.max(1, ch >> 1);
    }
    mem.w32(out, texPtr);
    d3d.texturesCreated++;
    return 0;
  });
  M(24, 'CreateVolumeTexture', 9, () => 0x80004001);
  M(25, 'CreateCubeTexture', 7, (s, devPtr) => {
    const edge = mem.arg(1), reqLvls = mem.arg(2), usage = mem.arg(3), fmt = mem.arg(4), pool = mem.arg(5), out = mem.arg(6);
    const lvls = reqLvls || Math.max(1, Math.floor(Math.log2(edge)) + 1);
    const ptr = com.createObject('IDirect3DCubeTexture9', {
      devPtr, edge, levelCount: lvls, format: fmt, usage, pool, faces: new Map(), dirty: true, resType: 5, glTex: null,
    });
    mem.w32(out, ptr);
    return 0;
  });
  M(26, 'CreateVertexBuffer', 6, (s, devPtr) => {
    const len = mem.arg(1), usage = mem.arg(2), fvf = mem.arg(3), pool = mem.arg(4), out = mem.arg(5);
    const bufPtr = mem.heapAlloc(Math.max(16, len), true);
    const ptr = com.createObject('IDirect3DVertexBuffer9', {
      id: d3d.nextBufId++, devPtr, length: len, usage, fvf, pool, bufPtr, dirty: true, resType: 6, glBuf: null,
    }, 32);
    mem.w32(ptr + 4, 0x56423939); // VB_MAGIC_FAST
    mem.w32(ptr + 8, bufPtr >>> 0);
    mem.w32(ptr + 12, len >>> 0);
    mem.w32(ptr + 16, 1);          // dirtyFlag
    mem.w32(ptr + 20, 0xFFFFFFFF); // dirtyMin
    mem.w32(ptr + 24, 0);          // dirtyMax
    mem.w32(out, ptr);
    return 0;
  });
  M(27, 'CreateIndexBuffer', 6, (s, devPtr) => {
    const len = mem.arg(1), usage = mem.arg(2), fmt = mem.arg(3), pool = mem.arg(4), out = mem.arg(5);
    const bufPtr = mem.heapAlloc(Math.max(16, len), true);
    const ptr = com.createObject('IDirect3DIndexBuffer9', {
      id: d3d.nextBufId++, devPtr, length: len, usage, format: fmt, pool, bufPtr, dirty: true, resType: 7, glBuf: null,
    });
    mem.w32(out, ptr);
    return 0;
  });
  M(28, 'CreateRenderTarget', 8, (s, devPtr) => {
    const w = mem.arg(1), h = mem.arg(2), fmt = mem.arg(3), out = mem.arg(7);
    mem.w32(out, makeSurface(devPtr, w, h, fmt, 1, 0));
    return 0;
  });
  M(29, 'CreateDepthStencilSurface', 8, (s, devPtr) => {
    const w = mem.arg(1), h = mem.arg(2), fmt = mem.arg(3), out = mem.arg(7);
    mem.w32(out, makeSurface(devPtr, w, h, fmt, 2, 0));
    return 0;
  });
  M(30, 'UpdateSurface', 4, () => 0);
  M(31, 'UpdateTexture', 2, (s) => {
    const src = com.get(mem.arg(1)), dst = com.get(mem.arg(2));
    if (src && dst && src.levels && dst.levels) {
      const n = Math.min(src.levels.length, dst.levels.length);
      for (let i = 0; i < n; i++) {
        const ss = com.get(src.levels[i]), ds = com.get(dst.levels[i]);
        if (ss.rgba) {
          ds.rgba = new Uint8Array(ss.rgba);
        }
        if (ss.bufPtr) {
          if (!ds.bufPtr) { ds.pitch = ss.pitch; ds.byteSize = ss.byteSize; ds.bufPtr = mem.heapAlloc(ds.byteSize, false); }
          const copyN = Math.min(ss.byteSize, ds.byteSize);
          mem.u8.copyWithin(ds.bufPtr, ss.bufPtr, ss.bufPtr + copyN);
        }
      }
      dst.dirty = true;
      markDirty(16);
      if (d3d.backend) d3d.backend.uploadTexture(dst);
    }
    return 0;
  });
  M(32, 'GetRenderTargetData', 2, () => 0);
  M(33, 'GetFrontBufferData', 2, () => 0);
  M(34, 'StretchRect', 5, (s) => {
    const srcPtr = mem.arg(1), srcRectPtr = mem.arg(2), dstPtr = mem.arg(3), dstRectPtr = mem.arg(4);
    if (d3d.backend && d3d.backend.stretchRect) {
      const readRect = (p) => p ? { l: mem.r32(p), t: mem.r32(p + 4), r: mem.r32(p + 8), b: mem.r32(p + 12) } : null;
      d3d.backend.stretchRect(s, srcPtr, dstPtr, readRect(srcRectPtr), readRect(dstRectPtr));
      s.sharedU32[13] |= (1 | 64);
    }
    return 0;
  });
  M(35, 'ColorFill', 3, (s) => {
    const surfPtr = mem.arg(1), rectPtr = mem.arg(2), color = mem.arg(3);
    if (d3d.backend?.colorFill) {
      const rect = rectPtr ? { l: mem.ri32(rectPtr), t: mem.ri32(rectPtr + 4), r: mem.ri32(rectPtr + 8), b: mem.ri32(rectPtr + 12) } : null;
      d3d.backend.colorFill(s, surfPtr, rect, color);
      s.sharedU32[13] |= (1 | 64);
    }
    return 0;
  });
  M(36, 'CreateOffscreenPlainSurface', 6, (s, devPtr) => {
    const w = mem.arg(1), h = mem.arg(2), fmt = mem.arg(3), pool = mem.arg(4), out = mem.arg(5);
    mem.w32(out, makeSurface(devPtr, w, h, fmt, 0, pool));
    return 0;
  });
  M(37, 'SetRenderTarget', 2, (s) => {
    const idx = mem.arg(1), surfPtr = mem.arg(2);
    s.renderTargets[idx] = surfPtr;
    if (idx === 0) {
      const surf = surfPtr ? com.get(surfPtr) : null;
      const w = (surf && surf.width) || s.width;
      const h = (surf && surf.height) || s.height;
      s.viewportU32[0] = 0; s.viewportU32[1] = 0; s.viewportU32[2] = w; s.viewportU32[3] = h;
      s.viewportF32[4] = 0; s.viewportF32[5] = 1;
      s.sharedU32[12] = (s.sharedU32[12] + 1) >>> 0;
      s.sharedU32[13] |= (64 | 1);
    }
    return 0;
  });
  M(38, 'GetRenderTarget', 2, (s) => {
    const rt = s.renderTargets[mem.arg(1)] || s.backBufferPtr;
    if (rt && com.get(rt)) com.get(rt)._refCount++;
    mem.w32(mem.arg(2), rt);
    return 0;
  });
  M(39, 'SetDepthStencilSurface', 1, (s) => {
    const ds = mem.arg(1) >>> 0;
    if (s.depthStencilPtr !== ds) {
      s.depthStencilPtr = ds;
      s.sharedU32[13] |= 64;
    }
    return 0;
  });
  M(40, 'GetDepthStencilSurface', 1, (s) => {
    if (s.depthStencilPtr && com.get(s.depthStencilPtr)) com.get(s.depthStencilPtr)._refCount++;
    mem.w32(mem.arg(1), s.depthStencilPtr);
    return 0;
  });
  M(41, 'BeginScene', 0, () => 0);
  M(42, 'EndScene', 0, () => 0);
  M(43, 'Clear', 6, (s) => {
    const flags = mem.arg(3), color = mem.arg(4), z = mem.argF32(5), stencil = mem.arg(6);
    if (d3d.backend) d3d.backend.clear(s, flags, color, z, stencil);
    s.sharedU32[13] |= (1 | 64);
    return 0;
  });
  function transformSlot(type) {
    if (type === 2) return 0;        // D3DTS_VIEW
    if (type === 3) return 1;        // D3DTS_PROJECTION
    if (type === 256) return 2;      // D3DTS_WORLD
    if (type >= 16 && type <= 23) return 3 + (type - 16); // TEX0..7
    return -1;
  }
  M(44, 'SetTransform', 2, (s) => {
    const type = mem.arg(1), matPtr = mem.arg(2);
    const slot = transformSlot(type);
    if (slot >= 0) {
      const base = slot * 16;
      for (let i = 0; i < 16; i++) s.transformsF32[base + i] = mem.rf32(matPtr + i * 4);
      s.sharedU32[8] |= (1 << slot);
      s.sharedU32[13] |= 256;
    } else {
      const m = new Float32Array(16);
      for (let i = 0; i < 16; i++) m[i] = mem.rf32(matPtr + i * 4);
      s.transformsExtra.set(type, m);
    }
    return 0;
  });
  M(45, 'GetTransform', 2, (s) => {
    const type = mem.arg(1), out = mem.arg(2);
    const slot = transformSlot(type);
    if (slot >= 0 && (s.sharedU32[8] & (1 << slot))) {
      const base = slot * 16;
      for (let i = 0; i < 16; i++) mem.wf32(out + i * 4, s.transformsF32[base + i]);
    } else {
      const m = s.transformsExtra.get(type);
      for (let i = 0; i < 16; i++) mem.wf32(out + i * 4, m ? m[i] : (i % 5 === 0 ? 1 : 0));
    }
    return 0;
  });
  M(46, 'MultiplyTransform', 2, () => 0);
  M(47, 'SetViewport', 1, (s) => {
    const p = mem.arg(1);
    s.viewportU32[0] = mem.r32(p);
    s.viewportU32[1] = mem.r32(p + 4);
    s.viewportU32[2] = mem.r32(p + 8);
    s.viewportU32[3] = mem.r32(p + 12);
    s.viewportF32[4] = mem.rf32(p + 16);
    s.viewportF32[5] = mem.rf32(p + 20);
    s.sharedU32[12] = (s.sharedU32[12] + 1) >>> 0;
    s.sharedU32[13] |= 64;
    return 0;
  });
  M(48, 'GetViewport', 1, (s) => {
    const p = mem.arg(1);
    mem.w32(p, s.viewportU32[0]); mem.w32(p + 4, s.viewportU32[1]);
    mem.w32(p + 8, s.viewportU32[2]); mem.w32(p + 12, s.viewportU32[3]);
    mem.wf32(p + 16, s.viewportF32[4]); mem.wf32(p + 20, s.viewportF32[5]);
    return 0;
  });
  M(49, 'SetMaterial', 1, () => 0);
  M(50, 'GetMaterial', 1, () => 0);
  M(51, 'SetLight', 2, () => 0);
  M(52, 'GetLight', 2, () => 0);
  M(53, 'LightEnable', 2, () => 0);
  M(54, 'GetLightEnable', 2, () => 0);
  M(55, 'SetClipPlane', 2, () => 0);
  M(56, 'GetClipPlane', 2, () => 0);
  M(57, 'SetRenderState', 2, (s) => {
    const st = mem.arg(1), val = mem.arg(2);
    if (st < 256) s.renderStates[st] = val >>> 0;
    else s.renderStatesExtra.set(st, val >>> 0);
    s.sharedU32[13] |= ((st === 15 || st === 25) ? 3 : 1);
    return 0;
  });
  M(58, 'GetRenderState', 2, (s) => {
    const st = mem.arg(1);
    const v = st < 256 ? s.renderStates[st] : (s.renderStatesExtra.get(st) || 0);
    mem.w32(mem.arg(2), v);
    return 0;
  });
  M(59, 'CreateStateBlock', 2, (s, devPtr) => { mem.w32(mem.arg(2), com.createObject('IDirect3DStateBlock9', { devPtr })); return 0; });
  M(60, 'BeginStateBlock', 0, () => 0);
  M(61, 'EndStateBlock', 1, (s, devPtr) => { mem.w32(mem.arg(1), com.createObject('IDirect3DStateBlock9', { devPtr })); return 0; });
  M(62, 'SetClipStatus', 1, () => 0);
  M(63, 'GetClipStatus', 1, () => 0);
  M(64, 'GetTexture', 2, (s) => { mem.w32(mem.arg(2), s.textures[mem.arg(1) & 15] || 0); return 0; });
  M(65, 'SetTexture', 2, (s) => {
    const stage = mem.arg(1);
    const val = mem.arg(2) >>> 0;
    if (stage < 16) {
      if (s.textures[stage] !== val) { s.textures[stage] = val; s.sharedU32[13] |= 16; }
    }
    return 0;
  });
  M(66, 'GetTextureStageState', 3, (s) => {
    const st = mem.arg(1), ty = mem.arg(2);
    const v = (st < 8 && ty < 32) ? s.texStageStates[(st << 5) | ty] : (s.texStageStatesExtra.get(`${st}_${ty}`) || 0);
    mem.w32(mem.arg(3), v);
    return 0;
  });
  M(67, 'SetTextureStageState', 3, (s) => {
    const st = mem.arg(1), ty = mem.arg(2), val = mem.arg(3);
    if (st < 8 && ty < 32) s.texStageStates[(st << 5) | ty] = val >>> 0;
    else s.texStageStatesExtra.set(`${st}_${ty}`, val >>> 0);
    s.sharedU32[13] |= (2 | 256);
    return 0;
  });
  M(68, 'GetSamplerState', 3, (s) => {
    const stage = mem.arg(1), type = mem.arg(2);
    const v = (stage < 16 && type < 16) ? s.samplerStates[(stage << 4) | type] : (s.samplerStatesExtra.get(`${stage}_${type}`) || 0);
    mem.w32(mem.arg(3), v);
    return 0;
  });
  M(69, 'SetSamplerState', 3, (s) => {
    const stage = mem.arg(1), type = mem.arg(2), val = mem.arg(3);
    if (stage < 16 && type < 16) s.samplerStates[(stage << 4) | type] = val >>> 0;
    else s.samplerStatesExtra.set(`${stage}_${type}`, val >>> 0);
    s.sharedU32[13] |= 32;
    return 0;
  });
  M(70, 'ValidateDevice', 1, () => { if (mem.arg(1)) mem.w32(mem.arg(1), 1); return 0; });
  M(71, 'SetPaletteEntries', 2, () => 0);
  M(72, 'GetPaletteEntries', 2, () => 0);
  M(73, 'SetCurrentTexturePalette', 1, () => 0);
  M(74, 'GetCurrentTexturePalette', 1, () => 0);
  M(75, 'SetScissorRect', 1, (s) => {
    const p = mem.arg(1);
    s.scissorRect = { l: mem.ri32(p), t: mem.ri32(p + 4), r: mem.ri32(p + 8), b: mem.ri32(p + 12) };
    s.sharedU32[13] |= 1;
    return 0;
  });
  M(76, 'GetScissorRect', 1, () => 0);
  M(77, 'SetSoftwareVertexProcessing', 1, () => 0);
  M(78, 'GetSoftwareVertexProcessing', 0, () => 0);
  M(79, 'SetNPatchMode', 1, () => 0);
  M(80, 'GetNPatchMode', 0, () => 0);

  // Draw calls
  M(81, 'DrawPrimitive', 3, (s) => {
    d3d.drawCalls++;
    if (d3d.backend) d3d.backend.drawPrimitive(s, mem.arg(1), mem.arg(2), mem.arg(3));
    return 0;
  });
  M(82, 'DrawIndexedPrimitive', 6, (s) => {
    d3d.drawCalls++;
    if (d3d.backend) d3d.backend.drawIndexedPrimitive(s, mem.arg(1), mem.argI32(2), mem.arg(3), mem.arg(4), mem.arg(5), mem.arg(6));
    return 0;
  });
  M(83, 'DrawPrimitiveUP', 4, (s) => {
    d3d.drawCalls++;
    if (d3d.backend) d3d.backend.drawPrimitiveUP(s, mem.arg(1), mem.arg(2), mem.arg(3), mem.arg(4));
    return 0;
  });
  M(84, 'DrawIndexedPrimitiveUP', 8, (s) => {
    d3d.drawCalls++;
    if (d3d.backend) d3d.backend.drawIndexedPrimitiveUP(s, mem.arg(1), mem.arg(2), mem.arg(3), mem.arg(4), mem.arg(5), mem.arg(6), mem.arg(7), mem.arg(8));
    return 0;
  });
  M(85, 'ProcessVertices', 6, () => 0);

  // Vertex Declarations & FVF
  M(86, 'CreateVertexDeclaration', 2, (s, devPtr) => {
    const pElems = mem.arg(1), out = mem.arg(2);
    const elements = [];
    for (let i = 0; i < 64; i++) {
      const b = pElems + i * 8;
      const stream = mem.r16(b);
      if (stream === 0xFF) break;
      elements.push({
        stream, offset: mem.r16(b + 2), type: mem.r8(b + 4),
        method: mem.r8(b + 5), usage: mem.r8(b + 6), usageIndex: mem.r8(b + 7),
      });
    }
    const ptr = com.createObject('IDirect3DVertexDeclaration9', { devPtr, elements });
    mem.w32(out, ptr);
    return 0;
  });
  M(87, 'SetVertexDeclaration', 1, (s) => { s.vdeclPtr = mem.arg(1); s.fvf = 0; s.sharedU32[13] |= 128; return 0; });
  M(88, 'GetVertexDeclaration', 1, (s) => { mem.w32(mem.arg(1), s.vdeclPtr); return 0; });
  M(89, 'SetFVF', 1, (s) => { s.fvf = mem.arg(1); s.vdeclPtr = 0; s.sharedU32[13] |= 128; return 0; });
  M(90, 'GetFVF', 1, (s) => { mem.w32(mem.arg(1), s.fvf); return 0; });

  // Vertex Shaders & Constants
  M(91, 'CreateVertexShader', 2, (s, devPtr) => {
    const tokens = readShaderTokens(mem.arg(1));
    const obj = { devPtr, tokens, id: ++d3d.shadersCreated.vs };
    const ptr = com.createObject('IDirect3DVertexShader9', obj);
    d3d.backend?.precompileShader?.('v', obj);
    mem.w32(mem.arg(2), ptr);
    return 0;
  });
  M(92, 'SetVertexShader', 1, (s) => { s.vsPtr = mem.arg(1); s.sharedU32[13] |= 2; return 0; });
  M(93, 'GetVertexShader', 1, (s) => { mem.w32(mem.arg(1), s.vsPtr); return 0; });
  M(94, 'SetVertexShaderConstantF', 3, (s) => {
    const start = mem.arg(1), dataPtr = mem.arg(2), count = mem.arg(3);
    const n = Math.min(count * 4, s.vsConstF.length - start * 4);
    for (let i = 0; i < n; i++) s.vsConstF[start * 4 + i] = mem.rf32(dataPtr + i * 4);
    if (n > 0) { s.sharedU32[6] = (s.sharedU32[6] + 1) >>> 0; s.sharedU32[13] |= 4; }
    return 0;
  });
  M(95, 'GetVertexShaderConstantF', 3, (s) => {
    const start = mem.arg(1), out = mem.arg(2), count = mem.arg(3);
    for (let i = 0; i < count * 4; i++) mem.wf32(out + i * 4, s.vsConstF[start * 4 + i] || 0);
    return 0;
  });
  M(96, 'SetVertexShaderConstantI', 3, (s) => {
    const start = mem.arg(1), ptr = mem.arg(2), cnt = mem.arg(3);
    for (let i = 0; i < cnt && start + i < 16; i++) {
      const b = (start + i) * 4;
      for (let k = 0; k < 4; k++) s.vsConstI[b + k] = mem.r32(ptr + (i * 4 + k) * 4) | 0;
    }
    s.sharedU32[9] = (s.sharedU32[9] + 1) >>> 0;
    s.sharedU32[13] |= 256;
    return 0;
  });
  M(97, 'GetVertexShaderConstantI', 3, (s) => {
    const start = mem.arg(1), out = mem.arg(2), cnt = mem.arg(3);
    for (let i = 0; i < cnt && start + i < 16; i++) {
      const b = (start + i) * 4;
      for (let k = 0; k < 4; k++) mem.w32(out + (i * 4 + k) * 4, s.vsConstI[b + k]);
    }
    return 0;
  });
  M(98, 'SetVertexShaderConstantB', 3, (s) => {
    const start = mem.arg(1), ptr = mem.arg(2), cnt = mem.arg(3);
    for (let i = 0; i < cnt && start + i < 16; i++) s.vsConstB[start + i] = mem.r32(ptr + i * 4) ? 1 : 0;
    s.sharedU32[10] = (s.sharedU32[10] + 1) >>> 0;
    s.sharedU32[13] |= 256;
    return 0;
  });
  M(99, 'GetVertexShaderConstantB', 3, (s) => {
    const start = mem.arg(1), out = mem.arg(2), cnt = mem.arg(3);
    for (let i = 0; i < cnt && start + i < 16; i++) mem.w32(out + i * 4, s.vsConstB[start + i]);
    return 0;
  });

  // Streams & Indices
  M(100, 'SetStreamSource', 4, (s) => {
    const o = (mem.arg(1) & 15) * 3;
    s.streamsU32[o] = mem.arg(2) >>> 0;
    s.streamsU32[o + 1] = mem.arg(3) >>> 0;
    s.streamsU32[o + 2] = mem.arg(4) >>> 0;
    s.sharedU32[13] |= 128;
    return 0;
  });
  M(101, 'GetStreamSource', 4, (s) => {
    const o = (mem.arg(1) & 15) * 3;
    if (mem.arg(2)) mem.w32(mem.arg(2), s.streamsU32[o]);
    if (mem.arg(3)) mem.w32(mem.arg(3), s.streamsU32[o + 1]);
    if (mem.arg(4)) mem.w32(mem.arg(4), s.streamsU32[o + 2]);
    return 0;
  });
  M(102, 'SetStreamSourceFreq', 2, () => 0);
  M(103, 'GetStreamSourceFreq', 2, () => 0);
  M(104, 'SetIndices', 1, (s) => { s.ibPtr = mem.arg(1); s.sharedU32[13] |= 128; return 0; });
  M(105, 'GetIndices', 1, (s) => { mem.w32(mem.arg(1), s.ibPtr); return 0; });

  // Pixel Shaders & Constants
  M(106, 'CreatePixelShader', 2, (s, devPtr) => {
    const tokens = readShaderTokens(mem.arg(1));
    const obj = { devPtr, tokens, id: ++d3d.shadersCreated.ps };
    const ptr = com.createObject('IDirect3DPixelShader9', obj);
    d3d.backend?.precompileShader?.('p', obj);
    mem.w32(mem.arg(2), ptr);
    return 0;
  });
  M(107, 'SetPixelShader', 1, (s) => { s.psPtr = mem.arg(1); s.sharedU32[13] |= 2; return 0; });
  M(108, 'GetPixelShader', 1, (s) => { mem.w32(mem.arg(1), s.psPtr); return 0; });
  M(109, 'SetPixelShaderConstantF', 3, (s) => {
    const start = mem.arg(1), dataPtr = mem.arg(2), count = mem.arg(3);
    const n = Math.min(count * 4, s.psConstF.length - start * 4);
    for (let i = 0; i < n; i++) s.psConstF[start * 4 + i] = mem.rf32(dataPtr + i * 4);
    if (n > 0) { s.sharedU32[7] = (s.sharedU32[7] + 1) >>> 0; s.sharedU32[13] |= 8; }
    return 0;
  });
  M(110, 'GetPixelShaderConstantF', 3, (s) => {
    const start = mem.arg(1), out = mem.arg(2), count = mem.arg(3);
    for (let i = 0; i < count * 4; i++) mem.wf32(out + i * 4, s.psConstF[start * 4 + i] || 0);
    return 0;
  });
  M(111, 'SetPixelShaderConstantI', 3, (s) => {
    const start = mem.arg(1), ptr = mem.arg(2), cnt = mem.arg(3);
    for (let i = 0; i < cnt && start + i < 16; i++) {
      const b = (start + i) * 4;
      for (let k = 0; k < 4; k++) s.psConstI[b + k] = mem.r32(ptr + (i * 4 + k) * 4) | 0;
    }
    s.psConstIVer = (s.psConstIVer + 1) >>> 0;
    s.sharedU32[13] |= 256;
    return 0;
  });
  M(112, 'GetPixelShaderConstantI', 3, (s) => {
    const start = mem.arg(1), out = mem.arg(2), cnt = mem.arg(3);
    for (let i = 0; i < cnt && start + i < 16; i++) {
      const b = (start + i) * 4;
      for (let k = 0; k < 4; k++) mem.w32(out + (i * 4 + k) * 4, s.psConstI[b + k]);
    }
    return 0;
  });
  M(113, 'SetPixelShaderConstantB', 3, (s) => {
    const start = mem.arg(1), ptr = mem.arg(2), cnt = mem.arg(3);
    for (let i = 0; i < cnt && start + i < 16; i++) s.psConstB[start + i] = mem.r32(ptr + i * 4) ? 1 : 0;
    s.sharedU32[11] = (s.sharedU32[11] + 1) >>> 0;
    s.sharedU32[13] |= 256;
    return 0;
  });
  M(114, 'GetPixelShaderConstantB', 3, (s) => {
    const start = mem.arg(1), out = mem.arg(2), cnt = mem.arg(3);
    for (let i = 0; i < cnt && start + i < 16; i++) mem.w32(out + i * 4, s.psConstB[start + i]);
    return 0;
  });
  M(115, 'DrawRectPatch', 3, () => 0);
  M(116, 'DrawTriPatch', 3, () => 0);
  M(117, 'DeletePatch', 1, () => 0);
  M(118, 'CreateQuery', 2, (s, devPtr) => {
    const qType = mem.arg(1), out = mem.arg(2);
    if (out) {
      const ptr = com.createObject('IDirect3DQuery9', { devPtr, qType, glQuery: null, lastVal: 1, active: false, pending: false }, 16);
      mem.w32(ptr + 4, qType >>> 0); // Stamp qType so WASM HLE routes OCCLUSION (9) to WebGL2!
      mem.w32(out, ptr);
    }
    return 0;
  });

  com.defineInterface('IDirect3DDevice9', devMethods);

  // ---- IDirect3D9 (17 slots) ----
  const gpuPresets = {
    pc0: { name: 'ATI Mobility Radeon X300 (WebGL2 WASM)', vendor: 0x1002, device: 0x3151 }, // PArith20 = 27.10 -> PC0 Low
    pc1: { name: 'NVIDIA GeForce 6600 GT (WebGL2 WASM)',   vendor: 0x10DE, device: 0x00F2 }, // PArith20 = 201.00 -> PC1 Medium
    pc2: { name: 'NVIDIA GeForce 7600 GT (WebGL2 WASM)',   vendor: 0x10DE, device: 0x0391 }, // PArith20 = 566.00 -> PC2 High
    pc3: { name: 'NVIDIA GeForce 9800 GX2 (WebGL2 WASM)',  vendor: 0x10DE, device: 0x0604 }, // PArith20 = 3890.00 -> PC3 Ultra
  };
  const gpu = gpuPresets[quality] || gpuPresets.pc2;
  const rw = (runtime.width || 1280) & ~1, rh = (runtime.height || 720) & ~1;
  // Expose the exact requested resolution first so TmForever.exe ALWAYS selects it without falling back
  const d3dModes = [[rw, rh]];
  for (const m of [
    [640, 480], [800, 600], [1024, 768],
    [1280, 720], [1280, 800], [1280, 960], [1280, 1024],
    [1366, 768], [1440, 900], [1512, 946],
    [1600, 900], [1600, 1200], [1680, 1050], [1728, 1080],
    [1920, 1080], [1920, 1200],
    [2560, 1080], [2560, 1440], [2560, 1600],
    [2880, 1800], [3024, 1890], [3440, 1440], [3456, 2160], [3840, 2160],
  ]) {
    if (m[0] <= rw && m[1] <= rh && !(m[0] === rw && m[1] === rh)) {
      d3dModes.push(m);
    }
  }
  com.defineInterface('IDirect3D9', [
    { name: 'QueryInterface', nArgs: 2, fn: (_, p) => { mem.w32(mem.arg(2), p); return 0; } },
    { name: 'AddRef', nArgs: 0, fn: (s) => ++s._refCount },
    { name: 'Release', nArgs: 0, fn: (s) => Math.max(0, --s._refCount) },
    { name: 'RegisterSoftwareDevice', nArgs: 1, fn: () => 0 },
    { name: 'GetAdapterCount', nArgs: 0, fn: () => 1 },
    { name: 'GetAdapterIdentifier', nArgs: 3, fn: () => {
      const p = mem.arg(3);
      mem.u8.fill(0, p, p + 1100);
      mem.writeCString(p + 0, 'webgl2d3d9.dll', 512);
      mem.writeCString(p + 512, gpu.name, 512);
      mem.writeCString(p + 1024, '\\\\.\\DISPLAY1', 32);
      mem.w32(p + 1056, 0x0006000E); // DriverVersion
      mem.w32(p + 1060, 0x000A23F0);
      mem.w32(p + 1064, gpu.vendor);
      mem.w32(p + 1068, gpu.device);
      mem.w32(p + 1072, 0);
      mem.w32(p + 1076, 1);
      return 0;
    }},
    { name: 'GetAdapterModeCount', nArgs: 2, fn: () => d3dModes.length },
    { name: 'EnumAdapterModes', nArgs: 4, fn: () => {
      const fmt = mem.arg(2), idx = mem.arg(3), out = mem.arg(4);
      const m = d3dModes[idx] || d3dModes[0];
      mem.w32(out, m[0]); mem.w32(out + 4, m[1]); mem.w32(out + 8, 60); mem.w32(out + 12, fmt || 22);
      return 0;
    }},
    { name: 'GetAdapterDisplayMode', nArgs: 2, fn: () => {
      const out = mem.arg(2);
      mem.w32(out, runtime.width || 800); mem.w32(out + 4, runtime.height || 600);
      mem.w32(out + 8, 60); mem.w32(out + 12, 22); // X8R8G8B8
      return 0;
    }},
    { name: 'CheckDeviceType', nArgs: 5, fn: () => 0 },
    { name: 'CheckDeviceFormat', nArgs: 6, fn: () => {
      const usage = mem.arg(4), rtype = mem.arg(5), fmt = mem.arg(6);
      // Reject volume textures (not implemented)
      if (rtype === 4) return 0x8876086A;
      // Reject vendor-specific depth FourCCs (INTZ/DF16/DF24/RAWZ) so TMNF uses clean NVIDIA D24S8 PCF hardware shadow maps!
      if (fmt === 0x5A544E49 || fmt === 0x36314644 || fmt === 0x34324644 || fmt === 0x5A574152) {
        return 0x8876086A;
      }
      // Allow D3DUSAGE_DEPTHSTENCIL textures for D24S8 (75), D24X8 (77), D16 (80) on 2D textures (native WebGL2 PCF shadows!)
      if ((usage & 2) && rtype === 3) {
        if (fmt === 75 || fmt === 77 || fmt === 80) return 0;
        return 0x8876086A;
      }
      if ((usage & 2) && rtype === 5) return 0x8876086A;
      // Floating-point render targets require EXT_color_buffer_float / half_float
      if ((usage & 1) && (fmt >= 111 && fmt <= 116)) {
        if (d3d.backend && !d3d.backend.supportsFloatRT) return 0x8876086A;
      }
      return 0;
    }},
    { name: 'CheckDeviceMultiSampleType', nArgs: 6, fn: () => {
      const ql = mem.arg(6); if (ql) mem.w32(ql, 1);
      return mem.arg(4) <= 1 ? 0 : 0x8876086A;
    }},
    { name: 'CheckDepthStencilMatch', nArgs: 5, fn: () => 0 },
    { name: 'CheckDeviceFormatConversion', nArgs: 4, fn: () => 0 },
    { name: 'GetDeviceCaps', nArgs: 3, fn: () => { writeD3DCaps9(mem, mem.arg(3), quality); return 0; } },
    { name: 'GetAdapterMonitor', nArgs: 1, fn: () => 0x00010001 },
    { name: 'CreateDevice', nArgs: 6, fn: (s, d3dPtr) => {
      const hwnd = mem.arg(3), pp = mem.arg(5), out = mem.arg(6);
      const w = mem.r32(pp) || runtime.width || 800;
      const h = mem.r32(pp + 4) || runtime.height || 600;
      // Zero shared linear-memory D3D9 fast-state mirror at D3D9_STATE_ADDR (0x01920000..0x01923100)
      mem.u8.fill(0, D3D9_STATE_ADDR, D3D9_STATE_ADDR + 0x3100);
      const sharedU32 = new Uint32Array(mem.buf, D3D9_STATE_ADDR, 16);
      const textures = new Uint32Array(mem.buf, D3D9_STATE_ADDR + 0x0040, 16);
      const streamsU32 = new Uint32Array(mem.buf, D3D9_STATE_ADDR + 0x0080, 48);
      const renderStates = new Uint32Array(mem.buf, D3D9_STATE_ADDR + 0x0140, 256);
      const samplerStates = new Uint32Array(mem.buf, D3D9_STATE_ADDR + 0x0540, 256);
      const vsConstF = new Float32Array(mem.buf, D3D9_STATE_ADDR + 0x0940, 256 * 4);
      const psConstF = new Float32Array(mem.buf, D3D9_STATE_ADDR + 0x1940, 224 * 4);
      const transformsF32 = new Float32Array(mem.buf, D3D9_STATE_ADDR + 0x2740, 16 * 16);
      const vsConstI = new Int32Array(mem.buf, D3D9_STATE_ADDR + 0x2B40, 16 * 4);
      const vsConstB = new Int32Array(mem.buf, D3D9_STATE_ADDR + 0x2C40, 16);
      const psConstB = new Int32Array(mem.buf, D3D9_STATE_ADDR + 0x2C80, 16);
      const texStageStates = new Uint32Array(mem.buf, D3D9_STATE_ADDR + 0x2CC0, 8 * 32);
      texStageStates.fill(0xFFFFFFFF);
      const viewportU32 = new Uint32Array(mem.buf, D3D9_STATE_ADDR + 0x30C0, 6);
      const viewportF32 = new Float32Array(mem.buf, D3D9_STATE_ADDR + 0x30C0, 6);
      // Default D3D9 render states & viewport
      renderStates[7] = 1;
      renderStates[14] = 1;
      renderStates[19] = 2; // D3DBLEND_ONE
      renderStates[20] = 1; // D3DBLEND_ZERO
      renderStates[22] = 3; // D3DCULL_CCW
      renderStates[23] = 4; // D3DCMP_LESSEQUAL
      renderStates[25] = 8; // D3DRS_ALPHAFUNC = D3DCMP_ALWAYS
      renderStates[56] = 8; // D3DRS_STENCILFUNC = D3DCMP_ALWAYS
      renderStates[58] = 0xFFFFFFFF; // STENCILMASK
      renderStates[59] = 0xFFFFFFFF; // STENCILWRITEMASK
      renderStates[60] = 0xFFFFFFFF; // TEXTUREFACTOR
      renderStates[168] = 0xF;       // COLORWRITEENABLE
      renderStates[171] = 1;         // D3DBLENDOP_ADD
      renderStates[193] = 0xFFFFFFFF;// BLENDFACTOR
      renderStates[207] = 2;         // SRCBLENDALPHA = ONE
      renderStates[208] = 1;         // DESTBLENDALPHA = ZERO
      renderStates[209] = 1;         // BLENDOPALPHA = ADD
      viewportU32[0] = 0; viewportU32[1] = 0; viewportU32[2] = w; viewportU32[3] = h;
      viewportF32[4] = 0; viewportF32[5] = 1;
      sharedU32[6] = 1;  // vsConstVer
      sharedU32[7] = 1;  // psConstVer
      sharedU32[9] = 1;  // vsConstIVer
      sharedU32[10] = 1; // vsConstBVer
      sharedU32[11] = 1; // psConstBVer
      sharedU32[12] = 1; // viewportVer
      sharedU32[13] = 0x1FF; // all state groups dirty initially
      const devState = {
        d3dPtr, hwnd, width: w, height: h,
        renderTargets: [0, 0, 0, 0],
        depthStencilPtr: 0,
        backBufferPtr: 0,
        viewportU32,
        viewportF32,
        scissorRect: { l: 0, t: 0, r: w, b: h },
        sharedU32,
        renderStates,
        renderStatesExtra: new Map(),
        texStageStates,
        texStageStatesExtra: new Map(),
        samplerStates,
        samplerStatesExtra: new Map(),
        transformsF32,
        transformsExtra: new Map(),
        _matView: transformsF32.subarray(0, 16),
        _matProj: transformsF32.subarray(16, 32),
        _matWorld: transformsF32.subarray(32, 48),
        textures,
        streamsU32,
        get vsPtr() { return sharedU32[1]; },
        set vsPtr(v) { sharedU32[1] = v >>> 0; },
        get psPtr() { return sharedU32[2]; },
        set psPtr(v) { sharedU32[2] = v >>> 0; },
        get vdeclPtr() { return sharedU32[3]; },
        set vdeclPtr(v) { sharedU32[3] = v >>> 0; },
        get fvf() { return sharedU32[4]; },
        set fvf(v) { sharedU32[4] = v >>> 0; },
        get ibPtr() { return sharedU32[5]; },
        set ibPtr(v) { sharedU32[5] = v >>> 0; },
        get vsConstVer() { return sharedU32[6]; },
        get psConstVer() { return sharedU32[7]; },
        get transformSetMask() { return sharedU32[8]; },
        get vsConstIVer() { return sharedU32[9]; },
        get vsConstBVer() { return sharedU32[10]; },
        get psConstBVer() { return sharedU32[11]; },
        vsConstF,
        psConstF,
        vsConstI,
        vsConstB,
        psConstI: new Int32Array(16 * 4),
        psConstIVer: 1,
        psConstB,
      };
      const devPtr = com.createObject('IDirect3DDevice9', devState);
      sharedU32[0] = devPtr >>> 0; // Activate in-WASM fast D3D9 state setters!
      devState.backBufferPtr = makeSurface(devPtr, w, h, 21, 1, 0, null, 0, 0, true);
      devState.depthStencilPtr = makeSurface(devPtr, w, h, 75, 2, 0, null, 0, 0, true);
      devState.renderTargets[0] = devState.backBufferPtr;
      d3d.device = devState;
      mem.w32(out, devPtr);
      log(`[D3D9] CreateDevice(${w}x${h}) -> 0x${devPtr.toString(16)}`);
      return 0;
    }},
  ]);

  thunks.register('d3d9.dll', 'Direct3DCreate9', () => {
    const sdkVer = mem.arg(0);
    const ptr = com.createObject('IDirect3D9', { sdkVer });
    log(`[D3D9] Direct3DCreate9(sdk=${sdkVer}) -> 0x${ptr.toString(16)}`);
    mem.retStdcall(ptr, 1);
  }, 1);

  thunks.register('d3d9.dll', 'D3DPERF_SetOptions', () => {
    mem.retStdcall(0, 1);
  }, 1);

  // Fast-path HLE overrides for CPU-heavy D3DX9 surface copy/filter functions
  // (keeps D3DXCompileShader, D3DXAssembleShader, D3DXGetShader* running natively in d3dx9_30.dll!)
  function storeRgbaOnSurface(surf, rgba) {
    surf.rgba = rgba;
    surf.dirty = true;
    // Populate guest bufPtr only for uncompressed BGRA surfaces so CPU readbacks see real pixels
    // without wasting guest heap memory on DXT/compressed textures.
    if (surf.format === 21 || surf.format === 22) {
      if (!surf.bufPtr) {
        surf.pitch = surfaceRowPitch(surf.width, surf.format);
        surf.byteSize = Math.max(16, surfaceByteSize(surf.width, surf.height, surf.format));
        surf.bufPtr = mem.heapAlloc(surf.byteSize, true);
      }
      for (let i = 0; i < surf.width * surf.height; i++) {
        const si = i * 4, di = surf.bufPtr + i * 4;
        mem.u8[di + 0] = rgba[si + 2];
        mem.u8[di + 1] = rgba[si + 1];
        mem.u8[di + 2] = rgba[si + 0];
        mem.u8[di + 3] = rgba[si + 3];
      }
    }
    if (surf.ownerTex) {
      surf.ownerTex.dirty = true;
      markDirty(16);
    }
  }

  thunks.register('d3dx9_30.dll', 'D3DXLoadSurfaceFromMemory', () => {
    // (pDestSurface, pDestPalette, pDestRect, pSrcMemory, SrcFormat, SrcPitch, pSrcPalette, pSrcRect, Filter, ColorKey)
    const dstSurf = com.get(mem.arg(0));
    const srcPtr = mem.arg(3), srcFmt = mem.arg(4), srcPitch = mem.arg(5), srcRectPtr = mem.arg(7);
    if (dstSurf && srcPtr && srcRectPtr) {
      const l = mem.ri32(srcRectPtr), t = mem.ri32(srcRectPtr + 4);
      const r = mem.ri32(srcRectPtr + 8), b = mem.ri32(srcRectPtr + 12);
      const sw = Math.max(1, r - l), sh = Math.max(1, b - t);
      const rgba = decodeSurfaceToRGBA(mem.u8, srcPtr, sw, sh, srcPitch, srcFmt);
      const resized = resampleRGBA(rgba, sw, sh, dstSurf.width, dstSurf.height);
      storeRgbaOnSurface(dstSurf, resized);
    }
    mem.retStdcall(0, 10);
  }, 10);

  thunks.register('d3dx9_30.dll', 'D3DXLoadSurfaceFromSurface', () => {
    // (pDestSurface, pDestPalette, pDestRect, pSrcSurface, pSrcPalette, pSrcRect, Filter, ColorKey)
    const dstSurf = com.get(mem.arg(0)), srcSurf = com.get(mem.arg(3));
    if (dstSurf && srcSurf) {
      let srcRgba = srcSurf.rgba;
      if (!srcRgba && srcSurf.bufPtr) {
        srcRgba = decodeSurfaceToRGBA(mem.u8, srcSurf.bufPtr, srcSurf.width, srcSurf.height, srcSurf.pitch, srcSurf.format);
      }
      if (srcRgba) {
        storeRgbaOnSurface(dstSurf, resampleRGBA(srcRgba, srcSurf.width, srcSurf.height, dstSurf.width, dstSurf.height));
      }
    }
    mem.retStdcall(0, 8);
  }, 8);

  thunks.register('d3dx9_30.dll', 'D3DXFilterTexture', () => {
    // (pBaseTexture, pPalette, SrcLevel, Filter) — progressive 2x2 box-filter mipmap chain!
    const tex = com.get(mem.arg(0));
    if (tex && tex.levels && tex.levels.length > 1) {
      const baseSurf = com.get(tex.levels[0]);
      let prevRgba = baseSurf?.rgba || (baseSurf?.bufPtr ? decodeSurfaceToRGBA(mem.u8, baseSurf.bufPtr, baseSurf.width, baseSurf.height, baseSurf.pitch, baseSurf.format) : null);
      let prevW = baseSurf?.width || 0;
      let prevH = baseSurf?.height || 0;
      if (prevRgba) {
        for (let i = 1; i < tex.levels.length; i++) {
          const s = com.get(tex.levels[i]);
          if (s) {
            const nextRgba = resampleRGBA(prevRgba, prevW, prevH, s.width, s.height);
            s.rgba = nextRgba;
            s.dirty = true;
            prevRgba = nextRgba;
            prevW = s.width;
            prevH = s.height;
          }
        }
        tex.dirty = true;
        markDirty(16);
      }
    }
    mem.retStdcall(0, 4);
  }, 4);
}
