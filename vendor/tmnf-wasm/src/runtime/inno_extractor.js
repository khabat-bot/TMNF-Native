// Clean-room Browser + Node Extractor for TrackMania Nations Forever Setup
// Supports:
//   1. Official tmnationsforever_setup.exe (7-Zip SFX wrapping Inno Setup 5.2.3 + LZMA1 + MSZIP CAB)
//   2. Standalone Inno Setup 5.2.3 installer + slice
//   3. Extracting d3dx9_30.dll from tmp/DxRedist/Apr2006_d3dx9_30_x86.cab (MSZIP)
//   4. Generating TrackMania's native Config\checksum.txt XML cache for instant boot

// ---- Compact RFC 1951 Deflate Inflater with 32 KB Preset Dictionary (for MSZIP CAB) ----
const LEN_BASE = new Uint16Array([
  3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31,
  35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258,
]);
const LEN_EXTRA = new Uint8Array([
  0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2,
  3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0,
]);
const DIST_BASE = new Uint16Array([
  1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193,
  257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145,
  8193, 12289, 16385, 24577,
]);
const DIST_EXTRA = new Uint8Array([
  0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6,
  7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13,
]);
const CLEN_ORDER = new Uint8Array([
  16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15,
]);

function buildHuff(lengths, count) {
  const blCount = new Int32Array(16);
  let maxBits = 0;
  for (let i = 0; i < count; i++) {
    const l = lengths[i];
    if (l > 0) { blCount[l]++; if (l > maxBits) maxBits = l; }
  }
  if (maxBits === 0) return { table: new Int32Array(1), maxBits: 0 };
  const nextCode = new Int32Array(16);
  let code = 0;
  for (let b = 1; b <= maxBits; b++) {
    code = (code + blCount[b - 1]) << 1;
    nextCode[b] = code;
  }
  const tableSize = 1 << maxBits;
  const table = new Int32Array(tableSize);
  for (let sym = 0; sym < count; sym++) {
    const len = lengths[sym];
    if (len === 0) continue;
    let c = nextCode[len]++;
    let rev = 0;
    for (let k = 0; k < len; k++) { rev = (rev << 1) | (c & 1); c >>>= 1; }
    const step = 1 << len;
    const entry = (len << 16) | sym;
    for (let idx = rev; idx < tableSize; idx += step) table[idx] = entry;
  }
  return { table, maxBits };
}

const FIXED_LIT = (() => {
  const l = new Uint8Array(288);
  for (let i = 0; i <= 143; i++) l[i] = 8;
  for (let i = 144; i <= 255; i++) l[i] = 9;
  for (let i = 256; i <= 279; i++) l[i] = 7;
  for (let i = 280; i <= 287; i++) l[i] = 8;
  return buildHuff(l, 288);
})();
const FIXED_DIST = (() => {
  const l = new Uint8Array(32);
  l.fill(5);
  return buildHuff(l, 32);
})();

function inflateRawWithDict(src, expectedLen, dict) {
  const dictLen = dict ? Math.min(dict.length, 32768) : 0;
  const buf = new Uint8Array(dictLen + expectedLen);
  if (dictLen > 0) buf.set(dict.subarray(dict.length - dictLen), 0);
  let outPos = dictLen;

  let bitBuf = 0, bitCnt = 0, inPos = 0;
  const readBits = (n) => {
    while (bitCnt < n) {
      bitBuf |= (inPos < src.length ? src[inPos++] : 0) << bitCnt;
      bitCnt += 8;
    }
    const v = bitBuf & ((1 << n) - 1);
    bitBuf >>>= n;
    bitCnt -= n;
    return v;
  };
  const decodeSym = (h) => {
    while (bitCnt < h.maxBits && inPos < src.length) {
      bitBuf |= src[inPos++] << bitCnt;
      bitCnt += 8;
    }
    const entry = h.table[bitBuf & ((1 << h.maxBits) - 1)];
    const len = entry >>> 16;
    bitBuf >>>= len;
    bitCnt -= len;
    return entry & 0xFFFF;
  };

  let final = 0;
  while (!final) {
    final = readBits(1);
    const btype = readBits(2);
    if (btype === 0) {
      bitBuf = 0; bitCnt = 0;
      const len = src[inPos] | (src[inPos + 1] << 8);
      inPos += 4;
      buf.set(src.subarray(inPos, inPos + len), outPos);
      inPos += len;
      outPos += len;
    } else if (btype === 1 || btype === 2) {
      let litH = FIXED_LIT, distH = FIXED_DIST;
      if (btype === 2) {
        const hlit = readBits(5) + 257;
        const hdist = readBits(5) + 1;
        const hclen = readBits(4) + 4;
        const clens = new Uint8Array(19);
        for (let i = 0; i < hclen; i++) clens[CLEN_ORDER[i]] = readBits(3);
        const clH = buildHuff(clens, 19);
        const all = new Uint8Array(hlit + hdist);
        let idx = 0;
        while (idx < all.length) {
          const sym = decodeSym(clH);
          if (sym < 16) all[idx++] = sym;
          else if (sym === 16) {
            const rep = readBits(2) + 3;
            const prev = all[idx - 1];
            for (let k = 0; k < rep; k++) all[idx++] = prev;
          } else if (sym === 17) {
            const rep = readBits(3) + 3;
            for (let k = 0; k < rep; k++) all[idx++] = 0;
          } else {
            const rep = readBits(7) + 11;
            for (let k = 0; k < rep; k++) all[idx++] = 0;
          }
        }
        litH = buildHuff(all, hlit);
        distH = buildHuff(all.subarray(hlit), hdist);
      }
      while (true) {
        const sym = decodeSym(litH);
        if (sym < 256) {
          buf[outPos++] = sym;
        } else if (sym === 256) {
          break;
        } else {
          const li = sym - 257;
          const length = LEN_BASE[li] + (LEN_EXTRA[li] ? readBits(LEN_EXTRA[li]) : 0);
          const di = decodeSym(distH);
          const dist = DIST_BASE[di] + (DIST_EXTRA[di] ? readBits(DIST_EXTRA[di]) : 0);
          let srcOff = outPos - dist;
          for (let k = 0; k < length; k++) buf[outPos++] = buf[srcOff++];
        }
      }
    } else {
      throw new Error(`Invalid deflate block type ${btype}`);
    }
  }
  return buf.slice(dictLen, outPos);
}

// Extract a named file (case-insensitive) from a Microsoft CAB archive (None or MSZIP)
export function extractCabFile(cabBytes, targetName) {
  const u8 = cabBytes instanceof Uint8Array ? cabBytes : new Uint8Array(cabBytes);
  const dv = new DataView(u8.buffer, u8.byteOffset, u8.byteLength);
  if (u8[0] !== 0x4D || u8[1] !== 0x53 || u8[2] !== 0x43 || u8[3] !== 0x46) {
    throw new Error('Not a valid MSCF CAB archive');
  }
  const coffFiles = dv.getUint32(16, true);
  const cFolders = dv.getUint16(26, true);
  const cFiles = dv.getUint16(28, true);
  const flags = dv.getUint16(30, true);

  let off = 36;
  let cbCFDataReserve = 0;
  let cbCFFolderReserve = 0;
  if (flags & 4) { // RESERVE_PRESENT
    const cbCFHeader = dv.getUint16(off, true);
    cbCFFolderReserve = u8[off + 2];
    cbCFDataReserve = u8[off + 3];
    off += 4 + cbCFHeader;
  }
  if (flags & 1) { while (u8[off++]); while (u8[off++]); }
  if (flags & 2) { while (u8[off++]); while (u8[off++]); }

  const folders = [];
  for (let i = 0; i < cFolders; i++) {
    folders.push({
      coffCabStart: dv.getUint32(off, true),
      cCFData: dv.getUint16(off + 4, true),
      typeCompress: dv.getUint16(off + 6, true),
    });
    off += 8 + cbCFFolderReserve;
  }

  // Locate target file entry
  const want = targetName.toLowerCase();
  let foff = coffFiles;
  let targetFile = null;
  for (let i = 0; i < cFiles; i++) {
    const cbFile = dv.getUint32(foff, true);
    const uoffFolderStart = dv.getUint32(foff + 4, true);
    const iFolder = dv.getUint16(foff + 8, true);
    let end = foff + 16;
    while (u8[end] !== 0) end++;
    const name = new TextDecoder('latin1').decode(u8.subarray(foff + 16, end));
    if (name.toLowerCase() === want) {
      targetFile = { name, cbFile, uoffFolderStart, iFolder };
      break;
    }
    foff = end + 1;
  }
  if (!targetFile) return null;

  const folder = folders[targetFile.iFolder];
  const method = folder.typeCompress & 0x0F;
  const needEnd = targetFile.uoffFolderStart + targetFile.cbFile;
  const chunks = [];
  let totalDecomp = 0;
  let prevDict = null;
  let dpos = folder.coffCabStart;

  for (let i = 0; i < folder.cCFData && totalDecomp < needEnd; i++) {
    const cbData = dv.getUint16(dpos + 4, true);
    const cbUncomp = dv.getUint16(dpos + 6, true);
    dpos += 8 + cbCFDataReserve;
    const payload = u8.subarray(dpos, dpos + cbData);
    dpos += cbData;

    let block;
    if (method === 0) {
      block = payload.slice();
    } else if (method === 1) {
      // MSZIP: 2-byte 'CK' signature + raw deflate with previous block as 32 KB dictionary
      if (payload[0] !== 0x43 || payload[1] !== 0x4B) {
        throw new Error(`Invalid MSZIP block signature at block ${i}`);
      }
      block = inflateRawWithDict(payload.subarray(2), cbUncomp, prevDict);
      prevDict = block;
    } else {
      throw new Error(`Unsupported CAB compression method: ${method}`);
    }
    chunks.push(block);
    totalDecomp += block.length;
  }

  const out = new Uint8Array(targetFile.cbFile);
  let fCursor = 0;
  let dstCursor = 0;
  for (const ch of chunks) {
    const chEnd = fCursor + ch.length;
    if (chEnd > targetFile.uoffFolderStart && fCursor < needEnd) {
      const s = Math.max(0, targetFile.uoffFolderStart - fCursor);
      const e = Math.min(ch.length, needEnd - fCursor);
      out.set(ch.subarray(s, e), dstCursor);
      dstCursor += (e - s);
    }
    fCursor = chEnd;
  }
  return out;
}

// ---- Pure-JS MD5 (RFC 1321) for folder imports ----
const MD5_S = new Uint8Array([
  7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22,
  5, 9, 14, 20, 5, 9, 14, 20, 5, 9, 14, 20, 5, 9, 14, 20,
  4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23,
  6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21,
]);
const MD5_K = new Uint32Array(64);
for (let i = 0; i < 64; i++) MD5_K[i] = Math.floor(Math.abs(Math.sin(i + 1)) * 0x100000000) >>> 0;

export function md5Bytes(data) {
  const len = data.length;
  const bitLenLo = (len << 3) >>> 0;
  const bitLenHi = (len >>> 29) >>> 0;
  const paddedLen = (((len + 8) >>> 6) + 1) << 6;
  const buf = new Uint8Array(paddedLen);
  buf.set(data, 0);
  buf[len] = 0x80;
  const dv = new DataView(buf.buffer);
  dv.setUint32(paddedLen - 8, bitLenLo, true);
  dv.setUint32(paddedLen - 4, bitLenHi, true);

  let a0 = 0x67452301, b0 = 0xEFCDAB89, c0 = 0x98BADCFE, d0 = 0x10325476;
  const M = new Uint32Array(16);
  for (let off = 0; off < paddedLen; off += 64) {
    for (let j = 0; j < 16; j++) M[j] = dv.getUint32(off + j * 4, true);
    let A = a0, B = b0, C = c0, D = d0;
    for (let i = 0; i < 64; i++) {
      let F, g;
      if (i < 16) { F = (B & C) | ((~B) & D); g = i; }
      else if (i < 32) { F = (D & B) | ((~D) & C); g = (5 * i + 1) & 15; }
      else if (i < 48) { F = B ^ C ^ D; g = (3 * i + 5) & 15; }
      else { F = C ^ (B | (~D)); g = (7 * i) & 15; }
      const sum = (A + F + MD5_K[i] + M[g]) >>> 0;
      const s = MD5_S[i];
      const rot = ((sum << s) | (sum >>> (32 - s))) >>> 0;
      A = D; D = C; C = B; B = (B + rot) >>> 0;
    }
    a0 = (a0 + A) >>> 0; b0 = (b0 + B) >>> 0; c0 = (c0 + C) >>> 0; d0 = (d0 + D) >>> 0;
  }
  const out = new Uint8Array(16);
  const odv = new DataView(out.buffer);
  odv.setUint32(0, a0, true); odv.setUint32(4, b0, true);
  odv.setUint32(8, c0, true); odv.setUint32(12, d0, true);
  return out;
}

function formatTmSize(n) {
  return String(n).replace(/\B(?=(\d{3})+(?!\d))/g, ' ');
}

// Build TrackMania's native Config\checksum.txt XML cache from [{ path, size, md5: Uint8Array(16) }]
export function buildSkinsChecksumXmlFromEntries(entries) {
  const now = new Date();
  const pad2 = (v) => String(v).padStart(2, '0');
  const stamp = `${pad2(now.getDate())}/${pad2(now.getMonth() + 1)}/${now.getFullYear()} ${pad2(now.getHours())}:${pad2(now.getMinutes())}`;
  const lines = ['<?xml version="1.0" encoding="utf-8" ?>', '<cache version=4.0>'];
  const sorted = entries
    .filter((e) => e.path.toLowerCase().startsWith('gamedata/skins/'))
    .sort((a, b) => a.path.localeCompare(b.path));
  for (const e of sorted) {
    // TrackMania SNat128 formats 16-byte MD5 in reversed byte order (uppercase hex)
    let rev = '';
    for (let i = 15; i >= 0; i--) rev += e.md5[i].toString(16).padStart(2, '0').toUpperCase();
    const relWin = e.path.slice('GameData/'.length).replace(/\//g, '\\');
    lines.push('\t<packdesc>');
    lines.push(`\t\t<name>${relWin}</name>`);
    lines.push('\t\t<root>data</root>');
    lines.push(`\t\t<file>${relWin}</file>`);
    lines.push(`\t\t<checksum>0x${rev}</checksum>`);
    lines.push(`\t\t<size>${formatTmSize(e.size)}</size>`);
    lines.push(`\t\t<lastuse>${stamp}</lastuse>`);
    lines.push('\t</packdesc>');
  }
  lines.push('</cache>\n');
  return lines.join('\r\n');
}

// ---- Inno Setup 5.2.3 CallInstructionOptimized Reverse Filter (64 KB blocks) ----
function decodeInnoCallFilter(data) {
  const end = data.length;
  for (let blockStart = 0; blockStart < end; blockStart += 0x10000) {
    const blockEnd = Math.min(end, blockStart + 0x10000);
    let p = blockStart;
    while (p + 5 <= blockEnd) {
      if (data[p] === 0xE8 || data[p] === 0xE9) {
        p++;
        const b3 = data[p + 3];
        if (b3 === 0x00 || b3 === 0xFF) {
          const rel = ((data[p] | (data[p + 1] << 8) | (data[p + 2] << 16)) - (p + 4)) & 0xFFFFFF;
          data[p]     = rel & 0xFF;
          data[p + 1] = (rel >> 8) & 0xFF;
          data[p + 2] = (rel >> 16) & 0xFF;
        }
        p += 4;
      } else {
        p++;
      }
    }
  }
}

// ---- Streaming WASM LZMA1 Wrapper ----
class WasmLzmaDecoder {
  constructor(instance) {
    this.L = instance.exports;
    this.u8 = new Uint8Array(this.L.memory.buffer);
    this.inPtr = this.L.lzma_get_in_ptr();
    this.inCap = this.L.lzma_get_in_cap();
    this.outPtr = this.L.lzma_get_out_ptr();
  }

  decompress(src, expectedOut = -1) {
    const prop = src[0];
    const dict = (src[1] | (src[2] << 8) | (src[3] << 16) | (src[4] << 24)) >>> 0;
    const exp = expectedOut >= 0 ? BigInt(expectedOut) : 0xFFFFFFFFFFFFFFFFn;
    const rc = this.L.lzma_init(prop, dict, exp);
    if (rc !== 0) throw new Error(`LZMA init failed (${rc})`);
    const chunks = [];
    let pos = 5;
    let carry = new Uint8Array(0);
    while (true) {
      const avail = Math.min(this.inCap - carry.length, src.length - pos);
      if (carry.length > 0) this.u8.set(carry, this.inPtr);
      if (avail > 0) this.u8.set(src.subarray(pos, pos + avail), this.inPtr + carry.length);
      const totalIn = carry.length + avail;
      pos += avail;
      const isEof = pos >= src.length ? 1 : 0;
      const st = this.L.lzma_decode(totalIn, isEof);
      const outLen = this.L.lzma_get_out_len();
      if (outLen > 0) chunks.push(this.u8.slice(this.outPtr, this.outPtr + outLen));
      const consumed = this.L.lzma_get_in_consumed();
      carry = this.u8.slice(this.inPtr + consumed, this.inPtr + totalIn);
      if (st === 2 || (st === 0 && isEof)) break;
      if (st < 0) throw new Error(`LZMA decode failed (${st})`);
    }
    const total = chunks.reduce((a, c) => a + c.length, 0);
    const out = new Uint8Array(total);
    let o = 0;
    for (const c of chunks) { out.set(c, o); o += c.length; }
    return out;
  }
}

function indexOfBytes(haystack, needle, from = 0) {
  outer: for (let i = from; i <= haystack.length - needle.length; i++) {
    for (let j = 0; j < needle.length; j++) {
      if (haystack[i + j] !== needle[j]) continue outer;
    }
    return i;
  }
  return -1;
}

// Parse Inno Setup 5.2.3 installer from a random-access reader:
//   reader = { size: number, readSlice(offset, length): Promise<Uint8Array> }
// Works identically with browser `File` and Node `fs` handles!
export async function openInnoSetupInstaller(reader, lzmaWasmBytes) {
  const { instance } = await WebAssembly.instantiate(lzmaWasmBytes);
  const lzma = new WasmLzmaDecoder(instance);

  // Scan first 512 KB to detect either 7-Zip SFX wrapper or direct Inno Setup EXE
  const head = await reader.readSlice(0, Math.min(512 * 1024, reader.size));
  const sig7z = Uint8Array.from([0x37, 0x7A, 0xBC, 0xAF, 0x27, 0x1C]);
  const sigIdska = new TextEncoder().encode('idska32\x1a');
  const sigRdl = new TextEncoder().encode('rDlPtS');

  let binOffset = -1;
  let binSize = 0;
  let exeBuf = null;

  const off7z = indexOfBytes(head, sig7z);
  if (off7z >= 0) {
    // Verify Inno Setup disk slice right after 32-byte 7z header
    const sliceStart = off7z + 32;
    const sliceHdr = await reader.readSlice(sliceStart, 16);
    if (indexOfBytes(sliceHdr, sigIdska) !== 0) {
      throw new Error('7-Zip SFX found, but expected Inno Setup disk slice (idska32) was not found.');
    }
    const sdv = new DataView(sliceHdr.buffer, sliceHdr.byteOffset, sliceHdr.byteLength);
    binOffset = sliceStart;
    binSize = sdv.getUint32(8, true);

    // Embedded setup EXE immediately follows the uncompressed .bin slice in the 7z archive
    const exeOffset = sliceStart + binSize;
    const maxExeLen = Math.min(2 * 1024 * 1024, reader.size - exeOffset);
    exeBuf = await reader.readSlice(exeOffset, maxExeLen);
  } else {
    // Direct standalone Inno Setup .exe
    const rdlIdx = indexOfBytes(head, sigRdl);
    if (rdlIdx < 0) {
      throw new Error('Unrecognized file format. Please provide the official tmnationsforever_setup.exe (Inno Setup 5.2.3).');
    }
    exeBuf = await reader.readSlice(0, Math.min(2 * 1024 * 1024, reader.size));
    binOffset = 0;
    binSize = reader.size;
  }

  // Locate Inno Setup SetupLdrOffsetTable ("rDlPtS") inside exeBuf
  const rdlIdx = indexOfBytes(exeBuf, sigRdl);
  if (rdlIdx < 0) throw new Error('Inno Setup header marker (rDlPtS) not found inside installer.');
  const edv = new DataView(exeBuf.buffer, exeBuf.byteOffset, exeBuf.byteLength);
  const dataOffset = edv.getUint32(rdlIdx + 32, true);
  const versionStr = new TextDecoder('latin1').decode(exeBuf.subarray(dataOffset, dataOffset + 64)).replace(/\0+$/, '');
  if (!versionStr.includes('Inno Setup Setup Data (5.2.')) {
    throw new Error(`Unsupported Inno Setup version: "${versionStr}" (expected 5.2.x).`);
  }

  // Helper to read a CRC-framed Inno Setup header block (Block 0 or Block 1)
  const readInnoBlock = (pos) => {
    const storedSize = edv.getUint32(pos + 4, true);
    const compressed = exeBuf[pos + 8];
    const end = pos + 9 + storedSize;
    const parts = [];
    let totalRaw = 0;
    let p = pos + 9;
    while (p < end) {
      p += 4; // skip 4-byte sub-block CRC32
      const len = Math.min(4096, end - p);
      parts.push(exeBuf.subarray(p, p + len));
      totalRaw += len;
      p += len;
    }
    const raw = new Uint8Array(totalRaw);
    let o = 0;
    for (const part of parts) { raw.set(part, o); o += part.length; }
    return {
      data: compressed ? lzma.decompress(raw) : raw,
      nextPos: end,
    };
  };

  const b0 = readInnoBlock(dataOffset + 64);
  const b1 = readInnoBlock(b0.nextPos);

  // Parse Block 1 (Data Location Entries, 70 bytes each in Inno 5.2.3)
  const dv1 = new DataView(b1.data.buffer, b1.data.byteOffset, b1.data.byteLength);
  const numDataEntries = Math.floor(b1.data.length / 70);
  const dataEntries = [];
  for (let i = 0; i < numDataEntries; i++) {
    const o = i * 70;
    dataEntries.push({
      chunkOffset: dv1.getUint32(o + 8, true),
      fileOffset: Number(dv1.getBigUint64(o + 12, true)),
      fileSize: Number(dv1.getBigUint64(o + 20, true)),
      chunkSize: Number(dv1.getBigUint64(o + 28, true)),
      md5: b1.data.slice(o + 36, o + 52),
      flags: dv1.getUint16(o + 68, true),
    });
  }

  // Parse Block 0 header counts to find exact file entry count
  const dv0 = new DataView(b0.data.buffer, b0.data.byteOffset, b0.data.byteLength);
  let hp = 0;
  for (let i = 0; i < 32; i++) {
    const slen = dv0.getUint32(hp, true);
    hp += 4 + slen;
  }
  const numFileEntries = dv0.getUint32(hp + 12 * 4, true);

  // Locate start of file entries table in Block 0 (first {app}\ or {tmp}\ entry past SetupHeader)
  const patApp = new TextEncoder().encode('{app}\\');
  const patTmp = new TextEncoder().encode('{tmp}\\');
  // Search past the IFPS compiled script & language tables (where file entries begin with u32(0) + u32(len) + "{app}\")
  let firstEntryPos = -1;
  for (let scan = hp; scan < b0.data.length - 16; scan++) {
    const isApp = b0.data[scan] === 0x7B && indexOfBytes(b0.data.subarray(scan, scan + 6), patApp) === 0;
    const isTmp = b0.data[scan] === 0x7B && indexOfBytes(b0.data.subarray(scan, scan + 6), patTmp) === 0;
    if (isApp || isTmp) {
      // Check preceding 8 bytes: SourceFilename len == 0, DestName len reasonable (8..260)
      if (scan >= 8) {
        const srcLen = dv0.getUint32(scan - 8, true);
        const dstLen = dv0.getUint32(scan - 4, true);
        if (srcLen === 0 && dstLen >= 8 && dstLen <= 260) {
          // Verify next 7 string lengths after dstLen are reasonable (typically 0)
          const afterDst = scan + dstLen;
          if (afterDst + 28 < b0.data.length && dv0.getUint32(afterDst, true) === 0 && dv0.getUint32(afterDst + 4, true) === 0) {
            firstEntryPos = scan - 8;
            break;
          }
        }
      }
    }
  }
  if (firstEntryPos < 0) throw new Error('Could not locate Inno Setup file table.');

  let fp = firstEntryPos;
  const decLatin1 = new TextDecoder('latin1');
  const rStr = () => {
    const n = dv0.getUint32(fp, true); fp += 4;
    const s = decLatin1.decode(b0.data.subarray(fp, fp + n)); fp += n;
    return s;
  };

  const files = [];
  for (let i = 0; i < numFileEntries; i++) {
    rStr(); // src
    const dst = rStr();
    rStr(); rStr(); rStr(); rStr(); rStr(); rStr(); rStr(); // font..check
    fp += 20; // WinVersion
    const locIdx = dv0.getInt32(fp, true); fp += 4;
    fp += 4 + 8 + 2 + 4 + 1; // attrs, extSize, perm, opts, ftype
    if (locIdx < 0 || locIdx >= dataEntries.length) continue;
    const d = dataEntries[locIdx];
    const isApp = dst.toLowerCase().startsWith('{app}\\');
    const isD3dxCab = dst.toLowerCase().endsWith('\\apr2006_d3dx9_30_x86.cab');
    if (!isApp && !isD3dxCab) continue;
    // Skip duplicate launcher stub entry pointing to locIdx 0 if already mapped
    const relPath = isApp
      ? dst.slice('{app}\\'.length).replace(/\\/g, '/')
      : '__dxredist__/Apr2006_d3dx9_30_x86.cab';
    files.push({ relPath, isD3dxCab, locIdx, data: d });
  }

  // Deduplicate by lowercase relPath (keep first entry with valid locIdx)
  const seen = new Set();
  const uniqueFiles = [];
  for (const f of files) {
    const k = f.relPath.toLowerCase();
    if (seen.has(k)) continue;
    seen.add(k);
    uniqueFiles.push(f);
  }

  // Extract a single file entry from the .bin slice
  const extractEntry = async (entry) => {
    const d = entry.data;
    const absOff = binOffset + d.chunkOffset + 4; // +4 skips "zlb\x1a" chunk header
    const raw = await reader.readSlice(absOff, d.chunkSize);
    let out = (d.flags & 0x80) ? lzma.decompress(raw, d.fileSize) : raw;
    if (d.flags & 0x10) {
      decodeInnoCallFilter(out);
    }
    // Patch Nadeo.ini in-memory with Distro=MILIN so offline/online profile & account creation work cleanly
    if (entry.relPath.toLowerCase() === 'nadeo.ini') {
      const txt = decLatin1.decode(out);
      if (!/distro\s*=/i.test(txt)) {
        out = new TextEncoder().encode(txt.trimEnd() + '\r\nDistro=MILIN\r\n');
      }
    }
    return out;
  };

  // Pre-build native Config\checksum.txt XML straight from Inno Setup's embedded MD5 digests (instant!)
  const checksumXml = buildSkinsChecksumXmlFromEntries(
    uniqueFiles
      .filter((f) => !f.isD3dxCab)
      .map((f) => ({ path: f.relPath, size: f.data.fileSize, md5: f.data.md5 }))
  );

  return {
    versionStr,
    files: uniqueFiles,
    checksumXml,
    extractEntry,
    async extractAll(onFile, onProgress) {
      const total = uniqueFiles.length;
      let done = 0;
      let totalBytes = 0;
      for (const f of uniqueFiles) {
        const bytes = await extractEntry(f);
        if (f.isD3dxCab) {
          const dll = extractCabFile(bytes, 'd3dx9_30.dll');
          if (!dll) throw new Error('d3dx9_30.dll not found inside Apr2006_d3dx9_30_x86.cab');
          await onFile('d3dx9_30.dll', dll);
          totalBytes += dll.length;
        } else {
          await onFile(f.relPath, bytes);
          totalBytes += bytes.length;
        }
        done++;
        if (onProgress) onProgress(done, total, f.relPath, totalBytes);
      }
      return { files: done, totalBytes };
    },
  };
}
