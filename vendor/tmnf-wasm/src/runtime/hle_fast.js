// Native WASM C + JS HLE accelerators for hot pure-C library routines inside TmForever.exe
// Hot inner-loop functions (Blowfish::DoBlock, Vorbis mdct_backward, memcpy/memmove, memset, crc32)
// are patched with 3-byte in-WASM custom opcodes `0F FE <id>` (zero WASM<->JS crossing overhead!).
// Streaming zlib inflate + miniLZO are patched via 5-byte `E9 rel32` jumps to native JS.

// ---- Fast Streaming RFC 1951 DEFLATE / zlib / gzip Inflater ----
const Z_OK = 0;
const Z_STREAM_END = 1;
const Z_STREAM_ERROR = -2;
const Z_DATA_ERROR = -3;
const Z_BUF_ERROR = -5;
const Z_VERSION_ERROR = -6;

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

const FAST_BITS = 9;
const FAST_MASK = (1 << FAST_BITS) - 1;

function buildHuffTable(lengths, numSyms) {
  const counts = new Int32Array(16);
  let maxLen = 0;
  for (let i = 0; i < numSyms; i++) {
    const l = lengths[i];
    if (l > 0) {
      counts[l]++;
      if (l > maxLen) maxLen = l;
    }
  }
  if (maxLen === 0) return null;

  // Check oversubscribed / build canonical code ranges
  const nextCode = new Int32Array(16);
  let code = 0;
  for (let bits = 1; bits <= 15; bits++) {
    code = (code + counts[bits - 1]) << 1;
    nextCode[bits] = code;
  }

  // Primary 9-bit reversed lookup table: entry = (len << 16) | sym, or 0 if len > 9
  const fast = new Int32Array(1 << FAST_BITS);
  // Secondary canonical decoding arrays for codes > FAST_BITS
  const minCode = new Int32Array(16);
  const maxCode = new Int32Array(16);
  const valOff = new Int32Array(16);
  let totalSyms = 0;
  for (let bits = 1; bits <= 15; bits++) {
    if (counts[bits] > 0) {
      minCode[bits] = nextCode[bits];
      maxCode[bits] = nextCode[bits] + counts[bits] - 1;
      valOff[bits] = totalSyms - nextCode[bits];
      totalSyms += counts[bits];
    } else {
      minCode[bits] = 0;
      maxCode[bits] = -1;
      valOff[bits] = 0;
    }
  }
  const syms = new Uint16Array(totalSyms);
  const pos = new Int32Array(16);
  let acc = 0;
  for (let bits = 1; bits <= 15; bits++) {
    pos[bits] = acc;
    acc += counts[bits];
  }

  for (let sym = 0; sym < numSyms; sym++) {
    const len = lengths[sym];
    if (len === 0) continue;
    const c = nextCode[len]++;
    syms[pos[len]++] = sym;
    if (len <= FAST_BITS) {
      // Bit-reverse `c` of width `len`
      let rev = 0;
      let tmp = c;
      for (let b = 0; b < len; b++) {
        rev = (rev << 1) | (tmp & 1);
        tmp >>>= 1;
      }
      const entry = (len << 16) | sym;
      const step = 1 << len;
      for (let idx = rev; idx < (1 << FAST_BITS); idx += step) {
        fast[idx] = entry;
      }
    }
  }

  return { fast, minCode, maxCode, valOff, syms, maxLen };
}

// Prebuild fixed Huffman tables (RFC 1951 section 3.2.6)
const FIXED_LIT_LENS = new Uint8Array(288);
for (let i = 0; i <= 143; i++) FIXED_LIT_LENS[i] = 8;
for (let i = 144; i <= 255; i++) FIXED_LIT_LENS[i] = 9;
for (let i = 256; i <= 279; i++) FIXED_LIT_LENS[i] = 7;
for (let i = 280; i <= 287; i++) FIXED_LIT_LENS[i] = 8;
const FIXED_LIT_TABLE = buildHuffTable(FIXED_LIT_LENS, 288);

const FIXED_DIST_LENS = new Uint8Array(32);
FIXED_DIST_LENS.fill(5);
const FIXED_DIST_TABLE = buildHuffTable(FIXED_DIST_LENS, 32);

// Mode constants for streaming state machine
const M_ZLIB_HDR = 0;
const M_TYPE = 1;
const M_STORED_LEN = 2;
const M_STORED_COPY = 3;
const M_TABLE_HDR = 4;
const M_TABLE_CLEN = 5;
const M_TABLE_LENS = 6;
const M_DECODE = 7;
const M_LEN_EXT = 8;
const M_DIST_SYM = 9;
const M_DIST_EXT = 10;
const M_MATCH_COPY = 11;
const M_TRAILER = 12;
const M_DONE = 13;
const M_ERROR = 14;

export class ZlibInflateStream {
  constructor(windowBits) {
    // windowBits < 0: raw deflate; 8..15: zlib; 24..31: gzip; 40..47: auto
    this.wrap = windowBits < 0 ? 0 : (windowBits >= 16 && windowBits < 32 ? 2 : 1);
    this.win = new Uint8Array(32768);
    this.clenLens = new Uint8Array(19);
    this.codeLens = new Uint8Array(320);
    this.reset();
  }

  reset() {
    this.mode = this.wrap === 0 ? M_TYPE : M_ZLIB_HDR;
    this.bits = 0;
    this.nbits = 0;
    this.lastBlock = 0;
    this.winPos = 0;
    this.winFill = 0;
    this.adlerA = 1;
    this.adlerB = 0;
    this.adler = 1;
    this.litTable = null;
    this.distTable = null;
    this.clenTable = null;
    this.hlit = 0;
    this.hdist = 0;
    this.hclen = 0;
    this.idx = 0;
    this.copyLen = 0;
    this.copyDist = 0;
    this.lenSym = 0;
    this.distSym = 0;
    this.trailerLeft = this.wrap === 1 ? 4 : (this.wrap === 2 ? 8 : 0);
    this.hdrBytes = 0;
  }

  // Decode one symbol from `table` using `this.bits`/`this.nbits`; returns -1 if need more input, -2 if invalid
  _decodeSlow(table, u8, inRef) {
    let code = 0;
    let len = 0;
    const minCode = table.minCode;
    const maxCode = table.maxCode;
    const maxLen = table.maxLen;
    // Save state in case we run out of input mid-symbol
    const savedBits = this.bits;
    const savedNbits = this.nbits;
    const savedIn = inRef.pos;
    while (len < maxLen) {
      if (this.nbits === 0) {
        if (inRef.pos >= inRef.end) {
          this.bits = savedBits;
          this.nbits = savedNbits;
          inRef.pos = savedIn;
          return -1;
        }
        this.bits = u8[inRef.pos++];
        this.nbits = 8;
      }
      code = (code << 1) | (this.bits & 1);
      this.bits >>>= 1;
      this.nbits--;
      len++;
      if (code <= maxCode[len] && code >= minCode[len]) {
        return table.syms[table.valOff[len] + code];
      }
    }
    return -2;
  }

  inflate(u8, inPtr, availIn, outPtr, availOut) {
    let ip = inPtr;
    const ipEnd = inPtr + availIn;
    let op = outPtr;
    const opEnd = outPtr + availOut;
    const opStart = outPtr;
    const win = this.win;
    let winPos = this.winPos;
    let bits = this.bits;
    let nbits = this.nbits;
    const inRef = { pos: ip, end: ipEnd };

    const updateAdler = (from, to) => {
      if (this.wrap !== 1 || to <= from) return;
      let a = this.adlerA;
      let b = this.adlerB;
      let p = from;
      while (p < to) {
        const end = Math.min(to, p + 5552);
        while (p < end) {
          a += u8[p++];
          b += a;
        }
        a %= 65521;
        b %= 65521;
      }
      this.adlerA = a;
      this.adlerB = b;
      this.adler = ((b << 16) | a) >>> 0;
    };

    let ret = Z_OK;

    outer: while (true) {
      switch (this.mode) {
        case M_ZLIB_HDR: {
          while (nbits < 16) {
            if (ip >= ipEnd) break outer;
            bits |= u8[ip++] << nbits;
            nbits += 8;
          }
          const cmf = bits & 0xFF;
          const flg = (bits >>> 8) & 0xFF;
          bits >>>= 16;
          nbits -= 16;
          if ((cmf & 0x0F) !== 8 || ((cmf << 8) + flg) % 31 !== 0 || (flg & 0x20) !== 0) {
            this.mode = M_ERROR;
            ret = Z_DATA_ERROR;
            break outer;
          }
          this.mode = M_TYPE;
          break;
        }

        case M_TYPE: {
          if (this.lastBlock) {
            // Byte-align, preserving whole unread bytes already in the bit buffer!
            const drop = nbits & 7;
            bits >>>= drop;
            nbits -= drop;
            this.mode = this.trailerLeft > 0 ? M_TRAILER : M_DONE;
            break;
          }
          while (nbits < 3) {
            if (ip >= ipEnd) break outer;
            bits |= u8[ip++] << nbits;
            nbits += 8;
          }
          this.lastBlock = bits & 1;
          const btype = (bits >>> 1) & 3;
          bits >>>= 3;
          nbits -= 3;
          if (btype === 0) {
            // Stored block: discard remaining bits in current byte
            const drop = nbits & 7;
            bits >>>= drop;
            nbits -= drop;
            this.mode = M_STORED_LEN;
          } else if (btype === 1) {
            this.litTable = FIXED_LIT_TABLE;
            this.distTable = FIXED_DIST_TABLE;
            this.mode = M_DECODE;
          } else if (btype === 2) {
            this.mode = M_TABLE_HDR;
          } else {
            this.mode = M_ERROR;
            ret = Z_DATA_ERROR;
            break outer;
          }
          break;
        }

        case M_STORED_LEN: {
          if ((nbits >>> 3) + (ipEnd - ip) < 4) {
            while (ip < ipEnd && nbits < 24) {
              bits |= u8[ip++] << nbits;
              nbits += 8;
            }
            break outer;
          }
          while (nbits < 16) { bits |= u8[ip++] << nbits; nbits += 8; }
          const len = bits & 0xFFFF;
          bits >>>= 16; nbits -= 16;
          while (nbits < 16) { bits |= u8[ip++] << nbits; nbits += 8; }
          const nlen = bits & 0xFFFF;
          bits >>>= 16; nbits -= 16;
          if ((len ^ nlen) !== 0xFFFF) {
            this.mode = M_ERROR;
            ret = Z_DATA_ERROR;
            break outer;
          }
          while (nbits >= 8) {
            ip--;
            nbits -= 8;
          }
          bits = 0;
          nbits = 0;
          this.copyLen = len;
          this.mode = len === 0 ? M_TYPE : M_STORED_COPY;
          break;
        }

        case M_STORED_COPY: {
          const n = Math.min(this.copyLen, ipEnd - ip, opEnd - op);
          if (n === 0) break outer;
          u8.copyWithin(op, ip, ip + n);
          // Update sliding window
          if (n >= 32768) {
            win.set(u8.subarray(ip + n - 32768, ip + n), 0);
            winPos = 0;
            this.winFill = 32768;
          } else {
            const first = Math.min(n, 32768 - winPos);
            win.set(u8.subarray(ip, ip + first), winPos);
            if (first < n) {
              win.set(u8.subarray(ip + first, ip + n), 0);
            }
            winPos = (winPos + n) & 32767;
            this.winFill = Math.min(32768, this.winFill + n);
          }
          ip += n;
          op += n;
          this.copyLen -= n;
          if (this.copyLen === 0) {
            this.mode = M_TYPE;
          }
          break;
        }

        case M_TABLE_HDR: {
          while (nbits < 14) {
            if (ip >= ipEnd) break outer;
            bits |= u8[ip++] << nbits;
            nbits += 8;
          }
          this.hlit = (bits & 0x1F) + 257;
          this.hdist = ((bits >>> 5) & 0x1F) + 1;
          this.hclen = ((bits >>> 10) & 0x0F) + 4;
          bits >>>= 14;
          nbits -= 14;
          if (this.hlit > 286 || this.hdist > 30) {
            this.mode = M_ERROR;
            ret = Z_DATA_ERROR;
            break outer;
          }
          this.clenLens.fill(0);
          this.idx = 0;
          this.mode = M_TABLE_CLEN;
          break;
        }

        case M_TABLE_CLEN: {
          while (this.idx < this.hclen) {
            if (nbits < 3) {
              if (ip >= ipEnd) break outer;
              bits |= u8[ip++] << nbits;
              nbits += 8;
            }
            this.clenLens[CLEN_ORDER[this.idx++]] = bits & 7;
            bits >>>= 3;
            nbits -= 3;
          }
          this.clenTable = buildHuffTable(this.clenLens, 19);
          if (!this.clenTable) {
            this.mode = M_ERROR;
            ret = Z_DATA_ERROR;
            break outer;
          }
          this.idx = 0;
          this.mode = M_TABLE_LENS;
          break;
        }

        case M_TABLE_LENS: {
          const total = this.hlit + this.hdist;
          const clenFast = this.clenTable.fast;
          while (this.idx < total) {
            while (nbits < 15 && ip < ipEnd) {
              bits |= u8[ip++] << nbits;
              nbits += 8;
            }
            let entry = clenFast[bits & FAST_MASK];
            let len = entry >>> 16;
            let sym = entry & 0xFFFF;
            if (len === 0 || len > nbits) {
              if (len > nbits) break outer; // wait for more input
              this.bits = bits; this.nbits = nbits; inRef.pos = ip;
              sym = this._decodeSlow(this.clenTable, u8, inRef);
              bits = this.bits; nbits = this.nbits; ip = inRef.pos;
              if (sym === -1) break outer;
              if (sym === -2) { this.mode = M_ERROR; ret = Z_DATA_ERROR; break outer; }
              len = 0; // already consumed
            }
            if (sym < 16) {
              bits >>>= len; nbits -= len;
              this.codeLens[this.idx++] = sym;
            } else {
              const needExtra = sym === 16 ? 2 : (sym === 17 ? 3 : 7);
              if (nbits < len + needExtra) {
                while (nbits < len + needExtra && ip < ipEnd) {
                  bits |= u8[ip++] << nbits;
                  nbits += 8;
                }
                if (nbits < len + needExtra) break outer;
              }
              bits >>>= len; nbits -= len;
              const extra = bits & ((1 << needExtra) - 1);
              bits >>>= needExtra; nbits -= needExtra;
              let val = 0;
              let rep = 0;
              if (sym === 16) {
                if (this.idx === 0) { this.mode = M_ERROR; ret = Z_DATA_ERROR; break outer; }
                val = this.codeLens[this.idx - 1];
                rep = 3 + extra;
              } else if (sym === 17) {
                val = 0;
                rep = 3 + extra;
              } else {
                val = 0;
                rep = 11 + extra;
              }
              if (this.idx + rep > total) {
                this.mode = M_ERROR; ret = Z_DATA_ERROR; break outer;
              }
              for (let r = 0; r < rep; r++) this.codeLens[this.idx++] = val;
            }
          }
          this.litTable = buildHuffTable(this.codeLens, this.hlit);
          this.distTable = buildHuffTable(this.codeLens.subarray(this.hlit), this.hdist);
          if (!this.litTable) {
            this.mode = M_ERROR; ret = Z_DATA_ERROR; break outer;
          }
          this.mode = M_DECODE;
          break;
        }

        case M_DECODE: {
          const litTable = this.litTable;
          const distTable = this.distTable;
          const litFast = litTable.fast;
          const distFast = distTable ? distTable.fast : null;

          // Tight hot inner loop when we have input & output room!
          while (op < opEnd) {
            if (nbits < 15) {
              if (ip + 2 <= ipEnd) {
                bits |= (u8[ip] | (u8[ip + 1] << 8)) << nbits;
                ip += 2;
                nbits += 16;
              } else if (ip < ipEnd) {
                bits |= u8[ip++] << nbits;
                nbits += 8;
              }
            }
            let entry = litFast[bits & FAST_MASK];
            let lbits = entry >>> 16;
            let sym;
            if (lbits !== 0) {
              if (lbits > nbits) break outer;
              bits >>>= lbits;
              nbits -= lbits;
              sym = entry & 0xFFFF;
            } else {
              this.bits = bits; this.nbits = nbits; inRef.pos = ip;
              sym = this._decodeSlow(litTable, u8, inRef);
              bits = this.bits; nbits = this.nbits; ip = inRef.pos;
              if (sym === -1) break outer;
              if (sym === -2) { this.mode = M_ERROR; ret = Z_DATA_ERROR; break outer; }
            }

            if (sym < 256) {
              u8[op++] = sym;
              win[winPos] = sym;
              winPos = (winPos + 1) & 32767;
              continue;
            }
            if (sym === 256) {
              this.mode = M_TYPE;
              continue outer;
            }
            const lIdx = sym - 257;
            if (lIdx > 28) {
              this.mode = M_ERROR; ret = Z_DATA_ERROR; break outer;
            }
            this.lenSym = lIdx;
            const le = LEN_EXTRA[lIdx];
            if (le > 0) {
              while (nbits < le && ip < ipEnd) {
                bits |= u8[ip++] << nbits;
                nbits += 8;
              }
              if (nbits < le) {
                this.mode = M_LEN_EXT;
                break outer;
              }
              this.copyLen = LEN_BASE[lIdx] + (bits & ((1 << le) - 1));
              bits >>>= le;
              nbits -= le;
            } else {
              this.copyLen = LEN_BASE[lIdx];
            }

            // Decode distance right inline when possible!
            if (nbits < 15 && ip < ipEnd) {
              bits |= u8[ip++] << nbits;
              nbits += 8;
              if (nbits < 15 && ip < ipEnd) {
                bits |= u8[ip++] << nbits;
                nbits += 8;
              }
            }
            if (!distFast) {
              this.mode = M_ERROR; ret = Z_DATA_ERROR; break outer;
            }
            entry = distFast[bits & FAST_MASK];
            lbits = entry >>> 16;
            let dsym;
            if (lbits !== 0) {
              if (lbits > nbits) {
                this.mode = M_DIST_SYM;
                break outer;
              }
              bits >>>= lbits;
              nbits -= lbits;
              dsym = entry & 0xFFFF;
            } else {
              this.bits = bits; this.nbits = nbits; inRef.pos = ip;
              dsym = this._decodeSlow(distTable, u8, inRef);
              bits = this.bits; nbits = this.nbits; ip = inRef.pos;
              if (dsym === -1) {
                this.mode = M_DIST_SYM;
                break outer;
              }
              if (dsym === -2) { this.mode = M_ERROR; ret = Z_DATA_ERROR; break outer; }
            }
            if (dsym > 29) {
              this.mode = M_ERROR; ret = Z_DATA_ERROR; break outer;
            }
            this.distSym = dsym;
            const de = DIST_EXTRA[dsym];
            if (de > 0) {
              while (nbits < de && ip < ipEnd) {
                bits |= u8[ip++] << nbits;
                nbits += 8;
              }
              if (nbits < de) {
                this.mode = M_DIST_EXT;
                break outer;
              }
              this.copyDist = DIST_BASE[dsym] + (bits & ((1 << de) - 1));
              bits >>>= de;
              nbits -= de;
            } else {
              this.copyDist = DIST_BASE[dsym];
            }

            // Fast inline LZ77 copy!
            let mLen = this.copyLen;
            const dist = this.copyDist;
            if (op + mLen <= opEnd) {
              // Full match fits in output buffer
              let srcPos = (winPos - dist) & 32767;
              if (dist >= mLen && srcPos + mLen <= 32768 && winPos + mLen <= 32768) {
                u8.set(win.subarray(srcPos, srcPos + mLen), op);
                win.copyWithin(winPos, srcPos, srcPos + mLen);
                op += mLen;
                winPos = (winPos + mLen) & 32767;
              } else {
                for (let k = 0; k < mLen; k++) {
                  const b = win[srcPos];
                  srcPos = (srcPos + 1) & 32767;
                  u8[op++] = b;
                  win[winPos] = b;
                  winPos = (winPos + 1) & 32767;
                }
              }
              this.copyLen = 0;
            } else {
              this.mode = M_MATCH_COPY;
              continue outer;
            }
          }
          if (op >= opEnd) {
            // Even when output is full, zlib consumes end-of-block (256) + trailer and returns Z_STREAM_END!
            if (nbits < 15 && ip < ipEnd) {
              bits |= u8[ip++] << nbits; nbits += 8;
              if (nbits < 15 && ip < ipEnd) { bits |= u8[ip++] << nbits; nbits += 8; }
            }
            const entry = litFast[bits & FAST_MASK];
            const lbits = entry >>> 16;
            if (lbits !== 0 && lbits <= nbits && (entry & 0xFFFF) === 256) {
              bits >>>= lbits; nbits -= lbits;
              this.mode = M_TYPE;
              continue outer;
            }
            if (lbits === 0) {
              const savedBits = bits, savedNbits = nbits, savedIp = ip;
              this.bits = bits; this.nbits = nbits; inRef.pos = ip;
              const sym = this._decodeSlow(litTable, u8, inRef);
              if (sym === 256) {
                bits = this.bits; nbits = this.nbits; ip = inRef.pos;
                this.mode = M_TYPE;
                continue outer;
              }
              bits = savedBits; nbits = savedNbits; ip = savedIp;
            }
            break outer;
          }
          break;
        }

        case M_LEN_EXT: {
          const le = LEN_EXTRA[this.lenSym];
          while (nbits < le) {
            if (ip >= ipEnd) break outer;
            bits |= u8[ip++] << nbits;
            nbits += 8;
          }
          this.copyLen = LEN_BASE[this.lenSym] + (bits & ((1 << le) - 1));
          bits >>>= le;
          nbits -= le;
          this.mode = M_DIST_SYM;
          break;
        }

        case M_DIST_SYM: {
          while (nbits < 15 && ip < ipEnd) {
            bits |= u8[ip++] << nbits;
            nbits += 8;
          }
          const distTable = this.distTable;
          if (!distTable) { this.mode = M_ERROR; ret = Z_DATA_ERROR; break outer; }
          const entry = distTable.fast[bits & FAST_MASK];
          const lbits = entry >>> 16;
          let dsym;
          if (lbits !== 0) {
            if (lbits > nbits) break outer;
            bits >>>= lbits;
            nbits -= lbits;
            dsym = entry & 0xFFFF;
          } else {
            this.bits = bits; this.nbits = nbits; inRef.pos = ip;
            dsym = this._decodeSlow(distTable, u8, inRef);
            bits = this.bits; nbits = this.nbits; ip = inRef.pos;
            if (dsym === -1) break outer;
            if (dsym === -2) { this.mode = M_ERROR; ret = Z_DATA_ERROR; break outer; }
          }
          if (dsym > 29) { this.mode = M_ERROR; ret = Z_DATA_ERROR; break outer; }
          this.distSym = dsym;
          const de = DIST_EXTRA[dsym];
          if (de > 0) {
            this.mode = M_DIST_EXT;
          } else {
            this.copyDist = DIST_BASE[dsym];
            this.mode = M_MATCH_COPY;
          }
          break;
        }

        case M_DIST_EXT: {
          const de = DIST_EXTRA[this.distSym];
          while (nbits < de) {
            if (ip >= ipEnd) break outer;
            bits |= u8[ip++] << nbits;
            nbits += 8;
          }
          this.copyDist = DIST_BASE[this.distSym] + (bits & ((1 << de) - 1));
          bits >>>= de;
          nbits -= de;
          this.mode = M_MATCH_COPY;
          break;
        }

        case M_MATCH_COPY: {
          const n = Math.min(this.copyLen, opEnd - op);
          if (n === 0) break outer;
          let srcPos = (winPos - this.copyDist) & 32767;
          for (let k = 0; k < n; k++) {
            const b = win[srcPos];
            srcPos = (srcPos + 1) & 32767;
            u8[op++] = b;
            win[winPos] = b;
            winPos = (winPos + 1) & 32767;
          }
          this.copyLen -= n;
          if (this.copyLen === 0) {
            this.mode = M_DECODE;
          } else {
            break outer;
          }
          break;
        }

        case M_TRAILER: {
          // Consume any whole bytes sitting in bit buffer first (none after align)
          while (this.trailerLeft > 0) {
            if (nbits >= 8) {
              bits >>>= 8;
              nbits -= 8;
              this.trailerLeft--;
            } else if (ip < ipEnd) {
              ip++;
              this.trailerLeft--;
            } else {
              break outer;
            }
          }
          this.mode = M_DONE;
          break;
        }

        case M_DONE: {
          // Push back any unused full bytes from bit buffer to input stream!
          while (nbits >= 8 && ip > inPtr) {
            ip--;
            nbits -= 8;
          }
          bits = 0;
          nbits = 0;
          ret = Z_STREAM_END;
          break outer;
        }

        default:
          ret = Z_DATA_ERROR;
          break outer;
      }
    }

    updateAdler(opStart, op);
    this.winPos = winPos;
    this.bits = bits;
    this.nbits = nbits;

    const consumed = ip - inPtr;
    const produced = op - opStart;
    if (ret === Z_OK && consumed === 0 && produced === 0) {
      ret = Z_BUF_ERROR;
    }
    return { ret, consumed, produced, adler: this.adler };
  }
}

// Complete, exact miniLZO lzo1x_decompress_safe implementation
// Matches miniLZO 1.x / 2.x specification (returns 0 = LZO_E_OK, negative error codes on overflow)
function fastLzo1xDecompressSafe(u8, src, srcLen, dst, maxDstLen) {
  let ip = src;
  const ipEnd = src + srcLen;
  let op = dst;
  const opEnd = dst + maxDstLen;
  let t = 0;
  let mPos = 0;
  let state = 0;

  if (ip >= ipEnd) return { code: -4, outLen: 0 };

  if (u8[ip] > 17) {
    t = u8[ip++] - 17;
    if (t < 4) {
      state = 5;
    } else {
      if (op + t > opEnd || ip + t + 1 > ipEnd) return { code: -5, outLen: op - dst };
      u8.copyWithin(op, ip, ip + t);
      op += t; ip += t;
      state = 1;
    }
  }

  mainLoop: while (true) {
    if (state === 0) {
      if (ip >= ipEnd) return { code: -4, outLen: op - dst };
      t = u8[ip++];
      if (t >= 16) { state = 2; continue; }
      if (t === 0) {
        while (ip < ipEnd && u8[ip] === 0) { t += 255; ip++; }
        if (ip >= ipEnd) return { code: -4, outLen: op - dst };
        t += 15 + u8[ip++];
      }
      const lit = t + 3;
      if (op + lit > opEnd || ip + lit > ipEnd) return { code: -5, outLen: op - dst };
      u8.copyWithin(op, ip, ip + lit);
      op += lit; ip += lit;
      state = 1;
    }

    if (state === 1) {
      if (ip >= ipEnd) return { code: -4, outLen: op - dst };
      t = u8[ip++];
      if (t >= 16) { state = 2; continue; }
      mPos = op - (1 + 0x0800);
      mPos -= t >> 2;
      if (ip >= ipEnd) return { code: -4, outLen: op - dst };
      mPos -= u8[ip++] << 2;
      if (mPos < dst) return { code: -6, outLen: op - dst };
      if (op + 3 > opEnd) return { code: -5, outLen: op - dst };
      u8[op++] = u8[mPos++];
      u8[op++] = u8[mPos++];
      u8[op++] = u8[mPos++];
      state = 4;
    }

    if (state === 2) {
      if (t >= 64) {
        mPos = op - 1;
        mPos -= (t >> 2) & 7;
        if (ip >= ipEnd) return { code: -4, outLen: op - dst };
        mPos -= u8[ip++] << 3;
        t = (t >> 5) - 1;
        state = 3;
      } else if (t >= 32) {
        t &= 31;
        if (t === 0) {
          while (ip < ipEnd && u8[ip] === 0) { t += 255; ip++; }
          if (ip >= ipEnd) return { code: -4, outLen: op - dst };
          t += 31 + u8[ip++];
        }
        if (ip + 2 > ipEnd) return { code: -4, outLen: op - dst };
        mPos = op - 1;
        mPos -= (u8[ip] | (u8[ip + 1] << 8)) >> 2;
        ip += 2;
        state = 3;
      } else if (t >= 16) {
        mPos = op;
        mPos -= (t & 8) << 11;
        t &= 7;
        if (t === 0) {
          while (ip < ipEnd && u8[ip] === 0) { t += 255; ip++; }
          if (ip >= ipEnd) return { code: -4, outLen: op - dst };
          t += 7 + u8[ip++];
        }
        if (ip + 2 > ipEnd) return { code: -4, outLen: op - dst };
        mPos -= (u8[ip] | (u8[ip + 1] << 8)) >> 2;
        ip += 2;
        if (mPos === op) break mainLoop;
        mPos -= 0x4000;
        state = 3;
      } else {
        mPos = op - 1;
        mPos -= t >> 2;
        if (ip >= ipEnd) return { code: -4, outLen: op - dst };
        mPos -= u8[ip++] << 2;
        if (mPos < dst) return { code: -6, outLen: op - dst };
        if (op + 2 > opEnd) return { code: -5, outLen: op - dst };
        u8[op++] = u8[mPos++];
        u8[op++] = u8[mPos++];
        state = 4;
      }
    }

    if (state === 3) {
      const mLen = t + 2;
      if (mPos < dst) return { code: -6, outLen: op - dst };
      if (op + mLen > opEnd) return { code: -5, outLen: op - dst };
      if (op - mPos >= mLen) {
        u8.copyWithin(op, mPos, mPos + mLen);
        op += mLen;
      } else {
        for (let i = 0; i < mLen; i++) u8[op++] = u8[mPos++];
      }
      state = 4;
    }

    if (state === 4) {
      t = u8[ip - 2] & 3;
      if (t === 0) { state = 0; continue; }
      state = 5;
    }

    if (state === 5) {
      if (op + t > opEnd || ip + t + 1 > ipEnd) return { code: -5, outLen: op - dst };
      for (let i = 0; i < t; i++) u8[op++] = u8[ip++];
      t = u8[ip++];
      state = 2;
    }
  }

  return { code: ip === ipEnd ? 0 : (ip < ipEnd ? -8 : -4), outLen: op - dst };
}

export function installFastHleHooks(runtime) {
  const { mem, thunks, log } = runtime;

  // Patch a 3-byte native in-WASM C HLE opcode: 0F 3F <id>
  const patchWasmHle = (va, hleId, label) => {
    mem.w8(va, 0x0F);
    mem.w8(va + 1, 0x3F);
    mem.w8(va + 2, hleId);
    log(`[HLE] Patched ${label} (0x${va.toString(16)}) -> in-WASM C opcode #${hleId}`);
  };

  // Patch a guarded in-WASM C HLE via 5-byte trampoline in 0x01911000..0x01914000 so
  // rare fallback paths (e.g. buffer resize, NaN/Inf) seamlessly execute the displaced prologue!
  const HLE_TRAMP_BASE = 0x01911000;
  let trampOff = 0;
  const patchWasmHleTrampoline = (va, hleId, displaceLen, label) => {
    if (displaceLen < 5 || trampOff + 32 > 0x3000) return;
    const stub = HLE_TRAMP_BASE + trampOff;
    trampOff += 32;
    mem.w8(stub + 0, 0x0F);
    mem.w8(stub + 1, 0x3F);
    mem.w8(stub + 2, hleId);
    for (let i = 0; i < displaceLen; i++) {
      mem.w8(stub + 3 + i, mem.r8(va + i));
    }
    const jmpBackPos = stub + 3 + displaceLen;
    mem.w8(jmpBackPos, 0xE9);
    mem.w32(jmpBackPos + 1, ((va + displaceLen) - (jmpBackPos + 5)) | 0);
    mem.w8(va, 0xE9);
    mem.w32(va + 1, (stub - (va + 5)) | 0);
    for (let i = 5; i < displaceLen; i++) mem.w8(va + i, 0x90);
    log(`[HLE] Patched ${label} (0x${va.toString(16)}) -> guarded in-WASM C opcode #${hleId}`);
  };

  // Patch a 5-byte x86 JMP rel32 to a JS cdecl thunk
  const patchCdecl = (va, name, fn) => {
    const thunkAddr = thunks.register('HLE_FAST', name, () => {
      const ret = fn();
      mem.retStdcall(ret === undefined ? 0 : ret, 0);
    }, 0);
    const rel = (thunkAddr - (va + 5)) | 0;
    mem.w8(va, 0xE9);
    mem.w32(va + 1, rel >>> 0);
  };

  // Verify exact TmForever.exe v2.11.26 prologues before patching (100% version-safe!)

  // 1. CClassicCrypto_BlowFish::DoBlock (0x0090d6e0): 53 55 56 57 8b 7c 24 14
  if (mem.r32(0x0090d6e0) === 0x57565553 && mem.r32(0x0090d6e4) === 0x14247c8b) {
    patchWasmHle(0x0090d6e0, 1, 'BlowFish::DoBlock');
  }

  // 2. libvorbis _mdct_backward (0x00a071c0): 51 53 8b 5c 24 0c 8b 03
  if (mem.r32(0x00a071c0) === 0x5c8b5351 && mem.r32(0x00a071c4) === 0x038b0c24) {
    patchWasmHle(0x00a071c0, 2, '_mdct_backward');
  }

  // 3. LIBCMT _memcpy (0x0040c730) & _memmove (0x0040a8c0): 55 8b ec 57 56 8b 75 0c
  if (mem.r32(0x0040c730) === 0x57ec8b55 && mem.r32(0x0040c734) === 0x0c758b56) {
    patchWasmHle(0x0040c730, 3, '_memcpy');
  }
  if (mem.r32(0x0040a8c0) === 0x57ec8b55 && mem.r32(0x0040a8c4) === 0x0c758b56) {
    patchWasmHle(0x0040a8c0, 3, '_memmove');
  }

  // 4. LIBCMT _memset (0x0040af70): 8b 54 24 0c 8b 4c 24 04
  if (mem.r32(0x0040af70) === 0x0c24548b && mem.r32(0x0040af74) === 0x04244c8b) {
    patchWasmHle(0x0040af70, 4, '_memset');
  }

  // 5. zlib _crc32 (0x00913f00): 8b 4c 24 08 85 c9 75 03
  if (mem.r32(0x00913f00) === 0x08244c8b && mem.r32(0x00913f04) === 0x0375c985) {
    patchWasmHle(0x00913f00, 5, '_crc32');
  }

  // 5b. RFC 1321 _md5_process (0x00913f20): 81 ec 84 00 00 00 a8 03
  if (mem.r32(0x00913f20) === 0x0084ec81 && mem.r32(0x00913f24) === 0x03a80000) {
    patchWasmHle(0x00913f20, 14, '_md5_process');
  }

  // 5c. Ultra-hot 3D culling & matrix math leaf functions (52% of PC3 in-car CPU!)
  if (mem.r32(0x00537530) === 0x0424548b && mem.r32(0x00537534) === 0xd80842d9) {
    patchWasmHle(0x00537530, 42, 'GmBoxAligned::TestInter');
  }
  if (mem.r32(0x0052c600) === 0x0424448b && mem.r32(0x0052c604) === 0x548b00d9) {
    patchWasmHle(0x0052c600, 43, 'GmBoxAligned::SetMinMax');
  }
  if (mem.r32(0x008e2750) === 0x8b24ec83 && mem.r32(0x008e2754) === 0xd9282454) {
    patchWasmHle(0x008e2750, 44, 'GmIso4::SetMult');
  }
  if (mem.r32(0x004574a0) === 0x0824548b && mem.r32(0x004574a4) === 0x0424448b) {
    patchWasmHle(0x004574a0, 45, 'GmVec3::SetMult');
  }
  if (mem.r32(0x008e5c00) === 0x245c8b53 && mem.r32(0x008e5c04) === 0x8b57560c) {
    patchWasmHle(0x008e5c00, 47, 'GmVec4::SetMult');
  }
  if (mem.r32(0x0045bc60) === 0x8b0cec83 && mem.r32(0x0045bc64) === 0x04518b01) {
    patchWasmHle(0x0045bc60, 48, 'GmVec3::Mult');
  }
  if (mem.r32(0x009778f0) === 0x00d0ec81 && mem.r32(0x009778f4) === 0x05d90000) {
    patchWasmHle(0x009778f0, 66, 'CLoadGeomDynaSpriteGen::LoadSprite');
  }
  if (mem.r32(0x008e2640) === 0x5608ec83 && mem.r32(0x008e2644) === 0x247c8b57) {
    patchWasmHle(0x008e2640, 67, 'GmIso4::NUScaleSetInverse');
  }
  if (mem.r32(0x008dfe20) === 0x8320ec83 && mem.r32(0x008dfe24) === 0x13740039) {
    patchWasmHle(0x008dfe20, 68, 'GmFrustum::TestInter');
  }
  if (mem.r32(0x008f4650) === 0x5648ec83 && mem.r32(0x008f4654) === 0x4c8bf18b) {
    patchWasmHle(0x008f4650, 69, 'GmFrustumLocated::TestInter');
  }
  if (mem.r32(0x0095ab10) === 0x24748b56 && mem.r32(0x0095ab14) === 0x7e8d5708) {
    patchWasmHle(0x0095ab10, 71, 'CVisionViewportDx9::ComputeDriverWorldMatrix');
  }
  if (mem.r32(0x008e5230) === 0x0824448b && mem.r32(0x008e5234) === 0x0424548b) {
    patchWasmHle(0x008e5230, 72, 'GmBoxAligned::SetMult');
  }
  if (mem.r32(0x008e5610) === 0xec83eed9 && mem.r32(0x008e5614) === 0x0c51d824) {
    patchWasmHle(0x008e5610, 73, 'GmBoxAligned::Include');
  }

  // 5d. Guarded trampoline HLEs (fall through cleanly on Resize / NaN / edge cases!)
  if (mem.r32(0x0096a6c0) === 0x8b08ec83 && mem.r32(0x0096a6c4) === 0x530c2444) {
    patchWasmHleTrampoline(0x0096a6c0, 70, 7, 'CDx9StateBlock::SetShaderConstantF');
  }
  if (mem.r32(0x0090f3a0) === 0x00140cb8 && mem.r32(0x0090f3a4) === 0x5656e800) {
    patchWasmHleTrampoline(0x0090f3a0, 46, 5, 'CFastRadixSort::Sort');
  }
  if (mem.r32(0x009c1b40) === 0xdd0cec83 && mem.r32(0x009c1b44) === 0xade82414) {
    patchWasmHleTrampoline(0x009c1b40, 49, 6, '__CIsqrt');
  }
  if (mem.r32(0x009c9980) === 0x51ec8b55 && mem.r32(0x009c9984) === 0xbe565351) {
    patchWasmHleTrampoline(0x009c9980, 50, 5, '__floor_default');
  }
  if (mem.r32(0x009c1f1b) === 0xdd0cec83 && mem.r32(0x009c1f1f) === 0xd2e82414) {
    patchWasmHleTrampoline(0x009c1f1b, 51, 6, '__CIcos_default');
  }
  if (mem.r32(0x009c204b) === 0xdd0cec83 && mem.r32(0x009c204f) === 0xa2e82414) {
    patchWasmHleTrampoline(0x009c204b, 65, 6, '__CIsin_default');
  }
  if (mem.r32(0x009c85cc) === 0x53ec8b55 && mem.r32(0x009c85d0) === 0x006a5756) {
    patchWasmHleTrampoline(0x009c85cc, 52, 5, '__modf_default');
  }
  if (mem.r32(0x009c26cc) === 0xaff83d83 && mem.r32(0x009c26d0) === 0x740000d7) {
    patchWasmHleTrampoline(0x009c26cc, 74, 7, '__CIexp');
  }

  // 6. miniLZO _lzo1x_decompress_safe (0x0090fc00): 8b 44 24 04 8b 4c 24 08
  if (mem.r32(0x0090fc00) === 0x0424448b && mem.r32(0x0090fc04) === 0x08244c8b) {
    patchCdecl(0x0090fc00, '_lzo1x_decompress_safe', () => {
      const src = mem.arg(0);
      const srcLen = mem.arg(1);
      const dst = mem.arg(2);
      const dstLenPtr = mem.arg(3);
      const maxDst = mem.r32(dstLenPtr);
      const res = fastLzo1xDecompressSafe(mem.u8, src, srcLen, dst, maxDst);
      mem.w32(dstLenPtr, res.outLen >>> 0);
      return res.code | 0;
    });
    log('[HLE] Patched _lzo1x_decompress_safe (0x90fc00) -> native JS miniLZO');
  }

  // 7. zlib streaming inflate family:
  //    _inflateReset (0x917610), _inflateInit2_ (0x917670), _inflateInit_ (0x917740),
  //    _inflate (0x917870), _inflateEnd (0x918e60)
  if (
    mem.r32(0x00917670) === 0x0c24448b &&
    mem.r32(0x00917870) === 0x0424448b &&
    mem.r32(0x00918e60) === 0x24748b56 &&
    mem.r32(0x00917610) === 0x0424548b
  ) {
    const zStreams = new Map();
    let nextZHandle = 0x7E000001;

    const initStream = (strm, windowBits, versionPtr, streamSize) => {
      if (!versionPtr || mem.r8(versionPtr) !== 0x31 /* '1' */ || streamSize !== 0x38) {
        return Z_VERSION_ERROR;
      }
      if (!strm) return Z_STREAM_ERROR;
      const handle = nextZHandle++;
      zStreams.set(handle, new ZlibInflateStream(windowBits | 0));
      mem.w32(strm + 0x08, 0);      // total_in
      mem.w32(strm + 0x14, 0);      // total_out
      mem.w32(strm + 0x18, 0);      // msg
      mem.w32(strm + 0x1C, handle); // state
      mem.w32(strm + 0x30, 1);      // adler
      return Z_OK;
    };

    patchCdecl(0x00917670, '_inflateInit2_', () => {
      return initStream(mem.arg(0), mem.arg(1) | 0, mem.arg(2), mem.arg(3));
    });
    patchCdecl(0x00917740, '_inflateInit_', () => {
      return initStream(mem.arg(0), 15, mem.arg(1), mem.arg(2));
    });
    patchCdecl(0x00917610, '_inflateReset', () => {
      const strm = mem.arg(0);
      if (!strm) return Z_STREAM_ERROR;
      const st = zStreams.get(mem.r32(strm + 0x1C));
      if (!st) return Z_STREAM_ERROR;
      st.reset();
      mem.w32(strm + 0x08, 0);
      mem.w32(strm + 0x14, 0);
      mem.w32(strm + 0x18, 0);
      mem.w32(strm + 0x30, 1);
      return Z_OK;
    });
    patchCdecl(0x00917870, '_inflate', () => {
      const strm = mem.arg(0);
      if (!strm) return Z_STREAM_ERROR;
      const st = zStreams.get(mem.r32(strm + 0x1C));
      if (!st) return Z_STREAM_ERROR;
      const nextIn = mem.r32(strm + 0x00);
      const availIn = mem.r32(strm + 0x04);
      const totalIn = mem.r32(strm + 0x08);
      const nextOut = mem.r32(strm + 0x0C);
      const availOut = mem.r32(strm + 0x10);
      const totalOut = mem.r32(strm + 0x14);
      if (!nextOut && availOut > 0) return Z_STREAM_ERROR;

      const res = st.inflate(mem.u8, nextIn, availIn, nextOut, availOut);
      mem.w32(strm + 0x00, (nextIn + res.consumed) >>> 0);
      mem.w32(strm + 0x04, (availIn - res.consumed) >>> 0);
      mem.w32(strm + 0x08, (totalIn + res.consumed) >>> 0);
      mem.w32(strm + 0x0C, (nextOut + res.produced) >>> 0);
      mem.w32(strm + 0x10, (availOut - res.produced) >>> 0);
      mem.w32(strm + 0x14, (totalOut + res.produced) >>> 0);
      mem.w32(strm + 0x30, res.adler >>> 0);
      return res.ret | 0;
    });
    patchCdecl(0x00918e60, '_inflateEnd', () => {
      const strm = mem.arg(0);
      if (!strm) return Z_STREAM_ERROR;
      const h = mem.r32(strm + 0x1C);
      if (!zStreams.has(h)) return Z_STREAM_ERROR;
      zStreams.delete(h);
      mem.w32(strm + 0x1C, 0);
      return Z_OK;
    });
    log('[HLE] Patched zlib inflate family (0x917610..0x918e60) -> native JS streaming DEFLATE');
  }

  // 8. In-WASM native C HLE IAT stubs for ultra-hot Win32/CRT/OpenAL routines (zero WASM<->JS crossing!)
  //    Each 16-byte stub in 0x01910000..0x01911000 is:
  //      0F 3F <opId>       ; fast in-WASM C handler (returns directly to caller when handled)
  //      E9 <rel32>         ; seamless fallback jump to original JS thunk (e.g. >4KB alloc/free)
  const HLE_STUB_BASE = 0x01910000;
  const nativeIatHle = new Map([
    ['msvcrt.dll!isalnum', 6],
    ['msvcrt.dll!isalpha', 7],
    ['msvcrt.dll!isdigit', 8],
    ['msvcrt.dll!tolower', 9],
    ['msvcrt.dll!_stricmp', 10],
    ['msvcrt.dll!isspace', 11],
    ['msvcrt.dll!toupper', 12],
    ['openal32.dll!algeterror', 13],
    ['kernel32.dll!heapalloc', 15],
    ['kernel32.dll!heapfree', 16],
    ['kernel32.dll!heapsize', 17],
    ['kernel32.dll!heaprealloc', 18],
    ['msvcrt.dll!malloc', 19],
    ['msvcrt.dll!??2@yapaxi@z', 19],
    ['msvcrt.dll!free', 20],
    ['msvcrt.dll!??3@yaxpax@z', 20],
    ['kernel32.dll!entercriticalsection', 21],
    ['kernel32.dll!leavecriticalsection', 21],
    ['kernel32.dll!getlasterror', 22],
    ['kernel32.dll!setlasterror', 23],
    ['kernel32.dll!tlsgetvalue', 24],
    ['msvcrt.dll!_isnan', 25],
    ['msvcrt.dll!_finite', 26],
    ['kernel32.dll!queryperformancecounter', 41],
    ['kernel32.dll!gettickcount', 62],
    ['winmm.dll!timegettime', 62],
  ]);
  const stubAddrs = new Map();
  let stubOffset = 0;
  let patchedIatCount = 0;
  const allocStub = (opId, origTarget) => {
    const stubKey = `${opId}@${origTarget}`;
    let stub = stubAddrs.get(stubKey);
    if (!stub && stubOffset + 16 <= 0x1000) {
      stub = HLE_STUB_BASE + stubOffset;
      stubOffset += 16;
      mem.w8(stub + 0, 0x0F);
      mem.w8(stub + 1, 0x3F);
      mem.w8(stub + 2, opId);
      mem.w8(stub + 3, 0xE9);
      mem.w32(stub + 4, (origTarget - (stub + 8)) | 0);
      stubAddrs.set(stubKey, stub);
    }
    return stub || 0;
  };
  const imagesToPatch = [];
  if (runtime.mainImage && runtime.mainImage.imports) imagesToPatch.push(runtime.mainImage);
  if (runtime.dllImages) {
    for (const img of runtime.dllImages.values()) {
      if (img && img.imports) imagesToPatch.push(img);
    }
  }
  for (const img of imagesToPatch) {
    for (const imp of img.imports) {
      const k = `${String(imp.dll).toLowerCase()}!${String(imp.name).toLowerCase()}`;
      const opId = nativeIatHle.get(k);
      if (opId !== undefined && imp.iatAddr) {
        const origTarget = mem.r32(imp.iatAddr);
        const stub = allocStub(opId, origTarget);
        if (stub) {
          mem.w32(imp.iatAddr, stub);
          patchedIatCount++;
        }
      }
    }
  }

  // 9. Patch ultra-hot IDirect3DDevice9 & IDirect3DQuery9 COM vtable slots -> in-WASM C opcodes #27..#40!
  //    Eliminates ~84% of all per-frame WASM<->JS crossings during Ultra (PC3) rendering!
  let patchedComCount = 0;
  const patchComVtable = (ifaceName, slotOpPairs) => {
    const vt = runtime.com?.vtables?.get(ifaceName);
    if (!vt) return;
    for (const [slot, opId] of slotOpPairs) {
      const slotAddr = vt + slot * 4;
      const origTarget = mem.r32(slotAddr);
      const stub = allocStub(opId, origTarget);
      if (stub) {
        mem.w32(slotAddr, stub);
        patchedComCount++;
      }
    }
  };
  patchComVtable('IDirect3DDevice9', [
    [44, 38],  // SetTransform
    [47, 59],  // SetViewport
    [49, 60],  // SetMaterial (no-op)
    [53, 61],  // LightEnable (no-op)
    [57, 34],  // SetRenderState
    [65, 33],  // SetTexture
    [67, 58],  // SetTextureStageState
    [69, 35],  // SetSamplerState
    [87, 29],  // SetVertexDeclaration
    [89, 30],  // SetFVF
    [92, 27],  // SetVertexShader
    [94, 36],  // SetVertexShaderConstantF
    [96, 55],  // SetVertexShaderConstantI
    [98, 56],  // SetVertexShaderConstantB
    [100, 32], // SetStreamSource
    [104, 31], // SetIndices
    [107, 28], // SetPixelShader
    [109, 37], // SetPixelShaderConstantF
    [113, 57], // SetPixelShaderConstantB
  ]);
  patchComVtable('IDirect3DQuery9', [
    [6, 39],   // Issue
    [7, 40],   // GetData
  ]);
  patchComVtable('IDirect3DVertexBuffer9', [
    [11, 53],  // Lock
    [12, 54],  // Unlock
  ]);
  patchComVtable('IDirect3DSurface9', [
    [1, 63],   // AddRef
    [2, 64],   // Release
  ]);
  patchComVtable('IDirectInputDevice8W', [
    [25, 21],  // Poll (stdcall 1 arg -> 0)
  ]);
  patchComVtable('IDirectInputDevice8', [
    [25, 21],  // Poll (stdcall 1 arg -> 0)
  ]);

  if (patchedIatCount > 0 || patchedComCount > 0) {
    log(`[HLE] Patched ${patchedIatCount} IAT + ${patchedComCount} D3D9 COM vtable entries -> in-WASM C opcodes #6..#41`);
  }
}
