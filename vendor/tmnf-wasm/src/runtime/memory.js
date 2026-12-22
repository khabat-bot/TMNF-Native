// Shared 1 GB WebAssembly linear memory manager + Win32 heap + CPUState view
export const MEM_SIZE = 1024 * 1024 * 1024; // 1024 MB (16384 pages)
export const MEM_PAGES = MEM_SIZE / 65536;

export const TEB_ADDR = 0x00010000;
export const PEB_ADDR = 0x00012000;
export const CPU_STATE_ADDR = 0x00020000;
export const STACK_BASE = 0x00100000;
export const STACK_TOP = 0x003FF000;
export const THUNK_BASE = 0x01800000;
export const THUNK_STRIDE = 8;
export const D3D9_STATE_ADDR = 0x01920000;
export const HOST_RETURN_ADDR = 0x019FFFF0;
export const SLAB_START = 0x02000000;
export const SLAB_END = 0x06000000;
export const HEAP_START = 0x06000000;
export const HEAP_END = MEM_SIZE - 0x00100000;

export const STOP_LIMIT = 0;
export const STOP_THUNK = 1;
export const STOP_UNIMPL = 2;
export const STOP_HLT = 3;
export const STOP_FAULT = 4;
export const STOP_INT3 = 5;
export const STOP_RET_HOST = 6;
export const STOP_YIELD = 7;

export class GuestMemory {
  constructor(wasmMemory) {
    this.memory = wasmMemory;
    this.buf = wasmMemory.buffer;
    this.u8 = new Uint8Array(this.buf);
    this.u16 = new Uint16Array(this.buf);
    this.u32 = new Uint32Array(this.buf);
    this.i32 = new Int32Array(this.buf);
    this.f32 = new Float32Array(this.buf);
    this.f64 = new Float64Array(this.buf);
    this.dv = new DataView(this.buf);

    // Simple free-list + bump heap allocator (fast, supports realloc/free/size + large block reuse)
    this.slabCore = null;
    this.heapPtr = HEAP_START;
    this.allocSizes = new Map(); // ptr -> allocSize
    this.freeLists = new Map();  // sizeClass -> [ptr, ...]
    this.largeFreeBlocks = [];   // sorted [{ ptr, size }] for blocks > 64KB

    // VirtualAlloc region allocator from top of heap downward (with full coalescing free-list)
    this.virtPtr = HEAP_END;
    this.virtAllocs = new Map(); // base -> size
    this.virtFreeBlocks = [];    // sorted [{ base, size }] (64KB aligned)
  }

  // ---- CPUState accessors (matching src/wasm/x86_core.h) ----
  get eax() { return this.u32[(CPU_STATE_ADDR + 0) >> 2]; }
  set eax(v) { this.u32[(CPU_STATE_ADDR + 0) >> 2] = v >>> 0; }
  get ecx() { return this.u32[(CPU_STATE_ADDR + 4) >> 2]; }
  set ecx(v) { this.u32[(CPU_STATE_ADDR + 4) >> 2] = v >>> 0; }
  get edx() { return this.u32[(CPU_STATE_ADDR + 8) >> 2]; }
  set edx(v) { this.u32[(CPU_STATE_ADDR + 8) >> 2] = v >>> 0; }
  get ebx() { return this.u32[(CPU_STATE_ADDR + 12) >> 2]; }
  set ebx(v) { this.u32[(CPU_STATE_ADDR + 12) >> 2] = v >>> 0; }
  get esp() { return this.u32[(CPU_STATE_ADDR + 16) >> 2]; }
  set esp(v) { this.u32[(CPU_STATE_ADDR + 16) >> 2] = v >>> 0; }
  get ebp() { return this.u32[(CPU_STATE_ADDR + 20) >> 2]; }
  set ebp(v) { this.u32[(CPU_STATE_ADDR + 20) >> 2] = v >>> 0; }
  get esi() { return this.u32[(CPU_STATE_ADDR + 24) >> 2]; }
  set esi(v) { this.u32[(CPU_STATE_ADDR + 24) >> 2] = v >>> 0; }
  get edi() { return this.u32[(CPU_STATE_ADDR + 28) >> 2]; }
  set edi(v) { this.u32[(CPU_STATE_ADDR + 28) >> 2] = v >>> 0; }
  get eip() { return this.u32[(CPU_STATE_ADDR + 32) >> 2]; }
  set eip(v) { this.u32[(CPU_STATE_ADDR + 32) >> 2] = v >>> 0; }
  get eflags() { return this.u32[(CPU_STATE_ADDR + 36) >> 2]; }
  set eflags(v) { this.u32[(CPU_STATE_ADDR + 36) >> 2] = v >>> 0; }
  get fsBase() { return this.u32[(CPU_STATE_ADDR + 40) >> 2]; }
  set fsBase(v) { this.u32[(CPU_STATE_ADDR + 40) >> 2] = v >>> 0; }

  get stopReason() { return this.u32[(CPU_STATE_ADDR + 48) >> 2]; }
  set stopReason(v) { this.u32[(CPU_STATE_ADDR + 48) >> 2] = v >>> 0; }
  get thunkId() { return this.u32[(CPU_STATE_ADDR + 52) >> 2]; }
  get faultAddr() { return this.u32[(CPU_STATE_ADDR + 56) >> 2]; }
  get unimplOpcode() { return this.u32[(CPU_STATE_ADDR + 60) >> 2]; }
  get insnCount() { return Number(this.dv.getBigUint64(CPU_STATE_ADDR + 64, true)); }
  get unimplEip() { return this.u32[(CPU_STATE_ADDR + 364) >> 2]; }
  get unimplPrefix() { return this.u32[(CPU_STATE_ADDR + 368) >> 2]; }

  // ---- Raw memory reads/writes ----
  r8(addr) { return this.u8[addr >>> 0]; }
  w8(addr, v) { this.u8[addr >>> 0] = v & 0xFF; }
  r16(addr) { return this.dv.getUint16(addr >>> 0, true); }
  w16(addr, v) { this.dv.setUint16(addr >>> 0, v & 0xFFFF, true); }
  r32(addr) { return this.dv.getUint32(addr >>> 0, true); }
  ri32(addr) { return this.dv.getInt32(addr >>> 0, true); }
  w32(addr, v) { this.dv.setUint32(addr >>> 0, v >>> 0, true); }
  rf32(addr) { return this.dv.getFloat32(addr >>> 0, true); }
  wf32(addr, v) { this.dv.setFloat32(addr >>> 0, v, true); }
  r64(addr) { return this.dv.getBigUint64(addr >>> 0, true); }
  w64(addr, v) { this.dv.setBigUint64(addr >>> 0, BigInt(v), true); }

  push32(v) {
    const sp = (this.esp - 4) >>> 0;
    this.esp = sp;
    this.w32(sp, v);
  }
  pop32() {
    const sp = this.esp;
    const v = this.r32(sp);
    this.esp = (sp + 4) >>> 0;
    return v;
  }

  // Read stack arguments for stdcall/cdecl: arg(0) is first param after return address
  arg(i) {
    return this.r32((this.esp + 4 + i * 4) >>> 0);
  }
  argI32(i) {
    return this.ri32((this.esp + 4 + i * 4) >>> 0);
  }
  argF32(i) {
    return this.rf32((this.esp + 4 + i * 4) >>> 0);
  }
  argF64(byteOff = 0) {
    return this.dv.getFloat64((this.esp + 4 + byteOff) >>> 0, true);
  }

  // x87 FPU stack accessors (matching x86_core.h: fpu_st[8] at +80, fpu_top at +144)
  get fpuTop() { return this.u32[(CPU_STATE_ADDR + 144) >> 2]; }
  set fpuTop(v) { this.u32[(CPU_STATE_ADDR + 144) >> 2] = v & 7; }
  fpuGet(i = 0) {
    const idx = (this.fpuTop + i) & 7;
    return this.dv.getFloat64(CPU_STATE_ADDR + 80 + idx * 8, true);
  }
  fpuSet(i, v) {
    const idx = (this.fpuTop + i) & 7;
    this.dv.setFloat64(CPU_STATE_ADDR + 80 + idx * 8, v, true);
  }
  fpuPush(v) {
    const top = (this.fpuTop - 1) & 7;
    this.fpuTop = top;
    this.dv.setFloat64(CPU_STATE_ADDR + 80 + top * 8, v, true);
  }
  fpuPop() {
    const top = this.fpuTop;
    const v = this.dv.getFloat64(CPU_STATE_ADDR + 80 + top * 8, true);
    this.fpuTop = (top + 1) & 7;
    return v;
  }

  // Return from stdcall (pop retAddr + nArgs*4) or cdecl (nArgs = 0)
  retStdcall(retVal, nArgs) {
    const retAddr = this.r32(this.esp);
    this.eax = retVal >>> 0;
    this.esp = (this.esp + 4 + nArgs * 4) >>> 0;
    this.eip = retAddr;
  }

  // ---- String helpers ----
  readCString(addr, maxLen = 4096) {
    addr >>>= 0;
    if (addr < 0x1000 || addr >= MEM_SIZE) return '';
    let end = addr;
    const limit = Math.min(addr + maxLen, MEM_SIZE);
    while (end < limit && this.u8[end] !== 0) end++;
    let s = '';
    for (let i = addr; i < end; i++) s += String.fromCharCode(this.u8[i]);
    return s;
  }

  readWString(addr, maxChars = 4096) {
    addr >>>= 0;
    if (addr < 0x1000 || addr >= MEM_SIZE) return '';
    let s = '';
    for (let i = 0; i < maxChars && addr + i * 2 + 1 < MEM_SIZE; i++) {
      const ch = this.r16(addr + i * 2);
      if (ch === 0) break;
      s += String.fromCharCode(ch);
    }
    return s;
  }

  readWStringLen(addr, charLen) {
    addr >>>= 0;
    if (addr < 0x1000 || addr >= MEM_SIZE) return '';
    let s = '';
    for (let i = 0; i < charLen && addr + i * 2 + 1 < MEM_SIZE; i++) {
      s += String.fromCharCode(this.r16(addr + i * 2));
    }
    return s;
  }

  writeCString(addr, str, maxBytes = 0x7FFFFFFF) {
    addr >>>= 0;
    const n = Math.min(str.length, maxBytes - 1);
    for (let i = 0; i < n; i++) this.u8[addr + i] = str.charCodeAt(i) & 0xFF;
    if (maxBytes > 0) this.u8[addr + Math.max(0, n)] = 0;
    return n;
  }

  writeWString(addr, str, maxChars = 0x7FFFFFFF) {
    addr >>>= 0;
    const n = Math.min(str.length, maxChars - 1);
    for (let i = 0; i < n; i++) this.w16(addr + i * 2, str.charCodeAt(i));
    if (maxChars > 0) this.w16(addr + Math.max(0, n) * 2, 0);
    return n;
  }

  allocCString(str) {
    const p = this.heapAlloc(str.length + 1, true);
    this.writeCString(p, str);
    return p;
  }

  allocWString(str) {
    const p = this.heapAlloc((str.length + 1) * 2, true);
    this.writeWString(p, str);
    return p;
  }

  _insertLargeFree(ptr, sz) {
    const blocks = this.largeFreeBlocks;
    let i = 0;
    while (i < blocks.length && blocks[i].ptr < ptr) i++;
    blocks.splice(i, 0, { ptr, size: sz });
    if (i + 1 < blocks.length && blocks[i].ptr + blocks[i].size === blocks[i + 1].ptr) {
      blocks[i].size += blocks[i + 1].size;
      blocks.splice(i + 1, 1);
    }
    if (i > 0 && blocks[i - 1].ptr + blocks[i - 1].size === blocks[i].ptr) {
      blocks[i - 1].size += blocks[i].size;
      blocks.splice(i, 1);
      i--;
    }
    // Trim top of heap if free block touches heapPtr
    const last = blocks[blocks.length - 1];
    if (last && last.ptr + last.size === this.heapPtr) {
      this.heapPtr = last.ptr;
      blocks.pop();
    }
  }

  _reclaimFreeLists() {
    let reclaimed = 0;
    for (const [sz, list] of this.freeLists.entries()) {
      while (list.length > 0) {
        this._insertLargeFree(list.pop(), sz);
        reclaimed += sz;
      }
    }
    return reclaimed;
  }

  _allocFromLargeFree(size, zero) {
    if (this.largeFreeBlocks.length === 0) return 0;
    let bestIdx = -1, bestSize = Infinity;
    for (let i = 0; i < this.largeFreeBlocks.length; i++) {
      const b = this.largeFreeBlocks[i];
      if (b.size >= size && b.size < bestSize) {
        bestIdx = i;
        bestSize = b.size;
        if (bestSize === size) break;
      }
    }
    if (bestIdx === -1) return 0;
    const b = this.largeFreeBlocks[bestIdx];
    const ptr = b.ptr;
    if (b.size - size >= 16384) {
      b.ptr += size;
      b.size -= size;
    } else {
      size = b.size;
      this.largeFreeBlocks.splice(bestIdx, 1);
    }
    if (zero) this.u8.fill(0, ptr, ptr + size);
    this.allocSizes.set(ptr, size);
    return ptr;
  }

  // ---- Heap & VirtualAlloc ----
  heapAlloc(size, zero = false) {
    size = Math.max(16, (size + 15) & ~15);
    // Try power-of-2 bucket for small reusable blocks (<= 16 KB)
    if (size <= 16384) {
      let bucket = 16;
      while (bucket < size) bucket <<= 1;
      const list = this.freeLists.get(bucket);
      if (list && list.length > 0) {
        const ptr = list.pop();
        if (zero) this.u8.fill(0, ptr, ptr + bucket);
        this.allocSizes.set(ptr, bucket);
        return ptr;
      }
      size = bucket;
    } else {
      const reused = this._allocFromLargeFree(size, zero);
      if (reused) return reused;
    }
    let ptr = (this.heapPtr + 15) & ~15;
    if (ptr + size > this.virtPtr) {
      // Emergency defragmentation: coalesce all small freeLists into largeFreeBlocks & trim heapPtr
      if (this._reclaimFreeLists() > 0) {
        const reused = this._allocFromLargeFree(size, zero);
        if (reused) return reused;
        ptr = (this.heapPtr + 15) & ~15;
      }
      if (ptr + size > this.virtPtr) {
        throw new Error(`Out of guest heap memory allocating ${size} bytes (heapPtr=0x${ptr.toString(16)}, virtPtr=0x${this.virtPtr.toString(16)})`);
      }
    }
    this.heapPtr = ptr + size;
    if (zero) this.u8.fill(0, ptr, ptr + size);
    this.allocSizes.set(ptr, size);
    return ptr;
  }

  setSlabCore(wasmCore) {
    this.slabCore = wasmCore;
  }

  heapFree(ptr) {
    ptr >>>= 0;
    if (ptr >= SLAB_START && ptr < SLAB_END) {
      return !!(this.slabCore && this.slabCore.x86_slab_free && this.slabCore.x86_slab_free(ptr));
    }
    const sz = this.allocSizes.get(ptr);
    if (!sz) return false;
    this.allocSizes.delete(ptr);
    if (sz <= 16384) {
      let list = this.freeLists.get(sz);
      if (!list) { list = []; this.freeLists.set(sz, list); }
      if (list.length < 2048) {
        list.push(ptr);
      } else {
        this._insertLargeFree(ptr, sz);
      }
    } else {
      this._insertLargeFree(ptr, sz);
    }
    return true;
  }

  heapReAlloc(ptr, newSize, zero = false) {
    ptr >>>= 0;
    if (!ptr) return this.heapAlloc(newSize, zero);
    const oldSz = this.heapSize(ptr);
    if (newSize <= oldSz) return ptr;
    const next = this.heapAlloc(newSize, zero);
    if (oldSz > 0) {
      this.u8.copyWithin(next, ptr, ptr + Math.min(oldSz, newSize));
    }
    this.heapFree(ptr);
    return next;
  }

  heapSize(ptr) {
    ptr >>>= 0;
    if (ptr >= SLAB_START && ptr < SLAB_END) {
      return (this.slabCore && this.slabCore.x86_slab_size) ? (this.slabCore.x86_slab_size(ptr) >>> 0) : 0;
    }
    return this.allocSizes.get(ptr) || 0;
  }

  virtualAlloc(reqAddr, size, allocType = 0x3000) {
    reqAddr >>>= 0;
    size = Math.max(4096, (size + 4095) & ~4095);
    // If committing inside an already-reserved VirtualAlloc region, honor reqAddr in place!
    if (reqAddr && reqAddr >= HEAP_START && reqAddr < HEAP_END) {
      for (const [base, rSize] of this.virtAllocs) {
        if (reqAddr >= base && reqAddr + size <= base + rSize) {
          // MEM_COMMIT (0x1000) without MEM_RESERVE (0x2000): region is already backed in WASM memory
          return reqAddr;
        }
      }
    }
    // Round up to 64KB granularity like Win32 VirtualAlloc
    const alignedSize = (size + 0xFFFF) & ~0xFFFF;
    // Try best-fit reuse from coalesced virtFreeBlocks
    let bestIdx = -1, bestSize = Infinity;
    for (let i = 0; i < this.virtFreeBlocks.length; i++) {
      const b = this.virtFreeBlocks[i];
      if (b.size >= alignedSize && b.size < bestSize) {
        bestIdx = i;
        bestSize = b.size;
        if (bestSize === alignedSize) break;
      }
    }
    let base;
    if (bestIdx !== -1) {
      const b = this.virtFreeBlocks[bestIdx];
      base = b.base;
      if (b.size > alignedSize) {
        b.base += alignedSize;
        b.size -= alignedSize;
      } else {
        this.virtFreeBlocks.splice(bestIdx, 1);
      }
    } else {
      base = (this.virtPtr - alignedSize) & ~0xFFFF;
      if (base < this.heapPtr) {
        this._reclaimFreeLists();
      }
      if (base < this.heapPtr) {
        throw new Error(`Out of guest virtual memory allocating ${alignedSize} bytes (heapPtr=0x${this.heapPtr.toString(16)}, virtPtr=0x${this.virtPtr.toString(16)})`);
      }
      this.virtPtr = base;
    }
    this.u8.fill(0, base, base + alignedSize);
    this.virtAllocs.set(base, alignedSize);
    return base;
  }

  virtualFree(addr, size = 0, freeType = 0x8000) {
    addr >>>= 0;
    // MEM_DECOMMIT (0x4000) without MEM_RELEASE (0x8000): keep reservation alive, zero pages if size given
    if ((freeType & 0x8000) === 0 && (freeType & 0x4000) !== 0) {
      if (size > 0 && addr >= HEAP_START && addr + size <= HEAP_END) {
        this.u8.fill(0, addr, addr + size);
      }
      return true;
    }
    const allocSz = this.virtAllocs.get(addr);
    if (!allocSz) return false;
    this.virtAllocs.delete(addr);
    // Insert into sorted virtFreeBlocks and coalesce adjacent blocks
    const blocks = this.virtFreeBlocks;
    let i = 0;
    while (i < blocks.length && blocks[i].base < addr) i++;
    blocks.splice(i, 0, { base: addr, size: allocSz });
    if (i + 1 < blocks.length && blocks[i].base + blocks[i].size === blocks[i + 1].base) {
      blocks[i].size += blocks[i + 1].size;
      blocks.splice(i + 1, 1);
    }
    if (i > 0 && blocks[i - 1].base + blocks[i - 1].size === blocks[i].base) {
      blocks[i - 1].size += blocks[i].size;
      blocks.splice(i, 1);
    }
    // Reclaim bottom blocks touching virtPtr
    while (blocks.length > 0 && blocks[0].base === this.virtPtr) {
      this.virtPtr += blocks[0].size;
      blocks.shift();
    }
    return true;
  }

  // Setup Windows TEB & PEB at TEB_ADDR / PEB_ADDR
  initTebPeb(imageBase) {
    this.u8.fill(0, TEB_ADDR, TEB_ADDR + 0x4000);
    // TEB fields:
    this.w32(TEB_ADDR + 0x00, 0xFFFFFFFF); // ExceptionList (end of SEH chain)
    this.w32(TEB_ADDR + 0x04, STACK_TOP);  // StackBase
    this.w32(TEB_ADDR + 0x08, STACK_BASE); // StackLimit
    this.w32(TEB_ADDR + 0x18, TEB_ADDR);   // Self pointer (NtCurrentTeb)
    this.w32(TEB_ADDR + 0x20, 1000);       // UniqueProcess (PID)
    this.w32(TEB_ADDR + 0x24, 1004);       // UniqueThread (TID)
    this.w32(TEB_ADDR + 0x30, PEB_ADDR);   // ProcessEnvironmentBlock
    this.w32(TEB_ADDR + 0x34, 0);          // LastErrorValue
    // PEB fields:
    this.w8(PEB_ADDR + 0x02, 0);           // BeingDebugged = 0
    this.w32(PEB_ADDR + 0x08, imageBase);  // ImageBaseAddress
    this.w32(PEB_ADDR + 0x18, 0x00010001); // ProcessHeap handle
    this.w32(PEB_ADDR + 0x64, 4);          // NumberOfProcessors = 4
    this.w32(PEB_ADDR + 0xA4, 5);          // OSMajorVersion = 5 (WinXP)
    this.w32(PEB_ADDR + 0xA8, 1);          // OSMinorVersion = 1
    this.w16(PEB_ADDR + 0xAC, 2600);       // OSBuildNumber = 2600
    this.w32(PEB_ADDR + 0xB0, 2);          // OSPlatformId = VER_PLATFORM_WIN32_NT
  }
}
