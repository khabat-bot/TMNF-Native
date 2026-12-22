import {
  GuestMemory, MEM_PAGES, MEM_SIZE, STACK_TOP, HOST_RETURN_ADDR,
  STOP_LIMIT, STOP_THUNK, STOP_UNIMPL, STOP_HLT, STOP_FAULT, STOP_INT3, STOP_RET_HOST, STOP_YIELD,
} from './memory.js';
import { ThunkRegistry, SymbolMap, loadPE } from './pe_loader.js';
import { ComFactory } from './com.js';
import { registerWin32 } from './win32.js';
import { registerDInput8 } from './dinput8.js';
import { registerOpenAL } from './openal.js';
import { registerD3D9 } from './d3d9.js';
import { registerNetworking } from './net_win32.js';
import { installFastHleHooks } from './hle_fast.js';
import { DynamicX86Jit } from './x86_jit.js';

export class TmWasmRuntime {
  constructor(options = {}) {
    this.options = options;
    this.width = options.width || 800;
    this.height = options.height || 600;
    this.log = options.log || ((msg) => console.log(msg));
    this.vfs = options.vfs;
    this.renderer = options.renderer || null;

    this.wasmMemory = new WebAssembly.Memory({ initial: MEM_PAGES, maximum: MEM_PAGES });
    this.mem = new GuestMemory(this.wasmMemory);
    this.thunks = new ThunkRegistry();
    this.com = new ComFactory(this.mem, this.thunks);
    this.symbols = new SymbolMap();
    this.dllImages = new Map();
    this.mainImage = null;
    this.wasmCore = null;
    this.jit = new DynamicX86Jit(this);
    if (options.jit === false) this.jit.enabled = false;
    this.thunkHitCounts = new Map();
    this.unimplementedThunks = new Set();
    this._inCallbackDepth = 0;
    this._perfBase = (typeof performance !== 'undefined' ? performance.now() : Date.now());
    this.inputLatency = {
      pendingHwTs: 0,
      pendingJsTs: 0,
      pendingGameTs: 0,
      hwToJsMs: 0,
      jsToGameMs: 0,
      gameToPresentMs: 0,
      totalMs: 0,
      avgTotalMs: 0,
      maxTotalMs: 0,
      samples: 0,
    };
  }

  // Single unified monotonic millisecond clock shared by QPC, GetTickCount, timeGetTime, PeekMessage & DirectInput!
  nowMs() {
    const now = (typeof performance !== 'undefined' ? performance.now() : Date.now());
    const d = now - this._perfBase;
    return (d > 0 ? Math.floor(d) : 0) >>> 0;
  }

  async init(coreWasmBytes, exeBytes, extra = {}) {
    const imports = {
      env: {
        memory: this.wasmMemory,
        js_sin: Math.sin,
        js_cos: Math.cos,
        js_tan: Math.tan,
        js_atan2: Math.atan2,
        js_pow: Math.pow,
        js_log2: Math.log2,
        js_fmod: (x, y) => x % y,
        js_now: () => (typeof performance !== 'undefined' ? performance.now() : Date.now()) - this._perfBase,
        js_dispatch_thunk: () => {
          this._dispatchThunk();
          if (this._inCallbackDepth > 0) return this.win32.exited ? 1 : 0;
          return (this.win32.shouldYield || this.win32.exited) ? 1 : 0;
        },
      },
    };
    const { instance } = await WebAssembly.instantiate(coreWasmBytes, imports);
    this.wasmCore = instance.exports;
    this.mem.setSlabCore(this.wasmCore);
    this.wasmCore.x86_init(MEM_SIZE);

    if (extra.mapText) {
      this.symbols.parseMapText(extra.mapText);
    }

    // Register all HLE subsystems
    registerWin32(this);
    registerNetworking(this);
    registerDInput8(this);
    registerOpenAL(this);
    registerD3D9(this);

    // Load native d3dx9_30.dll relocated to 0x01000000 if provided
    if (extra.d3dx9Bytes) {
      const d3dx = loadPE(this.mem, extra.d3dx9Bytes, this.thunks, {
        name: 'd3dx9_30.dll',
        forceBase: 0x01000000,
      });
      this.dllImages.set('d3dx9_30.dll', d3dx);
      this.win32.loadedModules.set('d3dx9_30.dll', d3dx.imageBase);
      this.win32.moduleHandleToName.set(d3dx.imageBase, 'd3dx9_30.dll');
      this.log(`[PE] Loaded d3dx9_30.dll at 0x${d3dx.imageBase.toString(16)} (${d3dx.exportsByName.size} exports)`);
    }

    // Load TmForever.exe at its exact preferred ImageBase 0x00400000
    this.mainImage = loadPE(this.mem, exeBytes, this.thunks, {
      name: 'TmForever.exe',
      resolveDllExport: (dll, func) => {
        // Allow explicit fast-path HLE overrides (e.g. D3DXLoadSurfaceFromMemory)
        const hleOverride = this.thunks.lookupAddr(dll, func);
        if (hleOverride) return hleOverride;
        const img = this.dllImages.get(dll.toLowerCase());
        if (!img) return 0;
        return img.exportsByName.get(func) || 0;
      },
    });
    this.log(`[PE] Loaded TmForever.exe at 0x${this.mainImage.imageBase.toString(16)}, entry=0x${this.mainImage.entryPoint.toString(16)} (${this.symbols.resolve(this.mainImage.entryPoint)}), ${this.mainImage.imports.length} imports`);

    // Initialize TEB, PEB, and main stack
    this.mem.initTebPeb(this.mainImage.imageBase);
    this.mem.esp = STACK_TOP;
    this.mem.ebp = STACK_TOP;
    this.mem.push32(HOST_RETURN_ADDR);

    // Run d3dx9_30.dll DllMain(hInst, DLL_PROCESS_ATTACH=1, 0) if loaded
    const d3dx = this.dllImages.get('d3dx9_30.dll');
    if (d3dx && d3dx.entryPoint) {
      this.log(`[PE] Running d3dx9_30.dll DllMain at 0x${d3dx.entryPoint.toString(16)}...`);
      const ok = this.callX86(d3dx.entryPoint, [d3dx.imageBase, 1, 0]);
      this.log(`[PE] d3dx9_30.dll DllMain returned ${ok}`);
    }

    // Install native JS HLE accelerators for hot pure-C loops (_crc32, _lzo1x_decompress_safe)
    installFastHleHooks(this);

    // Index optional symbol map boundaries for the clean-room dynamic x86->WASM JIT
    this.jit.indexSymbolBoundaries();
    if (!this.jit.enabled) this.wasmCore.x86_set_recomp(0);

    // Set EIP to TmForever.exe entry point
    this.mem.eip = this.mainImage.entryPoint;
  }

  // Fast browser boot directly from pre-compiled tmforever_image.wasm + tmforever_meta.json
  async initFromWasmImage(coreWasmBytes, imageWasmBytes, meta) {
    const imports = {
      env: {
        memory: this.wasmMemory,
        js_sin: Math.sin,
        js_cos: Math.cos,
        js_tan: Math.tan,
        js_atan2: Math.atan2,
        js_pow: Math.pow,
        js_log2: Math.log2,
        js_fmod: (x, y) => x % y,
        js_now: () => (typeof performance !== 'undefined' ? performance.now() : Date.now()) - this._perfBase,
        js_dispatch_thunk: () => {
          this._dispatchThunk();
          if (this._inCallbackDepth > 0) return this.win32.exited ? 1 : 0;
          return (this.win32.shouldYield || this.win32.exited) ? 1 : 0;
        },
      },
    };
    const { instance } = await WebAssembly.instantiate(coreWasmBytes, imports);
    this.wasmCore = instance.exports;
    this.mem.setSlabCore(this.wasmCore);
    this.wasmCore.x86_init(MEM_SIZE);

    // Instantiating tmforever_image.wasm executes its active WASM data segments,
    // mapping TmForever.exe (0x400000) and relocated d3dx9_30.dll (0x1000000) directly into linear memory!
    await WebAssembly.instantiate(imageWasmBytes, { env: { memory: this.wasmMemory } });

    registerWin32(this);
    registerNetworking(this);
    registerDInput8(this);
    registerOpenAL(this);
    registerD3D9(this);

    const d3dxExports = new Map(Object.entries(meta.d3dx9.exports));
    const d3dxImg = {
      name: 'd3dx9_30.dll',
      imageBase: meta.d3dx9.imageBase,
      sizeOfImage: meta.d3dx9.sizeOfImage,
      entryPoint: meta.d3dx9.entryPoint,
      exportsByName: d3dxExports,
      imports: meta.d3dx9.imports,
    };
    this.dllImages.set('d3dx9_30.dll', d3dxImg);
    this.win32.loadedModules.set('d3dx9_30.dll', d3dxImg.imageBase);
    this.win32.moduleHandleToName.set(d3dxImg.imageBase, 'd3dx9_30.dll');

    // Patch d3dx9_30.dll IAT
    for (const imp of meta.d3dx9.imports) {
      const addr = this.thunks.register(imp.dll, imp.name, null, 0);
      this.mem.w32(imp.iatAddr, addr);
    }

    // Patch TmForever.exe IAT (HLE overrides first, then real d3dx9_30.dll exports, then Win32 thunks)
    for (const imp of meta.exe.imports) {
      let addr = this.thunks.lookupAddr(imp.dll, imp.name);
      if (!addr && imp.dll.toLowerCase() === 'd3dx9_30.dll') {
        addr = d3dxExports.get(imp.name) || 0;
      }
      if (!addr) {
        addr = this.thunks.register(imp.dll, imp.name, null, 0);
      }
      this.mem.w32(imp.iatAddr, addr);
    }

    this.mainImage = {
      name: 'TmForever.exe',
      imageBase: meta.exe.imageBase,
      sizeOfImage: meta.exe.sizeOfImage,
      entryPoint: meta.exe.entryPoint,
      imports: meta.exe.imports,
    };

    this.mem.initTebPeb(this.mainImage.imageBase);
    this.mem.esp = STACK_TOP;
    this.mem.ebp = STACK_TOP;
    this.mem.push32(HOST_RETURN_ADDR);

    this.callX86(d3dxImg.entryPoint, [d3dxImg.imageBase, 1, 0]);
    installFastHleHooks(this);
    this.mem.eip = this.mainImage.entryPoint;
    this.log(`[WASM] Mounted tmforever_image.wasm (${meta.exe.imports.length} imports, ${d3dxExports.size} d3dx9 exports)`);
  }

  // Re-entrant guest call from host (e.g., DllMain, WndProc, _initterm)
  callX86(addr, args = [], maxCycles = 50000000) {
    const savedEip = this.mem.eip;
    const savedEsp = this.mem.esp;
    const savedEbp = this.mem.ebp;
    const savedEax = this.mem.eax;
    const savedEbx = this.mem.ebx;
    const savedEcx = this.mem.ecx;
    const savedEdx = this.mem.edx;
    const savedEsi = this.mem.esi;
    const savedEdi = this.mem.edi;
    const savedEflags = this.mem.eflags;
    const savedStopReason = this.mem.stopReason;
    const fsBase = this.mem.fsBase;
    const savedSeh = fsBase ? this.mem.r32(fsBase) : 0;

    // Push stdcall args right-to-left, then HOST_RETURN_ADDR
    for (let i = args.length - 1; i >= 0; i--) {
      this.mem.push32(args[i]);
    }
    this.mem.push32(HOST_RETURN_ADDR);
    this.mem.eip = addr >>> 0;

    let remaining = maxCycles;
    let completed = false;
    this._inCallbackDepth++;
    try {
      while (remaining > 0) {
        const batch = Math.min(remaining, 5000000);
        const before = this.mem.insnCount;
        const reason = this.wasmCore.x86_run(batch);
        const ran = Math.max(1, this.mem.insnCount - before);
        remaining -= ran;
        if (reason === STOP_RET_HOST) {
          completed = true;
          break;
        } else if (reason === STOP_THUNK) {
          this._dispatchThunk();
        } else if (reason === STOP_LIMIT || reason === STOP_YIELD) {
          if (this.win32.exited) break;
          continue;
        } else {
          this._logStopError(reason);
          break;
        }
      }
    } finally {
      this._inCallbackDepth--;
    }

    if (!completed) {
      this.log(`[callX86] Warning: callback 0x${(addr >>> 0).toString(16)} did not return cleanly (remaining=${remaining}, eip=0x${(this.mem.eip >>> 0).toString(16)})`);
      if (fsBase) this.mem.w32(fsBase, savedSeh);
    }

    const retVal = this.mem.eax;
    this.mem.eip = savedEip;
    this.mem.esp = savedEsp;
    this.mem.ebp = savedEbp;
    this.mem.eax = savedEax;
    this.mem.ebx = savedEbx;
    this.mem.ecx = savedEcx;
    this.mem.edx = savedEdx;
    this.mem.esi = savedEsi;
    this.mem.edi = savedEdi;
    this.mem.eflags = savedEflags;
    this.mem.stopReason = savedStopReason;
    return retVal;
  }

  _dispatchThunk() {
    const id = this.mem.thunkId;
    const entry = this.thunks.get(id);
    if (!entry) {
      throw new Error(`Invalid thunk ID ${id} at EIP=0x${this.mem.eip.toString(16)}`);
    }
    entry.hits = (entry.hits || 0) + 1;
    if (entry.fn) {
      entry.fn();
    } else {
      const key = entry._key || (entry._key = `${entry.dll}!${entry.name}`);
      if (!this.unimplementedThunks.has(key)) {
        this.unimplementedThunks.add(key);
        const caller = this.mem.r32(this.mem.esp);
        this.log(`[UNIMPL THUNK] ${key} called from 0x${caller.toString(16)} (${this.symbols.resolve(caller)})`);
      }
      this.mem.retStdcall(0, entry.nArgs || 0);
    }
  }

  _logStopError(reason) {
    const eip = this.mem.eip;
    const sym = this.symbols.resolve(eip);
    const bytes = [];
    for (let i = 0; i < 16 && eip + i < MEM_SIZE; i++) {
      bytes.push(this.mem.r8(eip + i).toString(16).padStart(2, '0'));
    }
    if (reason === STOP_UNIMPL) {
      this.log(`[CPU STOP_UNIMPL] EIP=0x${eip.toString(16)} (${sym}) op=0x${this.mem.unimplOpcode.toString(16)} pfx=${this.mem.unimplPrefix} bytes=[${bytes.join(' ')}]`);
    } else if (reason === STOP_FAULT) {
      this.log(`[CPU STOP_FAULT] EIP=0x${eip.toString(16)} (${sym}) faultAddr=0x${this.mem.faultAddr.toString(16)} bytes=[${bytes.join(' ')}]`);
    } else {
      this.log(`[CPU STOP reason=${reason}] EIP=0x${eip.toString(16)} (${sym})`);
    }
    this.log(`  EAX=0x${this.mem.eax.toString(16)} ECX=0x${this.mem.ecx.toString(16)} EDX=0x${this.mem.edx.toString(16)} EBX=0x${this.mem.ebx.toString(16)}`);
    this.log(`  ESP=0x${this.mem.esp.toString(16)} EBP=0x${this.mem.ebp.toString(16)} ESI=0x${this.mem.esi.toString(16)} EDI=0x${this.mem.edi.toString(16)} EFLAGS=0x${this.mem.eflags.toString(16)}`);
    // Print top 8 stack dwords
    const stack = [];
    for (let i = 0; i < 8; i++) {
      const v = this.mem.r32(this.mem.esp + i * 4);
      stack.push(`0x${v.toString(16)}(${this.symbols.resolve(v)})`);
    }
    this.log(`  STACK: ${stack.join(', ')}`);
  }

  // Run up to maxSteps instructions (or until Present/Sleep yield or error)
  stepFrame(maxSteps = 5000000) {
    this.net?.pumpCallbacks();
    const jit = this.jit && this.jit.enabled ? this.jit : null;
    const jitPending = jit && this.wasmCore.x86_jit_pending;
    if (jit) {
      jit.compileHotFast(128);
    }
    this.win32.shouldYield = false;
    let remaining = maxSteps;
    while (remaining > 0 && !this.win32.shouldYield && !this.win32.exited) {
      // Mid-step JIT flush: when hot functions accumulate during a long burst
      // (boot or track loading), run in 2M-insn slices so newly hot code is
      // compiled immediately instead of running tens of millions of insns interpreted.
      const slice = (jitPending && (jitPending() > 0 || jit.totalFunctions < 2500))
        ? Math.min(remaining, 2000000)
        : remaining;
      const before = this.mem.insnCount;
      const reason = this.wasmCore.x86_run(slice);
      const ran = Math.max(1, this.mem.insnCount - before);
      remaining -= ran;

      if (reason === STOP_YIELD) {
        break;
      } else if (reason === STOP_THUNK) {
        this._dispatchThunk();
      } else if (reason === STOP_LIMIT) {
        if (jitPending && jitPending() > 0) {
          jit.compileHotFast(128);
        }
        continue;
      } else if (reason === STOP_RET_HOST) {
        this.win32.exited = true;
        return { status: 'exited', exitCode: this.win32.exitCode };
      } else {
        this._logStopError(reason);
        return { status: 'error', reason, eip: this.mem.eip };
      }
    }
    if (jitPending && jitPending() > 0) {
      jit.compileHotFast(128);
    }
    return { status: this.win32.exited ? 'exited' : 'running', insnCount: this.mem.insnCount };
  }
}
