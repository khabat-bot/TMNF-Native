import { THUNK_BASE, THUNK_STRIDE } from './memory.js';

export class ThunkRegistry {
  constructor() {
    this.byId = [];          // id -> { name, dll, fn, nArgs }
    this.byKey = new Map();  // "dll!func" -> { id, addr }
  }

  register(dll, name, fn, nArgs = 0) {
    const key = `${dll.toLowerCase()}!${name}`;
    const existing = this.byKey.get(key);
    if (existing) {
      if (fn) {
        this.byId[existing.id].fn = fn;
        this.byId[existing.id].nArgs = nArgs;
      }
      return existing.addr;
    }
    const id = this.byId.length;
    const addr = (THUNK_BASE + id * THUNK_STRIDE) >>> 0;
    this.byId.push({ id, addr, dll, name, fn: fn || null, nArgs });
    this.byKey.set(key, { id, addr });
    return addr;
  }

  registerAnon(label, fn) {
    const id = this.byId.length;
    const addr = (THUNK_BASE + id * THUNK_STRIDE) >>> 0;
    this.byId.push({ id, addr, dll: 'COM', name: label, fn, nArgs: 0 });
    return addr;
  }

  get(id) {
    return this.byId[id] || null;
  }

  lookupAddr(dll, name) {
    const key = `${dll.toLowerCase()}!${name}`;
    const entry = this.byKey.get(key);
    return entry ? entry.addr : 0;
  }
}

export class SymbolMap {
  constructor() {
    this.entries = []; // sorted [{ addr, name }]
  }

  parseMapText(text) {
    const seen = new Map();
    const lines = text.split(/\r?\n/);
    for (const line of lines) {
      if (!line.startsWith(' 0001:')) continue;
      const m = /^ 0001:[0-9a-fA-F]{8}\s+(\S+)\s+([0-9a-fA-F]{8})\s+f/.exec(line);
      if (m) {
        const addr = parseInt(m[2], 16) >>> 0;
        if (!seen.has(addr)) seen.set(addr, m[1]);
      }
    }
    this.entries = Array.from(seen.entries())
      .map(([addr, name]) => ({ addr, name }))
      .sort((a, b) => a.addr - b.addr);
  }

  resolve(addr) {
    addr >>>= 0;
    const arr = this.entries;
    if (arr.length === 0) return `0x${addr.toString(16)}`;
    let lo = 0, hi = arr.length - 1, best = -1;
    while (lo <= hi) {
      const mid = (lo + hi) >> 1;
      if (arr[mid].addr <= addr) { best = mid; lo = mid + 1; }
      else hi = mid - 1;
    }
    if (best === -1) return `0x${addr.toString(16)}`;
    const diff = addr - arr[best].addr;
    if (diff > 0x20000) return `0x${addr.toString(16)}`;
    return diff === 0 ? arr[best].name : `${arr[best].name}+0x${diff.toString(16)}`;
  }
}

export function loadPE(mem, bytes, thunks, options = {}) {
  const u8 = bytes instanceof Uint8Array ? bytes : new Uint8Array(bytes);
  const dv = new DataView(u8.buffer, u8.byteOffset, u8.byteLength);

  if (dv.getUint16(0, true) !== 0x5A4D) {
    throw new Error('Invalid PE: missing MZ signature');
  }
  const peOff = dv.getUint32(0x3C, true);
  if (dv.getUint32(peOff, true) !== 0x00004550) {
    throw new Error('Invalid PE: missing PE\\0\\0 signature');
  }

  const numSections = dv.getUint16(peOff + 6, true);
  const optHeaderSize = dv.getUint16(peOff + 20, true);
  const optOff = peOff + 24;
  const entryRva = dv.getUint32(optOff + 16, true);
  const prefImageBase = dv.getUint32(optOff + 28, true);
  const sizeOfImage = dv.getUint32(optOff + 56, true);
  const sizeOfHeaders = dv.getUint32(optOff + 60, true);
  const dataDirOff = optOff + 96;

  const imageBase = (options.forceBase !== undefined ? options.forceBase : prefImageBase) >>> 0;

  // Zero image area and copy PE headers
  mem.u8.fill(0, imageBase, imageBase + sizeOfImage);
  mem.u8.set(u8.subarray(0, sizeOfHeaders), imageBase);

  // Map sections
  const secOff = optOff + optHeaderSize;
  const sections = [];
  for (let i = 0; i < numSections; i++) {
    const s = secOff + i * 40;
    let name = '';
    for (let k = 0; k < 8; k++) {
      const ch = u8[s + k];
      if (ch === 0) break;
      name += String.fromCharCode(ch);
    }
    const vsize = dv.getUint32(s + 8, true);
    const vaddr = dv.getUint32(s + 12, true);
    const rawSize = dv.getUint32(s + 16, true);
    const rawPtr = dv.getUint32(s + 20, true);
    if (rawSize > 0) {
      const copyLen = Math.min(rawSize, u8.length - rawPtr);
      mem.u8.set(u8.subarray(rawPtr, rawPtr + copyLen), imageBase + vaddr);
    }
    sections.push({ name, vsize, vaddr, rawSize, rawPtr });
  }

  // Apply base relocations if loaded at non-preferred base
  const delta = (imageBase - prefImageBase) >>> 0;
  if (delta !== 0) {
    const relocRva = dv.getUint32(dataDirOff + 5 * 8, true);
    const relocSize = dv.getUint32(dataDirOff + 5 * 8 + 4, true);
    if (relocRva && relocSize) {
      let cur = imageBase + relocRva;
      const end = cur + relocSize;
      while (cur < end) {
        const pageRva = mem.r32(cur);
        const blockSize = mem.r32(cur + 4);
        if (blockSize < 8) break;
        const count = (blockSize - 8) >> 1;
        for (let i = 0; i < count; i++) {
          const entry = mem.r16(cur + 8 + i * 2);
          const type = entry >> 12;
          const off = entry & 0xFFF;
          if (type === 3) { // IMAGE_REL_BASED_HIGHLOW
            const target = (imageBase + pageRva + off) >>> 0;
            mem.w32(target, (mem.r32(target) + delta) >>> 0);
          }
        }
        cur += blockSize;
      }
    }
  }

  // Parse Export Directory (index 0)
  const exportsByName = new Map();
  const exportsByOrd = new Map();
  const expRva = dv.getUint32(dataDirOff + 0, true);
  const expSize = dv.getUint32(dataDirOff + 4, true);
  if (expRva && expSize) {
    const eb = imageBase + expRva;
    const ordBase = mem.r32(eb + 16);
    const numFuncs = mem.r32(eb + 20);
    const numNames = mem.r32(eb + 24);
    const addrFuncs = imageBase + mem.r32(eb + 28);
    const addrNames = imageBase + mem.r32(eb + 32);
    const addrOrds = imageBase + mem.r32(eb + 36);
    for (let i = 0; i < numFuncs; i++) {
      const frva = mem.r32(addrFuncs + i * 4);
      if (frva) exportsByOrd.set(ordBase + i, (imageBase + frva) >>> 0);
    }
    for (let i = 0; i < numNames; i++) {
      const nameRva = mem.r32(addrNames + i * 4);
      const ordIdx = mem.r16(addrOrds + i * 2);
      const fname = mem.readCString(imageBase + nameRva);
      const frva = mem.r32(addrFuncs + ordIdx * 4);
      if (frva) exportsByName.set(fname, (imageBase + frva) >>> 0);
    }
  }

  // Parse Import Directory (index 1) and patch IAT
  const imports = [];
  const impRva = dv.getUint32(dataDirOff + 8, true);
  if (impRva) {
    let desc = imageBase + impRva;
    while (true) {
      const origFirstThunk = mem.r32(desc);
      const nameRva = mem.r32(desc + 12);
      const firstThunk = mem.r32(desc + 16);
      if (nameRva === 0) break;
      const dllName = mem.readCString(imageBase + nameRva);
      const ilt = imageBase + (origFirstThunk || firstThunk);
      const iat = imageBase + firstThunk;
      let j = 0;
      while (true) {
        const val = mem.r32(ilt + j * 4);
        if (val === 0) break;
        let funcName;
        if (val & 0x80000000) {
          funcName = `ord_${val & 0xFFFF}`;
        } else {
          funcName = mem.readCString(imageBase + val + 2);
        }
        // Check if resolved by a loaded native DLL (e.g. d3dx9_30.dll) unless overridden by HLE
        let targetAddr = 0;
        if (options.resolveDllExport) {
          targetAddr = options.resolveDllExport(dllName, funcName) || 0;
        }
        if (!targetAddr) {
          targetAddr = thunks.register(dllName, funcName, null, 0);
        }
        mem.w32(iat + j * 4, targetAddr);
        imports.push({ dll: dllName, name: funcName, iatAddr: (iat + j * 4) >>> 0, targetAddr });
        j++;
      }
      desc += 20;
    }
  }

  // Parse TLS Directory (index 9) if present
  const tlsCallbacks = [];
  const tlsRva = dv.getUint32(dataDirOff + 9 * 8, true);
  if (tlsRva) {
    const cbArrayAddr = mem.r32(imageBase + tlsRva + 12);
    if (cbArrayAddr >= imageBase && cbArrayAddr < imageBase + sizeOfImage) {
      let p = cbArrayAddr;
      while (true) {
        const cb = mem.r32(p);
        if (!cb) break;
        tlsCallbacks.push(cb);
        p += 4;
      }
    }
  }

  return {
    name: options.name || 'image.exe',
    imageBase,
    sizeOfImage,
    entryPoint: (imageBase + entryRva) >>> 0,
    sections,
    imports,
    exportsByName,
    exportsByOrd,
    tlsCallbacks,
  };
}
