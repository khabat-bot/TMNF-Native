// Clean-room Dynamic x86-32 -> WebAssembly JIT Compiler
// Decodes hot x86-32 functions directly from guest linear memory at runtime,
// lowers their CFG + x86/x87/SSE instructions straight to WebAssembly binary bytecode,
// instantiates them into x86_core.wasm's growable __indirect_function_table,
// and dispatches them via native WASM-to-WASM call_indirect (zero JS crossing!).

// ---- WebAssembly Binary Opcodes & Encoding Helpers ----
const W_I32 = 0x7F;
const W_I64 = 0x7E;
const W_F32 = 0x7D;
const W_F64 = 0x7C;

// Local variable indices inside every JIT function:
// Params: 0 = c (CpuState*), 1 = stop_insn (i64), 2 = depth (i32)
const L_C = 0;
const L_STOP = 1;
const L_DEPTH = 2;
// GPRs (i32): 3..10 = eax, ecx, edx, ebx, esp, ebp, esi, edi
const L_EAX = 3;
// Flags (i32): 11..15 = cf, zf, sf, of, pf
const L_CF = 11;
const L_ZF = 12;
const L_SF = 13;
const L_OF = 14;
const L_PF = 15;
// Control & scratch
const L_PC = 16;   // i32 basic block index
const L_T0 = 17;   // i32 scratch
const L_T1 = 18;   // i32 scratch
const L_T2 = 19;   // i32 scratch
const L_T3 = 20;   // i32 scratch
const L_INSN_DELTA = 21; // i32 deferred instruction count accumulator
const L_T64 = 22;  // i64 scratch
const L_F0 = 23;   // f64 scratch
const L_F1 = 24;   // f64 scratch
const L_VF0 = 25;  // f64[8] basic-block virtual x87 stack (25..32)
const L_S0 = 33;   // f32 scratch
const L_S1 = 34;   // f32 scratch

// Fixed shared linear-memory JIT hash table (matches src/wasm/x86_jit_rt.h)
const JIT_HT_SHIFT = 15;          // 32 - 17 (JIT_HT_BITS = 17)
const JIT_KEYS_ADDR = 0x01A00000;
const JIT_SLOTS_ADDR = 0x01A80000;

// CpuState byte offsets (matching src/wasm/x86_core.h)
const OFF_GPR = 0;         // gpr[0..7] at 0..28
const OFF_EIP = 32;
const OFF_EFLAGS = 36;
const OFF_FS_BASE = 40;
const OFF_STOP_REASON = 48;
const OFF_INSN_COUNT = 64; // u64
const OFF_TSC = 72;        // u64
const OFF_FPU_ST = 80;     // double[8] (80..144)
const OFF_FPU_TOP = 144;
const OFF_FPU_CW = 148;
const OFF_FPU_SW = 152;
const OFF_XMM = 160;       // 8 * 16 bytes (160..288)

// Imported function indices in each generated JIT module
const FN_JIT_CALL = 0;  // (i32 c, i32 target, i32 ret_eip, i64 stop_insn, i32 depth) -> ()
const FN_EXEC_HLE = 1;  // (i32 c, i32 id) -> ()
const FN_STEP_ONE = 2;  // (i32 c) -> ()

class ByteBuf {
  constructor(cap = 256) {
    this.buf = new Uint8Array(cap);
    this.len = 0;
  }
  _grow(need) {
    let cap = this.buf.length;
    while (cap < this.len + need) cap <<= 1;
    const next = new Uint8Array(cap);
    next.set(this.buf.subarray(0, this.len));
    this.buf = next;
  }
  u8(v) {
    if (this.len + 1 > this.buf.length) this._grow(1);
    this.buf[this.len++] = v & 0xFF;
  }
  bytes(arr) {
    if (this.len + arr.length > this.buf.length) this._grow(arr.length);
    this.buf.set(arr, this.len);
    this.len += arr.length;
  }
  uleb(v) {
    v >>>= 0;
    do {
      let b = v & 0x7F;
      v >>>= 7;
      if (v !== 0) b |= 0x80;
      this.u8(b);
    } while (v !== 0);
  }
  sleb(v) {
    v |= 0;
    while (true) {
      let b = v & 0x7F;
      v >>= 7;
      if ((v === 0 && (b & 0x40) === 0) || (v === -1 && (b & 0x40) !== 0)) {
        this.u8(b);
        return;
      }
      this.u8(b | 0x80);
    }
  }
  sleb64(v) {
    let big = BigInt(v);
    while (true) {
      let b = Number(big & 0x7Fn);
      big >>= 7n;
      if ((big === 0n && (b & 0x40) === 0) || (big === -1n && (b & 0x40) !== 0)) {
        this.u8(b);
        return;
      }
      this.u8(b | 0x80);
    }
  }
  f64(v) {
    const tmp = new ArrayBuffer(8);
    new DataView(tmp).setFloat64(0, v, true);
    this.bytes(new Uint8Array(tmp));
  }
  str(s) {
    const b = new TextEncoder().encode(s);
    this.uleb(b.length);
    this.bytes(b);
  }
  toUint8Array() {
    return this.buf.subarray(0, this.len);
  }
}

// ---- x86-32 Instruction Decoder ----
// Decodes one instruction at `pc` from `u8` (guest memory) into a structured object.
function readS8(u8, p) { const v = u8[p]; return v < 128 ? v : v - 256; }
function readU16(u8, p) { return u8[p] | (u8[p + 1] << 8); }
function readS16(u8, p) { const v = readU16(u8, p); return v < 32768 ? v : v - 65536; }
function readU32(u8, p) { return (u8[p] | (u8[p + 1] << 8) | (u8[p + 2] << 16) | (u8[p + 3] << 24)) >>> 0; }
function readS32(u8, p) { return (u8[p] | (u8[p + 1] << 8) | (u8[p + 2] << 16) | (u8[p + 3] << 24)) | 0; }

function decodeModRM(u8, p) {
  const b = u8[p++];
  const mod = (b >> 6) & 3;
  const reg = (b >> 3) & 7;
  const rm = b & 7;
  if (mod === 3) {
    return { isReg: true, reg, rm, next: p };
  }
  let base = rm;
  let index = -1;
  let scale = 0;
  let disp = 0;
  if (rm === 4) {
    const sib = u8[p++];
    scale = (sib >> 6) & 3;
    const idx = (sib >> 3) & 7;
    const b2 = sib & 7;
    index = (idx === 4) ? -1 : idx;
    if (b2 === 5 && mod === 0) {
      base = -1;
      disp = readS32(u8, p);
      p += 4;
    } else {
      base = b2;
    }
  } else if (rm === 5 && mod === 0) {
    base = -1;
    disp = readS32(u8, p);
    p += 4;
  }
  if (mod === 1) {
    disp = readS8(u8, p);
    p += 1;
  } else if (mod === 2) {
    disp = readS32(u8, p);
    p += 4;
  }
  return { isReg: false, reg, rm, base, index, scale, disp, next: p };
}

function decodeInsn(u8, pc, memLimit) {
  if (pc < 0x1000 || pc + 15 >= memLimit) return null;
  let p = pc;
  let op16 = false;
  let rep = 0;      // 0xF2 or 0xF3
  let seg = 0;      // segment override byte
  let lock = false;

  for (let i = 0; i < 4; i++) {
    const b = u8[p];
    if (b === 0x66) { op16 = true; p++; }
    else if (b === 0xF2 || b === 0xF3) { rep = b; p++; }
    else if (b === 0xF0) { lock = true; p++; }
    else if (b === 0x26 || b === 0x2E || b === 0x36 || b === 0x3E || b === 0x64 || b === 0x65) { seg = b; p++; }
    else if (b === 0x67) { return null; } // addr16 rare: bail function or fallback
    else break;
  }

  const op = u8[p++];
  const insn = { pc, op, op2: -1, op16, rep, seg, lock, modrm: null, imm: 0, imm2: 0, nextPc: 0, kind: 'fallback', target: 0 };

  // Helper to finalize
  const done = (kind, nextPc) => { insn.kind = kind; insn.nextPc = nextPc; return insn; };

  // Two-byte 0F xx opcodes
  if (op === 0x0F) {
    const op2 = u8[p++];
    insn.op2 = op2;

    // 0F 3F <u8> in-WASM HLE op
    if (op2 === 0x3F) {
      insn.imm = u8[p++];
      return done('hle', p);
    }
    // 0F 80..8F Jcc rel32
    if (op2 >= 0x80 && op2 <= 0x8F) {
      const rel = readS32(u8, p); p += 4;
      insn.target = (p + rel) >>> 0;
      return done('jcc', p);
    }
    // 0F 90..9F SETcc r/m8
    if (op2 >= 0x90 && op2 <= 0x9F) {
      insn.modrm = decodeModRM(u8, p);
      return done(seg ? 'fallback' : 'setcc', insn.modrm.next);
    }
    // 0F 40..4F CMOVcc r32, r/m32
    if (op2 >= 0x40 && op2 <= 0x4F) {
      insn.modrm = decodeModRM(u8, p);
      return done((op16 || seg) ? 'fallback' : 'cmovcc', insn.modrm.next);
    }
    // 0F AF IMUL r32, r/m32
    if (op2 === 0xAF) {
      insn.modrm = decodeModRM(u8, p);
      return done((op16 || seg) ? 'fallback' : 'imul_rm', insn.modrm.next);
    }
    // 0F B6 MOVZX r32, r/m8 | 0F B7 MOVZX r32, r/m16 | 0F BE MOVSX r32, r/m8 | 0F BF MOVSX r32, r/m16
    if (op2 === 0xB6 || op2 === 0xB7 || op2 === 0xBE || op2 === 0xBF) {
      insn.modrm = decodeModRM(u8, p);
      return done((op16 || seg) ? 'fallback' : 'movx', insn.modrm.next);
    }
    // 0F 1F multi-byte NOP
    if (op2 === 0x1F) {
      insn.modrm = decodeModRM(u8, p);
      return done('nop', insn.modrm.next);
    }
    // 0F C8..CF BSWAP r32
    if (op2 >= 0xC8 && op2 <= 0xCF) {
      return done('bswap', p);
    }
    // 0F A4/A5 SHLD, 0F AC/AD SHRD
    if (op2 === 0xA4 || op2 === 0xAC) {
      insn.modrm = decodeModRM(u8, p);
      insn.imm = u8[insn.modrm.next];
      return done('fallback', insn.modrm.next + 1);
    }
    if (op2 === 0xA5 || op2 === 0xAD) {
      insn.modrm = decodeModRM(u8, p);
      return done('fallback', insn.modrm.next);
    }
    // 0F A3 BT, 0F BC BSF, 0F BD BSR
    if (op2 === 0xA3 || op2 === 0xBC || op2 === 0xBD) {
      insn.modrm = decodeModRM(u8, p);
      return done((!op16 && !seg) ? (op2 === 0xA3 ? 'bt_rm' : 'bitscan') : 'fallback', insn.modrm.next);
    }
    // 0F AB / 0F B3 / 0F BB / 0F C0 / 0F C1 / 0F B0 / 0F B1 / 0F C7
    if (op2 === 0xAB || op2 === 0xB3 || op2 === 0xBB ||
        op2 === 0xC0 || op2 === 0xC1 ||
        op2 === 0xB0 || op2 === 0xB1 || op2 === 0xC7) {
      insn.modrm = decodeModRM(u8, p);
      return done('fallback', insn.modrm.next);
    }
    if (op2 === 0xBA) {
      insn.modrm = decodeModRM(u8, p);
      insn.imm = u8[insn.modrm.next];
      return done((!op16 && !seg && insn.modrm.reg === 4) ? 'bt_imm' : 'fallback', insn.modrm.next + 1);
    }
    // SSE/SSE2 ops with ModRM
    if (op2 === 0x10 || op2 === 0x11 || op2 === 0x28 || op2 === 0x29 ||
        op2 === 0x2A || op2 === 0x2C || op2 === 0x2D || op2 === 0x2E || op2 === 0x2F ||
        op2 === 0x51 || op2 === 0x54 || op2 === 0x55 || op2 === 0x56 || op2 === 0x57 ||
        op2 === 0x58 || op2 === 0x59 || op2 === 0x5A || op2 === 0x5B || op2 === 0x5C ||
        op2 === 0x5D || op2 === 0x5E || op2 === 0x5F || op2 === 0x6E || op2 === 0x7E) {
      insn.modrm = decodeModRM(u8, p);
      const liftableSse = !seg && (
        (rep === 0xF3 && (op2 === 0x10 || op2 === 0x11 || op2 === 0x2A || op2 === 0x2C || op2 === 0x51 || op2 === 0x58 || op2 === 0x59 || op2 === 0x5A || op2 === 0x5C || op2 === 0x5D || op2 === 0x5E || op2 === 0x5F)) ||
        (rep === 0xF2 && (op2 === 0x10 || op2 === 0x11 || op2 === 0x2A || op2 === 0x2C || op2 === 0x51 || op2 === 0x58 || op2 === 0x59 || op2 === 0x5A || op2 === 0x5C || op2 === 0x5D || op2 === 0x5E || op2 === 0x5F)) ||
        (!rep && !op16 && (op2 === 0x2E || op2 === 0x2F || op2 === 0x57 || op2 === 0x54 || op2 === 0x28 || op2 === 0x29 || op2 === 0x10 || op2 === 0x11)) ||
        (!rep && op16 && (op2 === 0x2E || op2 === 0x2F || op2 === 0x57))
      );
      return done(liftableSse ? 'sse' : 'fallback', insn.modrm.next);
    }
    if (op2 === 0xC2 || op2 === 0xC6 || op2 === 0x70) {
      insn.modrm = decodeModRM(u8, p);
      insn.imm = u8[insn.modrm.next];
      return done('fallback', insn.modrm.next + 1);
    }
    if (op2 === 0x31 || op2 === 0xA2 || op2 === 0x77) { // RDTSC, CPUID, EMMS
      return done('fallback', p);
    }
    // Unknown 0F opcode -> cannot safely find length, stop decoding block
    return null;
  }

  const segOk = (seg === 0 || seg === 0x64); // flat or fs:

  // ---- Single-byte opcodes ----
  // ALU r/m, r / r, r/m / al|eax, imm (0x00..0x3D)
  if ((op & 0xC0) === 0x00 && (op & 7) <= 5) {
    const sub = op & 7;
    if (sub <= 3) {
      insn.modrm = decodeModRM(u8, p);
      return done(segOk ? 'alu_rm' : 'fallback', insn.modrm.next);
    } else if (sub === 4) {
      insn.imm = u8[p++];
      return done('alu_imm_acc8', p);
    } else {
      if (op16) { insn.imm = readU16(u8, p); p += 2; return done('alu_imm_acc16', p); }
      insn.imm = readU32(u8, p); p += 4;
      return done('alu_imm_acc32', p);
    }
  }
  // INC/DEC r32 (0x40..0x4F)
  if (op >= 0x40 && op <= 0x4F) {
    return done(op16 ? 'fallback' : 'incdec_r', p);
  }
  // PUSH/POP r32 (0x50..0x5F)
  if (op >= 0x50 && op <= 0x5F) {
    return done(op16 ? 'fallback' : (op < 0x58 ? 'push_r' : 'pop_r'), p);
  }
  // PUSH imm32 / imm8
  if (op === 0x68) {
    if (op16) { insn.imm = readU16(u8, p); p += 2; return done('fallback', p); }
    insn.imm = readU32(u8, p); p += 4;
    return done('push_imm', p);
  }
  if (op === 0x6A) {
    insn.imm = readS8(u8, p) >>> 0; p += 1;
    return done(op16 ? 'fallback' : 'push_imm', p);
  }
  // IMUL r, r/m, imm32 / imm8
  if (op === 0x69) {
    insn.modrm = decodeModRM(u8, p);
    if (op16) { insn.imm = readS16(u8, insn.modrm.next); return done('fallback', insn.modrm.next + 2); }
    insn.imm = readS32(u8, insn.modrm.next);
    return done(seg ? 'fallback' : 'imul_imm', insn.modrm.next + 4);
  }
  if (op === 0x6B) {
    insn.modrm = decodeModRM(u8, p);
    insn.imm = readS8(u8, insn.modrm.next);
    return done((op16 || seg) ? 'fallback' : 'imul_imm', insn.modrm.next + 1);
  }
  // Jcc rel8 (0x70..0x7F)
  if (op >= 0x70 && op <= 0x7F) {
    const rel = readS8(u8, p); p += 1;
    insn.target = (p + rel) >>> 0;
    return done('jcc', p);
  }
  // 0x80 / 0x81 / 0x82 / 0x83 ALU r/m, imm
  if (op === 0x80 || op === 0x82) {
    insn.modrm = decodeModRM(u8, p);
    insn.imm = u8[insn.modrm.next];
    return done(segOk ? 'alu_rm_imm8' : 'fallback', insn.modrm.next + 1);
  }
  if (op === 0x81) {
    insn.modrm = decodeModRM(u8, p);
    if (op16) { insn.imm = readU16(u8, insn.modrm.next); return done(segOk ? 'alu_rm_imm16' : 'fallback', insn.modrm.next + 2); }
    insn.imm = readU32(u8, insn.modrm.next);
    return done(segOk ? 'alu_rm_imm32' : 'fallback', insn.modrm.next + 4);
  }
  if (op === 0x83) {
    insn.modrm = decodeModRM(u8, p);
    if (op16) { insn.imm = readS8(u8, insn.modrm.next) & 0xFFFF; return done(segOk ? 'alu_rm_imm16' : 'fallback', insn.modrm.next + 1); }
    insn.imm = readS8(u8, insn.modrm.next) >>> 0;
    return done(segOk ? 'alu_rm_imm32' : 'fallback', insn.modrm.next + 1);
  }
  // TEST r/m, r (0x84/0x85)
  if (op === 0x84 || op === 0x85) {
    insn.modrm = decodeModRM(u8, p);
    return done(segOk ? 'test_rm' : 'fallback', insn.modrm.next);
  }
  // XCHG r/m, r (0x86/0x87)
  if (op === 0x86 || op === 0x87) {
    insn.modrm = decodeModRM(u8, p);
    return done((op === 0x87 && !op16 && !seg && !lock) ? 'xchg_rm' : 'fallback', insn.modrm.next);
  }
  // MOV r/m, r & MOV r, r/m (0x88..0x8B)
  if (op >= 0x88 && op <= 0x8B) {
    insn.modrm = decodeModRM(u8, p);
    return done(segOk ? 'mov_rm' : 'fallback', insn.modrm.next);
  }
  // LEA r32, m (0x8D)
  if (op === 0x8D) {
    insn.modrm = decodeModRM(u8, p);
    return done((op16 || insn.modrm.isReg) ? 'fallback' : 'lea', insn.modrm.next);
  }
  // POP r/m32 (0x8F)
  if (op === 0x8F) {
    insn.modrm = decodeModRM(u8, p);
    return done((!op16 && segOk && insn.modrm.reg === 0) ? 'pop_rm' : 'fallback', insn.modrm.next);
  }
  // NOP (0x90) & XCHG eax, r32 (0x91..0x97)
  if (op === 0x90) return done('nop', p);
  if (op >= 0x91 && op <= 0x97) return done(op16 ? 'fallback' : 'xchg_eax', p);
  // CWDE / CDQ (0x98 / 0x99)
  if (op === 0x98) return done(op16 ? 'fallback' : 'cwde', p);
  if (op === 0x99) return done(op16 ? 'fallback' : 'cdq', p);
  // SAHF / LAHF (0x9E / 0x9F)
  if (op === 0x9E) return done('sahf', p);
  if (op === 0x9F) return done('lahf', p);
  // MOV AL/EAX, moffs / MOV moffs, AL/EAX (0xA0..0xA3)
  if (op >= 0xA0 && op <= 0xA3) {
    insn.imm = readU32(u8, p); p += 4;
    const is8 = (op & 1) === 0;
    return done((segOk && (is8 || !op16)) ? 'mov_moffs' : 'fallback', p);
  }
  // String ops: lift REP MOVSB/MOVSD/STOSB/STOSD natively with bulk-memory!
  if ((op === 0xA4 || op === 0xA5 || op === 0xAA || op === 0xAB) && rep === 0xF3 && !op16 && !seg) {
    return done('rep_str', p);
  }
  if ((op >= 0xA4 && op <= 0xA7) || (op >= 0xAA && op <= 0xAF)) {
    return done('fallback', p);
  }
  // TEST AL/EAX, imm (0xA8 / 0xA9)
  if (op === 0xA8) { insn.imm = u8[p++]; return done('test_acc8', p); }
  if (op === 0xA9) {
    if (op16) { insn.imm = readU16(u8, p); p += 2; return done('test_acc16', p); }
    insn.imm = readU32(u8, p); p += 4;
    return done('test_acc32', p);
  }
  // MOV r8, imm8 (0xB0..0xB7)
  if (op >= 0xB0 && op <= 0xB7) { insn.imm = u8[p++]; return done('mov_r8_imm', p); }
  // MOV r16/r32, imm (0xB8..0xBF)
  if (op >= 0xB8 && op <= 0xBF) {
    if (op16) { insn.imm = readU16(u8, p); p += 2; return done('mov_r16_imm', p); }
    insn.imm = readU32(u8, p); p += 4;
    return done('mov_r32_imm', p);
  }
  // Shift/rotate r/m, imm8 (0xC0 / 0xC1)
  if (op === 0xC0 || op === 0xC1) {
    insn.modrm = decodeModRM(u8, p);
    insn.imm = u8[insn.modrm.next];
    const ok = !seg && (op === 0xC0 || !op16) && (insn.modrm.reg === 4 || insn.modrm.reg === 5 || insn.modrm.reg === 7);
    return done(ok ? 'shift_imm' : 'fallback', insn.modrm.next + 1);
  }
  // RET imm16 / RET (0xC2 / 0xC3)
  if (op === 0xC2) { insn.imm = readU16(u8, p); p += 2; return done('ret', p); }
  if (op === 0xC3) { insn.imm = 0; return done('ret', p); }
  // MOV r/m8, imm8 (0xC6) / MOV r/m32, imm32 (0xC7)
  if (op === 0xC6) {
    insn.modrm = decodeModRM(u8, p);
    insn.imm = u8[insn.modrm.next];
    return done((segOk && insn.modrm.reg === 0) ? 'mov_rm_imm8' : 'fallback', insn.modrm.next + 1);
  }
  if (op === 0xC7) {
    insn.modrm = decodeModRM(u8, p);
    if (op16) { insn.imm = readU16(u8, insn.modrm.next); return done((segOk && insn.modrm.reg === 0) ? 'mov_rm_imm16' : 'fallback', insn.modrm.next + 2); }
    insn.imm = readU32(u8, insn.modrm.next);
    return done((segOk && insn.modrm.reg === 0) ? 'mov_rm_imm32' : 'fallback', insn.modrm.next + 4);
  }
  // LEAVE (0xC9)
  if (op === 0xC9) return done('leave', p);
  // INT3 (0xCC) -> end of function / padding
  if (op === 0xCC) return null;
  // Shift/rotate by 1 or CL (0xD0..0xD3)
  if (op >= 0xD0 && op <= 0xD3) {
    insn.modrm = decodeModRM(u8, p);
    const is8 = (op & 1) === 0;
    const ok = !seg && (is8 || !op16) && (insn.modrm.reg === 4 || insn.modrm.reg === 5 || insn.modrm.reg === 7);
    return done(ok ? 'shift_1cl' : 'fallback', insn.modrm.next);
  }
  // x87 FPU (0xD8..0xDF)
  if (op >= 0xD8 && op <= 0xDF) {
    insn.modrm = decodeModRM(u8, p);
    return done(seg ? 'fallback' : 'fpu', insn.modrm.next);
  }
  // CALL rel32 (0xE8)
  if (op === 0xE8) {
    const rel = readS32(u8, p); p += 4;
    insn.target = (p + rel) >>> 0;
    return done('call_rel', p);
  }
  // JMP rel32 (0xE9) / JMP rel8 (0xEB)
  if (op === 0xE9) {
    const rel = readS32(u8, p); p += 4;
    insn.target = (p + rel) >>> 0;
    return done('jmp_rel', p);
  }
  if (op === 0xEB) {
    const rel = readS8(u8, p); p += 1;
    insn.target = (p + rel) >>> 0;
    return done('jmp_rel', p);
  }
  // WAIT / FWAIT (0x9B) / CLD / STD / CLC / STC
  if (op === 0x9B) return done('nop', p);
  if (op === 0xFC || op === 0xFD || op === 0xF8 || op === 0xF9) return done('flag_op', p);
  // Group 3: 0xF6 (8-bit) / 0xF7 (32-bit)
  if (op === 0xF6) {
    insn.modrm = decodeModRM(u8, p);
    if (insn.modrm.reg === 0 || insn.modrm.reg === 1) {
      insn.imm = u8[insn.modrm.next];
      return done(segOk ? 'test_rm_imm8' : 'fallback', insn.modrm.next + 1);
    }
    return done('fallback', insn.modrm.next);
  }
  if (op === 0xF7) {
    insn.modrm = decodeModRM(u8, p);
    if (insn.modrm.reg === 0 || insn.modrm.reg === 1) {
      if (op16) { insn.imm = readU16(u8, insn.modrm.next); return done(segOk ? 'test_rm_imm16' : 'fallback', insn.modrm.next + 2); }
      insn.imm = readU32(u8, insn.modrm.next);
      return done(segOk ? 'test_rm_imm32' : 'fallback', insn.modrm.next + 4);
    }
    const ok = !seg && !op16 && (insn.modrm.reg >= 2 && insn.modrm.reg <= 7);
    return done(ok ? 'grp3_32' : 'fallback', insn.modrm.next);
  }
  // Group 4 (0xFE): INC/DEC r/m8
  if (op === 0xFE) {
    insn.modrm = decodeModRM(u8, p);
    return done('fallback', insn.modrm.next);
  }
  // Group 5 (0xFF): INC/DEC/CALL/JMP/PUSH r/m32
  if (op === 0xFF) {
    insn.modrm = decodeModRM(u8, p);
    const r = insn.modrm.reg;
    if (r === 2) return done(segOk ? 'call_rm' : 'fallback', insn.modrm.next);
    if (r === 4) return done('jmp_rm', insn.modrm.next); // indirect jmp exits JIT (e.g. switch table / tail call)
    if (r === 6) return done((segOk && !op16) ? 'push_rm' : 'fallback', insn.modrm.next);
    if (r === 0 || r === 1) return done((segOk && !op16) ? 'incdec_rm' : 'fallback', insn.modrm.next);
    return done('fallback', insn.modrm.next);
  }

  return null;
}

// ---- Flag Liveness Analysis ----
const F_CF = 1;
const F_PF = 2;
const F_ZF = 4;
const F_SF = 8;
const F_OF = 16;
const F_ALL = 31;

const CC_USE_FLAGS = [
  F_OF, F_OF,                   // 0:O, 1:NO
  F_CF, F_CF,                   // 2:B, 3:AE
  F_ZF, F_ZF,                   // 4:E, 5:NE
  F_CF | F_ZF, F_CF | F_ZF,     // 6:BE, 7:A
  F_SF, F_SF,                   // 8:S, 9:NS
  F_PF, F_PF,                   // 10:P, 11:NP
  F_SF | F_OF, F_SF | F_OF,     // 12:L, 13:GE
  F_ZF | F_SF | F_OF, F_ZF | F_SF | F_OF, // 14:LE, 15:G
];

function insnFlagUseDef(ins) {
  switch (ins.kind) {
    case 'jcc':
      return { use: CC_USE_FLAGS[(ins.op === 0x0F ? ins.op2 : ins.op) & 15], def: 0 };
    case 'cmovcc':
    case 'setcc':
      return { use: CC_USE_FLAGS[ins.op2 & 15], def: 0 };
    case 'alu_rm':
    case 'alu_imm_acc8':
    case 'alu_imm_acc16':
    case 'alu_imm_acc32': {
      const aop = (ins.op >> 3) & 7;
      return { use: (aop === 2 || aop === 3) ? F_CF : 0, def: F_ALL };
    }
    case 'alu_rm_imm8':
    case 'alu_rm_imm16':
    case 'alu_rm_imm32': {
      const aop = ins.modrm.reg;
      return { use: (aop === 2 || aop === 3) ? F_CF : 0, def: F_ALL };
    }
    case 'incdec_r':
    case 'incdec_rm':
      return { use: 0, def: F_PF | F_ZF | F_SF | F_OF };
    case 'test_rm':
    case 'test_acc8':
    case 'test_acc16':
    case 'test_acc32':
    case 'test_rm_imm8':
    case 'test_rm_imm16':
    case 'test_rm_imm32':
      return { use: 0, def: F_ALL };
    case 'imul_rm':
    case 'imul_imm':
      return { use: 0, def: F_CF | F_OF };
    case 'grp3_32': {
      const r = ins.modrm.reg;
      if (r === 3) return { use: 0, def: F_ALL };
      if (r === 4 || r === 5) return { use: 0, def: F_CF | F_OF };
      return { use: 0, def: 0 };
    }
    case 'shift_imm':
      return (ins.imm & 31) === 0 ? { use: 0, def: 0 } : { use: 0, def: F_ALL };
    case 'shift_1cl':
      return ins.op <= 0xD1 ? { use: 0, def: F_ALL } : { use: F_ALL, def: 0 };
    case 'sahf':
      return { use: 0, def: F_CF | F_PF | F_ZF | F_SF };
    case 'lahf':
      return { use: F_CF | F_PF | F_ZF | F_SF, def: 0 };
    case 'flag_op':
      return (ins.op === 0xF8 || ins.op === 0xF9) ? { use: 0, def: F_CF } : { use: 0, def: 0 };
    case 'bitscan':
      return { use: 0, def: F_ZF };
    case 'bt_rm':
    case 'bt_imm':
      return { use: 0, def: F_CF };
    case 'sse':
      return (!ins.rep && (ins.op2 === 0x2E || ins.op2 === 0x2F)) ? { use: 0, def: F_ALL } : { use: 0, def: 0 };
    case 'fpu': {
      const m = ins.modrm;
      if (m && m.isReg && ((ins.op === 0xDB || ins.op === 0xDF) && (m.reg === 5 || m.reg === 6))) {
        return { use: 0, def: F_ALL };
      }
      // Conservative for rare unlifted FPU ops that may hit fallback
      return { use: F_ALL, def: 0 };
    }
    case 'call_rel':
    case 'call_rm':
      return { use: 0, def: F_ALL };
    case 'fallback':
    case 'rep_str':
      return { use: F_ALL, def: 0 };
    default:
      return { use: 0, def: 0 };
  }
}

function computeFlagLiveness(cfg) {
  const blocks = cfg.blocks;
  const N = blocks.length;
  // Determine which flags this function can ever modify
  let writtenFlags = 0;
  for (const b of blocks) {
    for (const ins of b.insns) {
      if (ins.kind === 'fallback' || ins.kind === 'fpu') {
        writtenFlags = F_ALL;
        break;
      }
      const ud = insnFlagUseDef(ins);
      writtenFlags |= ud.def;
    }
    if (writtenFlags === F_ALL) break;
  }
  cfg.writtenFlags = writtenFlags;

  // Compute block successors
  const succs = new Array(N);
  const exitsBlock = new Uint8Array(N);
  for (let bi = 0; bi < N; bi++) {
    const insns = blocks[bi].insns;
    const last = insns[insns.length - 1];
    const s = [];
    if (!last) {
      exitsBlock[bi] = 1;
    } else if (last.kind === 'ret' || last.kind === 'hle') {
      exitsBlock[bi] = 1;
    } else if (last.kind === 'jmp_rm') {
      exitsBlock[bi] = 1;
      if (last.jumpTable) {
        for (const t of last.jumpTable.targets) {
          const ti = cfg.blockIndexByPc.get(t);
          if (ti !== undefined) s.push(ti);
        }
      }
    } else if (last.kind === 'jmp_rel') {
      const ti = cfg.blockIndexByPc.get(last.target);
      if (ti !== undefined) s.push(ti);
      else exitsBlock[bi] = 1;
    } else if (last.kind === 'jcc') {
      const ti = cfg.blockIndexByPc.get(last.target);
      if (ti !== undefined) s.push(ti);
      else exitsBlock[bi] = 1;
      const fi = cfg.blockIndexByPc.get(last.nextPc);
      if (fi !== undefined) s.push(fi);
      else exitsBlock[bi] = 1;
    } else {
      const fi = cfg.blockIndexByPc.get(last.nextPc);
      if (fi !== undefined) s.push(fi);
      else exitsBlock[bi] = 1;
    }
    succs[bi] = s;
  }

  // Iterative backward dataflow
  const liveIn = new Uint8Array(N);
  const liveOut = new Uint8Array(N);
  let changed = true;
  let iter = 0;
  while (changed && iter++ < 32) {
    changed = false;
    for (let bi = N - 1; bi >= 0; bi--) {
      let out = exitsBlock[bi] ? writtenFlags : 0;
      for (const si of succs[bi]) out |= liveIn[si];
      liveOut[bi] = out;
      let cur = out;
      const insns = blocks[bi].insns;
      for (let i = insns.length - 1; i >= 0; i--) {
        const ud = insnFlagUseDef(insns[i]);
        cur = ud.use | (cur & ~ud.def);
      }
      if (cur !== liveIn[bi]) {
        liveIn[bi] = cur;
        changed = true;
      }
    }
  }

  // Stamp per-instruction liveAfter mask
  for (let bi = 0; bi < N; bi++) {
    let cur = liveOut[bi];
    const insns = blocks[bi].insns;
    for (let i = insns.length - 1; i >= 0; i--) {
      insns[i].liveAfter = cur;
      const ud = insnFlagUseDef(insns[i]);
      cur = ud.use | (cur & ~ud.def);
      insns[i].liveBefore = cur;
    }
  }
  cfg.entryLiveFlags = liveIn[0];
}

// ---- CFG Discovery ----
// Discovers basic blocks reachable from entryEip within [minAddr, maxAddr),
// including MSVC switch jump tables (jmp dword ptr [reg*4 + disp32]).
function discoverCFG(u8, entryEip, memLimit, maxEndAddr = 0) {
  const MAX_INSNS = 8192;
  const MAX_BLOCKS = 1024;
  const spanMin = entryEip;
  const spanMax = maxEndAddr > entryEip ? Math.min(maxEndAddr, entryEip + 32768) : (entryEip + 12288);

  // First pass: decode all reachable instructions from entryEip
  const insnByPc = new Map();
  const blockLeaders = new Set([entryEip]);
  const queue = [entryEip];
  let totalInsns = 0;

  while (queue.length > 0 && totalInsns < MAX_INSNS) {
    let pc = queue.shift();
    while (pc >= spanMin && pc < spanMax && totalInsns < MAX_INSNS) {
      if (insnByPc.has(pc)) break;
      const insn = decodeInsn(u8, pc, memLimit);
      if (!insn) break;
      insnByPc.set(pc, insn);
      totalInsns++;

      if (insn.kind === 'ret' || insn.kind === 'hle') {
        break;
      }
      if (insn.kind === 'jmp_rm') {
        // Detect MSVC switch jump table: FF 24 <sib scale=4 base=none> <disp32>
        const m = insn.modrm;
        if (m && !m.isReg && m.base < 0 && m.index >= 0 && m.scale === 2 && !insn.seg) {
          const tblAddr = m.disp >>> 0;
          if (tblAddr >= 0x00401000 && tblAddr + 8 <= memLimit && tblAddr < 0x00D00000) {
            const targets = [];
            for (let ti = 0; ti < 256 && tblAddr + ti * 4 + 4 <= memLimit; ti++) {
              const t = readU32(u8, tblAddr + ti * 4);
              if (t >= spanMin && t < spanMax) targets.push(t);
              else break;
            }
            if (targets.length >= 2) {
              insn.jumpTable = { reg: m.index, tblAddr, targets };
              for (const t of targets) {
                blockLeaders.add(t);
                if (!insnByPc.has(t)) queue.push(t);
              }
            }
          }
        }
        break;
      }
      if (insn.kind === 'jmp_rel') {
        if (insn.target >= spanMin && insn.target < spanMax) {
          blockLeaders.add(insn.target);
          if (!insnByPc.has(insn.target)) queue.push(insn.target);
        }
        break;
      }
      if (insn.kind === 'jcc') {
        if (insn.target >= spanMin && insn.target < spanMax) {
          blockLeaders.add(insn.target);
          if (!insnByPc.has(insn.target)) queue.push(insn.target);
        }
        blockLeaders.add(insn.nextPc);
        pc = insn.nextPc;
        continue;
      }
      pc = insn.nextPc;
    }
  }

  if (totalInsns < 1) return null;

  // Build sorted basic blocks
  const leaders = Array.from(blockLeaders)
    .filter((addr) => insnByPc.has(addr))
    .sort((a, b) => a - b);
  if (leaders.length === 0 || leaders.length > MAX_BLOCKS) return null;

  // Ensure entryEip is block 0
  const entryIdx = leaders.indexOf(entryEip);
  if (entryIdx < 0) return null;
  if (entryIdx > 0) {
    leaders.splice(entryIdx, 1);
    leaders.unshift(entryEip);
  }

  const blockIndexByPc = new Map();
  leaders.forEach((addr, idx) => blockIndexByPc.set(addr, idx));

  const blocks = [];
  for (let bi = 0; bi < leaders.length; bi++) {
    const startPc = leaders[bi];
    const insns = [];
    let pc = startPc;
    while (true) {
      const insn = insnByPc.get(pc);
      if (!insn) break;
      insns.push(insn);
      if (insn.kind === 'ret' || insn.kind === 'jmp_rm' || insn.kind === 'jmp_rel' || insn.kind === 'jcc' || insn.kind === 'hle') {
        break;
      }
      pc = insn.nextPc;
      if (blockIndexByPc.has(pc)) break;
    }
    blocks.push({ idx: bi, startPc, insns });
  }

  // Permissive profitability filter: lift tiny hot helpers (CFastBuffer::operator[], GetCount, etc.)
  // AND large engine functions (track loaders, mesh builders, physics, D3D9 loops)
  let liftedCount = 0;
  let totalCount = 0;
  for (const b of blocks) {
    for (const ins of b.insns) {
      totalCount++;
      if (ins.kind !== 'fallback') liftedCount++;
    }
  }
  if (totalCount < 1) return null;
  if (liftedCount * 100 < totalCount * 65) return null;

  const cfg = { entryEip, blocks, blockIndexByPc, totalCount, writtenFlags: F_ALL, entryLiveFlags: F_ALL };
  computeFlagLiveness(cfg);
  return cfg;
}

// ---- WebAssembly Codegen Emitter for One Function ----
class WasmFuncEmitter {
  constructor(cfg, hleMap, opts = null) {
    this.cfg = cfg;
    this.hleMap = hleMap; // Map<addr, hleId>
    this.u8 = opts ? opts.u8 : null;
    this.compiled = opts ? opts.compiled : null;   // Map<eip, tableSlot>
    this.batchMap = opts ? opts.batchMap : null;   // Map<eip, batchIndex>
    this.leafCfgs = opts ? opts.leafCfgs : null;   // Map<eip, single-block leaf CFG>
    this.b = new ByteBuf(1024);
    this.multiBlock = cfg.blocks.length > 1;
    this.depthToDispatch = 0;
    this.depthToExit = 0;
    this.vFpu = []; // compile-time virtual x87 stack of WASM f64 locals (L_VF0..L_VF7)
  }

  _lookupHle(addr) {
    if (this.hleMap) {
      const id = this.hleMap.get(addr);
      if (id !== undefined) return { id, fallEip: (addr + 3) >>> 0 };
    }
    if (this.u8 && addr >= 0x400000 && addr + 2 < this.u8.length) {
      if (this.u8[addr] === 0x0F && this.u8[addr + 1] === 0x3F) {
        return { id: this.u8[addr + 2], fallEip: (addr + 3) >>> 0 };
      }
      // Recognize 5-byte trampoline E9 rel32 -> 0F 3F <id> in HLE stub area (0x01910000..0x01914000)
      if (this.u8[addr] === 0xE9 && addr + 5 <= this.u8.length) {
        const rel = (this.u8[addr + 1] | (this.u8[addr + 2] << 8) | (this.u8[addr + 3] << 16) | (this.u8[addr + 4] << 24)) | 0;
        const stub = (addr + 5 + rel) >>> 0;
        if (stub >= 0x01910000 && stub + 3 < 0x01914000 &&
            this.u8[stub] === 0x0F && this.u8[stub + 1] === 0x3F) {
          return { id: this.u8[stub + 2], fallEip: (stub + 3) >>> 0 };
        }
      }
    }
    return undefined;
  }

  // Raw WASM opcode helpers
  op(c) { this.b.u8(c); }
  getL(i) { this.b.u8(0x20); this.b.uleb(i); }
  setL(i) { this.b.u8(0x21); this.b.uleb(i); }
  teeL(i) { this.b.u8(0x22); this.b.uleb(i); }
  i32c(v) { this.b.u8(0x41); this.b.sleb(v | 0); }
  i64c(v) { this.b.u8(0x42); this.b.sleb64(v); }
  f64c(v) { this.b.u8(0x44); this.b.f64(v); }
  load32(off = 0) { this.b.u8(0x28); this.b.u8(0); this.b.uleb(off >>> 0); }
  load64(off = 0) { this.b.u8(0x29); this.b.u8(0); this.b.uleb(off >>> 0); }
  loadF32(off = 0) { this.b.u8(0x2A); this.b.u8(0); this.b.uleb(off >>> 0); }
  loadF64(off = 0) { this.b.u8(0x2B); this.b.u8(0); this.b.uleb(off >>> 0); }
  load8u(off = 0) { this.b.u8(0x2D); this.b.u8(0); this.b.uleb(off >>> 0); }
  load8s(off = 0) { this.b.u8(0x2C); this.b.u8(0); this.b.uleb(off >>> 0); }
  load16u(off = 0) { this.b.u8(0x2F); this.b.u8(0); this.b.uleb(off >>> 0); }
  load16s(off = 0) { this.b.u8(0x2E); this.b.u8(0); this.b.uleb(off >>> 0); }
  store32(off = 0) { this.b.u8(0x36); this.b.u8(0); this.b.uleb(off >>> 0); }
  store64(off = 0) { this.b.u8(0x37); this.b.u8(0); this.b.uleb(off >>> 0); }
  storeF32(off = 0) { this.b.u8(0x38); this.b.u8(0); this.b.uleb(off >>> 0); }
  storeF64(off = 0) { this.b.u8(0x39); this.b.u8(0); this.b.uleb(off >>> 0); }
  store8(off = 0) { this.b.u8(0x3A); this.b.u8(0); this.b.uleb(off >>> 0); }
  store16(off = 0) { this.b.u8(0x3B); this.b.u8(0); this.b.uleb(off >>> 0); }
  call(fn) { this.b.u8(0x10); this.b.uleb(fn); }
  callIndirect(typeIdx = 3, tblIdx = 0) { this.b.u8(0x11); this.b.uleb(typeIdx); this.b.uleb(tblIdx); }
  br(d) { this.b.u8(0x0C); this.b.uleb(d); }
  brIf(d) { this.b.u8(0x0D); this.b.uleb(d); }
  block(t = 0x40) { this.b.u8(0x02); this.b.u8(t); }
  loop(t = 0x40) { this.b.u8(0x03); this.b.u8(t); }
  ifOp(t = 0x40) { this.b.u8(0x04); this.b.u8(t); }
  elseOp() { this.b.u8(0x05); }
  end() { this.b.u8(0x0B); }

  // Sync GPRs + live flags in from CpuState
  emitSyncIn(flagMask = F_ALL) {
    for (let r = 0; r < 8; r++) {
      this.getL(L_C); this.load32(OFF_GPR + r * 4); this.setL(L_EAX + r);
    }
    if (flagMask) {
      this.getL(L_C); this.load32(OFF_EFLAGS); this.setL(L_T0);
      if (flagMask & F_CF) { this.getL(L_T0); this.i32c(1); this.op(0x71); this.setL(L_CF); }
      if (flagMask & F_ZF) { this.getL(L_T0); this.i32c(0x40); this.op(0x71); this.i32c(0); this.op(0x47); this.setL(L_ZF); }
      if (flagMask & F_SF) { this.getL(L_T0); this.i32c(0x80); this.op(0x71); this.i32c(0); this.op(0x47); this.setL(L_SF); }
      if (flagMask & F_OF) { this.getL(L_T0); this.i32c(0x800); this.op(0x71); this.i32c(0); this.op(0x47); this.setL(L_OF); }
      if (flagMask & F_PF) { this.getL(L_T0); this.i32c(0x04); this.op(0x71); this.i32c(0); this.op(0x47); this.setL(L_PF); }
    }
  }

  // Sync GPRs + modified flags + pending insn delta out to CpuState
  emitSyncOut(flagMask = this.cfg.writtenFlags) {
    this.emitFlushInsnCount();
    for (let r = 0; r < 8; r++) {
      this.getL(L_C); this.getL(L_EAX + r); this.store32(OFF_GPR + r * 4);
    }
    if (flagMask) {
      let clearBits = 0;
      if (flagMask & F_CF) clearBits |= 0x001;
      if (flagMask & F_PF) clearBits |= 0x004;
      if (flagMask & F_ZF) clearBits |= 0x040;
      if (flagMask & F_SF) clearBits |= 0x080;
      if (flagMask & F_OF) clearBits |= 0x800;
      this.getL(L_C);
      this.getL(L_C); this.load32(OFF_EFLAGS); this.i32c(~clearBits); this.op(0x71);
      if (flagMask & F_CF) { this.getL(L_CF); this.op(0x72); }
      if (flagMask & F_PF) { this.getL(L_PF); this.i32c(2); this.op(0x74); this.op(0x72); }
      if (flagMask & F_ZF) { this.getL(L_ZF); this.i32c(6); this.op(0x74); this.op(0x72); }
      if (flagMask & F_SF) { this.getL(L_SF); this.i32c(7); this.op(0x74); this.op(0x72); }
      if (flagMask & F_OF) { this.getL(L_OF); this.i32c(11); this.op(0x74); this.op(0x72); }
      this.store32(OFF_EFLAGS);
    }
  }

  emitAddInsnCount(n) {
    if (n <= 0) return;
    this.getL(L_INSN_DELTA); this.i32c(n); this.op(0x6A); this.setL(L_INSN_DELTA);
  }

  emitFlushInsnCount() {
    this.getL(L_INSN_DELTA);
    this.ifOp();
      this.getL(L_INSN_DELTA); this.op(0xAD); this.setL(L_T64); // i64.extend_i32_u
      this.getL(L_C);
      this.getL(L_C); this.load64(OFF_INSN_COUNT);
      this.getL(L_T64); this.op(0x7C); // i64.add
      this.store64(OFF_INSN_COUNT);
      this.getL(L_C);
      this.getL(L_C); this.load64(OFF_TSC);
      this.getL(L_T64); this.i64c(2); this.op(0x86); this.op(0x7C); // (delta << 2) + tsc
      this.store64(OFF_TSC);
      this.i32c(0); this.setL(L_INSN_DELTA);
    this.end();
  }

  emitExitWithEip(eip) {
    this.emitSyncOut();
    this.getL(L_C); this.i32c(eip); this.store32(OFF_EIP);
    this.br(this.depthToExit);
  }

  // Push effective address of ModRM onto WASM stack (with optional fs: segment base)
  emitAddr(m, seg = 0) {
    let hasTerm = false;
    if (m.base >= 0) {
      this.getL(L_EAX + m.base);
      hasTerm = true;
    }
    if (m.index >= 0) {
      this.getL(L_EAX + m.index);
      if (m.scale > 0) { this.i32c(m.scale); this.op(0x74); } // shl
      if (hasTerm) this.op(0x6A); // i32.add
      hasTerm = true;
    }
    if (m.disp !== 0 || !hasTerm) {
      this.i32c(m.disp);
      if (hasTerm) this.op(0x6A);
    }
    if (seg === 0x64) {
      this.getL(L_C); this.load32(OFF_FS_BASE); this.op(0x6A);
    }
  }

  // Read 8-bit register (0..3=AL..BL, 4..7=AH..BH) onto stack
  emitGetR8(r) {
    if (r < 4) {
      this.getL(L_EAX + r); this.i32c(0xFF); this.op(0x71);
    } else {
      this.getL(L_EAX + (r - 4)); this.i32c(8); this.op(0x76); this.i32c(0xFF); this.op(0x71);
    }
  }

  // Set 8-bit register from top of stack (consumes 1 i32)
  emitSetR8(r) {
    this.setL(L_T3);
    if (r < 4) {
      this.getL(L_EAX + r); this.i32c(~0xFF); this.op(0x71);
      this.getL(L_T3); this.i32c(0xFF); this.op(0x71);
      this.op(0x72); this.setL(L_EAX + r);
    } else {
      this.getL(L_EAX + (r - 4)); this.i32c(~0xFF00); this.op(0x71);
      this.getL(L_T3); this.i32c(0xFF); this.op(0x71); this.i32c(8); this.op(0x74);
      this.op(0x72); this.setL(L_EAX + (r - 4));
    }
  }

  // Read/Set 16-bit register (low 16 bits of r32)
  emitGetR16(r) {
    this.getL(L_EAX + r); this.i32c(0xFFFF); this.op(0x71);
  }
  emitSetR16(r) {
    this.setL(L_T3);
    this.getL(L_EAX + r); this.i32c(~0xFFFF); this.op(0x71);
    this.getL(L_T3); this.i32c(0xFFFF); this.op(0x71);
    this.op(0x72); this.setL(L_EAX + r);
  }

  emitReadRm32(m, seg = 0) {
    if (m.isReg) this.getL(L_EAX + m.rm);
    else { this.emitAddr(m, seg); this.load32(0); }
  }
  emitReadRm16(m, seg = 0) {
    if (m.isReg) this.emitGetR16(m.rm);
    else { this.emitAddr(m, seg); this.load16u(0); }
  }
  emitReadRm8(m, seg = 0) {
    if (m.isReg) this.emitGetR8(m.rm);
    else { this.emitAddr(m, seg); this.load8u(0); }
  }

  // Compute parity flag of low byte of local `valLoc`
  emitSetPF(valLoc) {
    this.getL(valLoc); this.i32c(0xFF); this.op(0x71);
    this.op(0x69); // i32.popcnt
    this.i32c(1); this.op(0x71);
    this.i32c(1); this.op(0x73);
    this.setL(L_PF);
  }

  // Set only the live ZF/SF/PF flags for 32/16/8-bit result in `resLoc`
  emitSetZSP32(resLoc, live = F_ALL) {
    if (live & F_ZF) { this.getL(resLoc); this.op(0x45); this.setL(L_ZF); }
    if (live & F_SF) { this.getL(resLoc); this.i32c(31); this.op(0x76); this.setL(L_SF); }
    if (live & F_PF) this.emitSetPF(resLoc);
  }
  emitSetZSP16(resLoc, live = F_ALL) {
    if (live & F_ZF) { this.getL(resLoc); this.op(0x45); this.setL(L_ZF); }
    if (live & F_SF) { this.getL(resLoc); this.i32c(15); this.op(0x76); this.i32c(1); this.op(0x71); this.setL(L_SF); }
    if (live & F_PF) this.emitSetPF(resLoc);
  }
  emitSetZSP8(resLoc, live = F_ALL) {
    if (live & F_ZF) { this.getL(resLoc); this.op(0x45); this.setL(L_ZF); }
    if (live & F_SF) { this.getL(resLoc); this.i32c(7); this.op(0x76); this.i32c(1); this.op(0x71); this.setL(L_SF); }
    if (live & F_PF) this.emitSetPF(resLoc);
  }

  // Emit 32-bit ALU op (0=ADD,1=OR,2=ADC,3=SBB,4=AND,5=SUB,6=XOR,7=CMP) with dead-flag elimination!
  emitAlu32(aluOp, live = F_ALL) {
    if (aluOp === 0 || aluOp === 2) {
      if ((live & F_CF) === 0) {
        // Fast pure 32-bit path (zero i64 widening!)
        this.getL(L_T0); this.getL(L_T1); this.op(0x6A);
        if (aluOp === 2) { this.getL(L_CF); this.op(0x6A); }
        this.setL(L_T2);
      } else {
        this.getL(L_T0); this.op(0xAD);
        this.getL(L_T1); this.op(0xAD);
        this.op(0x7C);
        if (aluOp === 2) { this.getL(L_CF); this.op(0xAD); this.op(0x7C); }
        this.teeL(L_T64);
        this.op(0xA7); this.setL(L_T2);
        this.getL(L_T64); this.i64c(32); this.op(0x88); this.op(0xA7); this.setL(L_CF);
      }
      if (live & F_OF) {
        this.getL(L_T0); this.getL(L_T1); this.op(0x73); this.i32c(-1); this.op(0x73);
        this.getL(L_T0); this.getL(L_T2); this.op(0x73);
        this.op(0x71); this.i32c(31); this.op(0x76); this.setL(L_OF);
      }
      if (live & (F_ZF | F_SF | F_PF)) this.emitSetZSP32(L_T2, live);
    } else if (aluOp === 5 || aluOp === 7 || aluOp === 3) {
      if ((live & F_CF) === 0) {
        this.getL(L_T0); this.getL(L_T1); this.op(0x6B);
        if (aluOp === 3) { this.getL(L_CF); this.op(0x6B); }
        this.setL(L_T2);
      } else if (aluOp !== 3) {
        // Fast 32-bit SUB/CMP CF: (a <u b) -> single i32.lt_u (0x49)! Zero i64 widening!
        this.getL(L_T0); this.getL(L_T1); this.op(0x6B); this.setL(L_T2);
        this.getL(L_T0); this.getL(L_T1); this.op(0x49); this.setL(L_CF);
      } else {
        this.getL(L_T0); this.op(0xAD);
        this.getL(L_T1); this.op(0xAD);
        this.op(0x7D);
        this.getL(L_CF); this.op(0xAD); this.op(0x7D);
        this.teeL(L_T64);
        this.op(0xA7); this.setL(L_T2);
        this.getL(L_T64); this.i64c(32); this.op(0x88); this.op(0xA7); this.i32c(1); this.op(0x71); this.setL(L_CF);
      }
      if (live & F_OF) {
        this.getL(L_T0); this.getL(L_T1); this.op(0x73);
        this.getL(L_T0); this.getL(L_T2); this.op(0x73);
        this.op(0x71); this.i32c(31); this.op(0x76); this.setL(L_OF);
      }
      if (live & (F_ZF | F_SF | F_PF)) this.emitSetZSP32(L_T2, live);
    } else {
      this.getL(L_T0); this.getL(L_T1);
      this.op(aluOp === 1 ? 0x72 : aluOp === 4 ? 0x71 : 0x73);
      this.setL(L_T2);
      if (live & F_CF) { this.i32c(0); this.setL(L_CF); }
      if (live & F_OF) { this.i32c(0); this.setL(L_OF); }
      if (live & (F_ZF | F_SF | F_PF)) this.emitSetZSP32(L_T2, live);
    }
  }

  // Emit 16-bit ALU op; inputs in L_T0 (& 0xFFFF) and L_T1 (& 0xFFFF); output in L_T2 (& 0xFFFF).
  emitAlu16(aluOp, live = F_ALL) {
    if (aluOp === 0 || aluOp === 2) {
      this.getL(L_T0); this.getL(L_T1); this.op(0x6A);
      if (aluOp === 2) { this.getL(L_CF); this.op(0x6A); }
      this.teeL(L_T3);
      this.i32c(0xFFFF); this.op(0x71); this.setL(L_T2);
      if (live & F_CF) { this.getL(L_T3); this.i32c(16); this.op(0x76); this.i32c(1); this.op(0x71); this.setL(L_CF); }
      if (live & F_OF) {
        this.getL(L_T0); this.getL(L_T1); this.op(0x73); this.i32c(-1); this.op(0x73);
        this.getL(L_T0); this.getL(L_T2); this.op(0x73);
        this.op(0x71); this.i32c(15); this.op(0x76); this.i32c(1); this.op(0x71); this.setL(L_OF);
      }
      if (live & (F_ZF | F_SF | F_PF)) this.emitSetZSP16(L_T2, live);
    } else if (aluOp === 5 || aluOp === 7 || aluOp === 3) {
      this.getL(L_T0); this.getL(L_T1); this.op(0x6B);
      if (aluOp === 3) { this.getL(L_CF); this.op(0x6B); }
      this.teeL(L_T3);
      this.i32c(0xFFFF); this.op(0x71); this.setL(L_T2);
      if (live & F_CF) { this.getL(L_T3); this.i32c(16); this.op(0x76); this.i32c(1); this.op(0x71); this.setL(L_CF); }
      if (live & F_OF) {
        this.getL(L_T0); this.getL(L_T1); this.op(0x73);
        this.getL(L_T0); this.getL(L_T2); this.op(0x73);
        this.op(0x71); this.i32c(15); this.op(0x76); this.i32c(1); this.op(0x71); this.setL(L_OF);
      }
      if (live & (F_ZF | F_SF | F_PF)) this.emitSetZSP16(L_T2, live);
    } else {
      this.getL(L_T0); this.getL(L_T1);
      this.op(aluOp === 1 ? 0x72 : aluOp === 4 ? 0x71 : 0x73);
      this.i32c(0xFFFF); this.op(0x71); this.setL(L_T2);
      if (live & F_CF) { this.i32c(0); this.setL(L_CF); }
      if (live & F_OF) { this.i32c(0); this.setL(L_OF); }
      if (live & (F_ZF | F_SF | F_PF)) this.emitSetZSP16(L_T2, live);
    }
  }

  // Emit 8-bit ALU op; inputs in L_T0 (a & 0xFF) and L_T1 (b & 0xFF); output in L_T2 (& 0xFF).
  emitAlu8(aluOp, live = F_ALL) {
    if (aluOp === 0 || aluOp === 2) {
      this.getL(L_T0); this.getL(L_T1); this.op(0x6A);
      if (aluOp === 2) { this.getL(L_CF); this.op(0x6A); }
      this.teeL(L_T3);
      this.i32c(0xFF); this.op(0x71); this.setL(L_T2);
      if (live & F_CF) { this.getL(L_T3); this.i32c(8); this.op(0x76); this.i32c(1); this.op(0x71); this.setL(L_CF); }
      if (live & F_OF) {
        this.getL(L_T0); this.getL(L_T1); this.op(0x73); this.i32c(-1); this.op(0x73);
        this.getL(L_T0); this.getL(L_T2); this.op(0x73);
        this.op(0x71); this.i32c(7); this.op(0x76); this.i32c(1); this.op(0x71); this.setL(L_OF);
      }
      if (live & (F_ZF | F_SF | F_PF)) this.emitSetZSP8(L_T2, live);
    } else if (aluOp === 5 || aluOp === 7 || aluOp === 3) {
      this.getL(L_T0); this.getL(L_T1); this.op(0x6B);
      if (aluOp === 3) { this.getL(L_CF); this.op(0x6B); }
      this.teeL(L_T3);
      this.i32c(0xFF); this.op(0x71); this.setL(L_T2);
      if (live & F_CF) { this.getL(L_T3); this.i32c(8); this.op(0x76); this.i32c(1); this.op(0x71); this.setL(L_CF); }
      if (live & F_OF) {
        this.getL(L_T0); this.getL(L_T1); this.op(0x73);
        this.getL(L_T0); this.getL(L_T2); this.op(0x73);
        this.op(0x71); this.i32c(7); this.op(0x76); this.i32c(1); this.op(0x71); this.setL(L_OF);
      }
      if (live & (F_ZF | F_SF | F_PF)) this.emitSetZSP8(L_T2, live);
    } else {
      this.getL(L_T0); this.getL(L_T1);
      this.op(aluOp === 1 ? 0x72 : aluOp === 4 ? 0x71 : 0x73);
      this.i32c(0xFF); this.op(0x71); this.setL(L_T2);
      if (live & F_CF) { this.i32c(0); this.setL(L_CF); }
      if (live & F_OF) { this.i32c(0); this.setL(L_OF); }
      if (live & (F_ZF | F_SF | F_PF)) this.emitSetZSP8(L_T2, live);
    }
  }

  // Push x86 condition code (0..15) as 0 or 1 onto WASM stack
  emitCond(cc) {
    switch (cc & 15) {
      case 0: this.getL(L_OF); break;                                                     // O
      case 1: this.getL(L_OF); this.op(0x45); break;                                      // NO
      case 2: this.getL(L_CF); break;                                                     // B/C
      case 3: this.getL(L_CF); this.op(0x45); break;                                      // AE/NC
      case 4: this.getL(L_ZF); break;                                                     // E/Z
      case 5: this.getL(L_ZF); this.op(0x45); break;                                      // NE/NZ
      case 6: this.getL(L_CF); this.getL(L_ZF); this.op(0x72); break;                     // BE
      case 7: this.getL(L_CF); this.getL(L_ZF); this.op(0x72); this.op(0x45); break;      // A
      case 8: this.getL(L_SF); break;                                                     // S
      case 9: this.getL(L_SF); this.op(0x45); break;                                      // NS
      case 10: this.getL(L_PF); break;                                                    // P
      case 11: this.getL(L_PF); this.op(0x45); break;                                     // NP
      case 12: this.getL(L_SF); this.getL(L_OF); this.op(0x47); break;                    // L (SF != OF)
      case 13: this.getL(L_SF); this.getL(L_OF); this.op(0x46); break;                    // GE (SF == OF)
      case 14: this.getL(L_ZF); this.getL(L_SF); this.getL(L_OF); this.op(0x47); this.op(0x72); break; // LE
      case 15: this.getL(L_ZF); this.op(0x45); this.getL(L_SF); this.getL(L_OF); this.op(0x46); this.op(0x71); break; // G
    }
  }

  // Push / Pop helpers on guest ESP
  emitPush32FromStack() {
    // Assumes value to push is already in L_T0
    this.getL(L_EAX + 4); this.i32c(4); this.op(0x6B); this.teeL(L_EAX + 4);
    this.getL(L_T0); this.store32(0);
  }
  emitPop32To(dstLoc) {
    this.getL(L_EAX + 4); this.load32(0); this.setL(dstLoc);
    this.getL(L_EAX + 4); this.i32c(4); this.op(0x6A); this.setL(L_EAX + 4);
  }

  // x87 FPU stack helpers with basic-block virtual f64 register stack (matches src/wasm/x86_fpu.h bit-for-bit!)
  // Invariant: ST(0..k-1) live in WASM f64 locals vFpu[k-1..0]; ST(k+j) live in c->fpu_st[(c->fpu_top + j) & 7].
  emitFpuMemSlotAddr(memIdx) {
    this.getL(L_C);
    this.getL(L_C); this.load32(OFF_FPU_TOP);
    if (memIdx !== 0) { this.i32c(memIdx); this.op(0x6A); }
    this.i32c(7); this.op(0x71);
    this.i32c(3); this.op(0x74);
    this.op(0x6A);
  }
  emitFlushVFpu() {
    const k = this.vFpu.length;
    if (k === 0) return;
    // Load c->fpu_top into L_T2, push vFpu[0..k-1] in order, store updated c->fpu_top
    this.getL(L_C); this.load32(OFF_FPU_TOP); this.setL(L_T2);
    for (let i = 0; i < k; i++) {
      this.getL(L_T2); this.i32c(1); this.op(0x6B); this.i32c(7); this.op(0x71); this.teeL(L_T2);
      this.i32c(3); this.op(0x74); this.getL(L_C); this.op(0x6A);
      this.getL(this.vFpu[i]); this.storeF64(OFF_FPU_ST);
    }
    this.getL(L_C); this.getL(L_T2); this.store32(OFF_FPU_TOP);
    this.vFpu.length = 0;
  }
  _allocVFpuLocal() {
    for (let j = 0; j < 8; j++) {
      const loc = L_VF0 + j;
      if (!this.vFpu.includes(loc)) return loc;
    }
    this.emitFlushVFpu();
    return L_VF0;
  }
  emitFpuGet(i) {
    const k = this.vFpu.length;
    if (i < k) {
      this.getL(this.vFpu[k - 1 - i]);
    } else {
      this.emitFpuMemSlotAddr(i - k);
      this.loadF64(OFF_FPU_ST);
    }
  }
  emitFpuSetFromF0(i) {
    const k = this.vFpu.length;
    if (i < k) {
      this.getL(L_F0);
      this.setL(this.vFpu[k - 1 - i]);
    } else {
      this.emitFpuMemSlotAddr(i - k);
      this.getL(L_F0);
      this.storeF64(OFF_FPU_ST);
    }
  }
  emitFpuPushF0() {
    if (this.vFpu.length >= 8) this.emitFlushVFpu();
    const loc = this._allocVFpuLocal();
    this.getL(L_F0); this.setL(loc);
    this.vFpu.push(loc);
  }
  emitFpuPop() {
    if (this.vFpu.length > 0) {
      this.vFpu.pop();
    } else {
      this.getL(L_C);
      this.getL(L_C); this.load32(OFF_FPU_TOP); this.i32c(1); this.op(0x6A); this.i32c(7); this.op(0x71);
      this.store32(OFF_FPU_TOP);
    }
  }
  // Set fpu_sw condition codes for comparing L_F0 vs L_F1
  emitFpuCmpCC() {
    // clear 0x4500 in fpu_sw
    this.getL(L_C); this.load32(OFF_FPU_SW); this.i32c(~0x4500); this.op(0x71); this.setL(L_T0);
    // check NaN: (a != a) || (b != b)
    this.getL(L_F0); this.getL(L_F0); this.op(0x62); // f64.ne
    this.getL(L_F1); this.getL(L_F1); this.op(0x62);
    this.op(0x72);
    this.ifOp();
      this.getL(L_T0); this.i32c(0x4500); this.op(0x72); this.setL(L_T0);
    this.elseOp();
      this.getL(L_F0); this.getL(L_F1); this.op(0x63); // f64.lt
      this.ifOp();
        this.getL(L_T0); this.i32c(0x0100); this.op(0x72); this.setL(L_T0);
      this.elseOp();
        this.getL(L_F0); this.getL(L_F1); this.op(0x61); // f64.eq
        this.ifOp();
          this.getL(L_T0); this.i32c(0x4000); this.op(0x72); this.setL(L_T0);
        this.end();
      this.end();
    this.end();
    this.getL(L_C); this.getL(L_T0); this.store32(OFF_FPU_SW);
  }

  // Round ST(0) according to fpu_cw RC bits (10..11) and convert to i32 in dstLoc
  emitFpuRoundToI32(dstLoc) {
    this.emitFpuGet(0); this.setL(L_F0);
    this.getL(L_C); this.load32(OFF_FPU_CW); this.i32c(10); this.op(0x76); this.i32c(3); this.op(0x71);
    this.teeL(L_T1);
    this.op(0x45); // rc == 0 (nearest even, 99% common case)
    this.ifOp();
      this.getL(L_F0); this.op(0x9E); this.setL(L_F0); // f64.nearest
    this.elseOp();
      this.getL(L_T1); this.i32c(3); this.op(0x46); // rc == 3 (trunc)
      this.ifOp();
        this.getL(L_F0); this.op(0x9D); this.setL(L_F0); // f64.trunc
      this.elseOp();
        this.getL(L_T1); this.i32c(1); this.op(0x46); // rc == 1 (floor)
        this.ifOp();
          this.getL(L_F0); this.op(0x9C); this.setL(L_F0); // f64.floor
        this.elseOp();
          this.getL(L_F0); this.op(0x9B); this.setL(L_F0); // f64.ceil
        this.end();
      this.end();
    this.end();
    this.getL(L_F0); this.op(0xFC); this.b.uleb(2); // i32.trunc_sat_f64_s
    this.setL(dstLoc);
  }

  // Fallback for one single instruction: flush virtual FPU, sync out, set eip, call step_one, verify stop/eip, sync in
  emitStepOneFallback(insn) {
    this.emitFlushVFpu();
    this.emitSyncOut(this.cfg.writtenFlags);
    this.getL(L_C); this.i32c(insn.pc); this.store32(OFF_EIP);
    this.getL(L_C); this.call(FN_STEP_ONE);
    // If stop_reason != 0 or eip != nextPc, exit JIT cleanly!
    this.getL(L_C); this.load32(OFF_STOP_REASON);
    this.getL(L_C); this.load32(OFF_EIP); this.i32c(insn.nextPc); this.op(0x47);
    this.op(0x72);
    this.ifOp();
      this.br(this.depthToExit + 1);
    this.end();
    this.emitSyncIn(insn.liveAfter !== undefined ? insn.liveAfter : F_ALL);
  }

  // Try to emit x87 FPU instruction; returns true if lifted natively
  emitFpu(insn) {
    const op = insn.op;
    const m = insn.modrm;
    if (!m.isReg) {
      // Memory operand x87 ops
      if (op === 0xD8 || op === 0xDC) {
        // FADD/FMUL/FCOM/FCOMP/FSUB/FSUBR/FDIV/FDIVR m32/m64
        this.emitFpuGet(0); this.setL(L_F0);
        this.emitAddr(m);
        if (op === 0xD8) { this.loadF32(0); this.op(0xBB); } // f64.promote_f32
        else { this.loadF64(0); }
        this.setL(L_F1);
        switch (m.reg) {
          case 0: this.getL(L_F0); this.getL(L_F1); this.op(0xA0); this.setL(L_F0); this.emitFpuSetFromF0(0); return true;
          case 1: this.getL(L_F0); this.getL(L_F1); this.op(0xA2); this.setL(L_F0); this.emitFpuSetFromF0(0); return true;
          case 2: this.emitFpuCmpCC(); return true;
          case 3: this.emitFpuCmpCC(); this.emitFpuPop(); return true;
          case 4: this.getL(L_F0); this.getL(L_F1); this.op(0xA1); this.setL(L_F0); this.emitFpuSetFromF0(0); return true;
          case 5: this.getL(L_F1); this.getL(L_F0); this.op(0xA1); this.setL(L_F0); this.emitFpuSetFromF0(0); return true;
          case 6: this.getL(L_F0); this.getL(L_F1); this.op(0xA3); this.setL(L_F0); this.emitFpuSetFromF0(0); return true;
          case 7: this.getL(L_F1); this.getL(L_F0); this.op(0xA3); this.setL(L_F0); this.emitFpuSetFromF0(0); return true;
        }
      }
      if (op === 0xD9) {
        if (m.reg === 0) { // FLD m32
          this.emitAddr(m); this.loadF32(0); this.op(0xBB); this.setL(L_F0);
          this.emitFpuPushF0(); return true;
        }
        if (m.reg === 2 || m.reg === 3) { // FST / FSTP m32
          this.emitAddr(m); this.emitFpuGet(0); this.op(0xB6); // f32.demote_f64
          this.storeF32(0);
          if (m.reg === 3) this.emitFpuPop();
          return true;
        }
        if (m.reg === 5) { // FLDCW m16
          this.getL(L_C); this.emitAddr(m); this.load16u(0); this.store32(OFF_FPU_CW);
          return true;
        }
        if (m.reg === 7) { // FNSTCW m16
          this.emitAddr(m); this.getL(L_C); this.load32(OFF_FPU_CW); this.store16(0);
          return true;
        }
      }
      if (op === 0xDD) {
        if (m.reg === 0) { // FLD m64
          this.emitAddr(m); this.loadF64(0); this.setL(L_F0);
          this.emitFpuPushF0(); return true;
        }
        if (m.reg === 2 || m.reg === 3) { // FST / FSTP m64
          this.emitAddr(m); this.emitFpuGet(0); this.storeF64(0);
          if (m.reg === 3) this.emitFpuPop();
          return true;
        }
      }
      if (op === 0xDB && m.reg === 0) { // FILD m32
        this.emitAddr(m); this.load32(0); this.op(0xB7); this.setL(L_F0); // f64.convert_i32_s
        this.emitFpuPushF0(); return true;
      }
      if (op === 0xDB && (m.reg === 2 || m.reg === 3)) { // FIST / FISTP m32
        this.emitFpuRoundToI32(L_T0);
        this.emitAddr(m); this.getL(L_T0); this.store32(0);
        if (m.reg === 3) this.emitFpuPop();
        return true;
      }
      if (op === 0xDF && m.reg === 0) { // FILD m16
        this.emitAddr(m); this.load16s(0); this.op(0xB7); this.setL(L_F0);
        this.emitFpuPushF0(); return true;
      }
      if (op === 0xDF && (m.reg === 2 || m.reg === 3)) { // FIST / FISTP m16
        this.emitFpuRoundToI32(L_T0);
        this.emitAddr(m); this.getL(L_T0); this.store16(0);
        if (m.reg === 3) this.emitFpuPop();
        return true;
      }
      if (op === 0xDF && m.reg === 5) { // FILD m64
        this.emitAddr(m); this.load64(0); this.op(0xB9); this.setL(L_F0); // f64.convert_i64_s
        this.emitFpuPushF0(); return true;
      }
      return false;
    }

    // Register-operand x87 ops
    const r = m.rm;
    if (op === 0xD8) {
      this.emitFpuGet(0); this.setL(L_F0);
      this.emitFpuGet(r); this.setL(L_F1);
      switch (m.reg) {
        case 0: this.getL(L_F0); this.getL(L_F1); this.op(0xA0); this.setL(L_F0); this.emitFpuSetFromF0(0); return true;
        case 1: this.getL(L_F0); this.getL(L_F1); this.op(0xA2); this.setL(L_F0); this.emitFpuSetFromF0(0); return true;
        case 2: this.emitFpuCmpCC(); return true;
        case 3: this.emitFpuCmpCC(); this.emitFpuPop(); return true;
        case 4: this.getL(L_F0); this.getL(L_F1); this.op(0xA1); this.setL(L_F0); this.emitFpuSetFromF0(0); return true;
        case 5: this.getL(L_F1); this.getL(L_F0); this.op(0xA1); this.setL(L_F0); this.emitFpuSetFromF0(0); return true;
        case 6: this.getL(L_F0); this.getL(L_F1); this.op(0xA3); this.setL(L_F0); this.emitFpuSetFromF0(0); return true;
        case 7: this.getL(L_F1); this.getL(L_F0); this.op(0xA3); this.setL(L_F0); this.emitFpuSetFromF0(0); return true;
      }
    }
    if (op === 0xD9) {
      if (m.reg === 0) { this.emitFpuGet(r); this.setL(L_F0); this.emitFpuPushF0(); return true; } // FLD st(i)
      if (m.reg === 1) { // FXCH st(i)
        const k = this.vFpu.length;
        if (r === 0) return true;
        if (r < k) {
          // Zero-instruction compile-time virtual register swap!
          const tmp = this.vFpu[k - 1];
          this.vFpu[k - 1] = this.vFpu[k - 1 - r];
          this.vFpu[k - 1 - r] = tmp;
          return true;
        }
        this.emitFpuGet(0); this.setL(L_F1);
        this.emitFpuGet(r); this.setL(L_F0);
        this.emitFpuSetFromF0(0);
        this.getL(L_F1); this.setL(L_F0);
        this.emitFpuSetFromF0(r);
        return true;
      }
      if (m.reg === 4 && r === 0) { this.emitFpuGet(0); this.op(0x9A); this.setL(L_F0); this.emitFpuSetFromF0(0); return true; } // FCHS
      if (m.reg === 4 && r === 1) { this.emitFpuGet(0); this.op(0x99); this.setL(L_F0); this.emitFpuSetFromF0(0); return true; } // FABS
      if (m.reg === 4 && r === 4) { this.emitFpuGet(0); this.setL(L_F0); this.f64c(0.0); this.setL(L_F1); this.emitFpuCmpCC(); return true; } // FTST
      if (m.reg === 5 && r === 0) { this.f64c(1.0); this.setL(L_F0); this.emitFpuPushF0(); return true; } // FLD1
      if (m.reg === 5 && r === 6) { this.f64c(0.0); this.setL(L_F0); this.emitFpuPushF0(); return true; } // FLDZ
      if (m.reg === 7 && r === 2) { this.emitFpuGet(0); this.op(0x9F); this.setL(L_F0); this.emitFpuSetFromF0(0); return true; } // FSQRT
    }
    if (op === 0xDC || op === 0xDE) {
      if (op === 0xDE && m.reg === 3 && r === 1) { // FCOMPP
        this.emitFpuGet(0); this.setL(L_F0);
        this.emitFpuGet(1); this.setL(L_F1);
        this.emitFpuCmpCC(); this.emitFpuPop(); this.emitFpuPop();
        return true;
      }
      if (m.reg === 0 || m.reg === 1 || m.reg === 4 || m.reg === 5 || m.reg === 6 || m.reg === 7) {
        this.emitFpuGet(r); this.setL(L_F0);
        this.emitFpuGet(0); this.setL(L_F1);
        switch (m.reg) {
          case 0: this.getL(L_F0); this.getL(L_F1); this.op(0xA0); break;
          case 1: this.getL(L_F0); this.getL(L_F1); this.op(0xA2); break;
          case 4: this.getL(L_F1); this.getL(L_F0); this.op(0xA1); break; // FSUBR st(i), st(0) -> st(0) - st(i)
          case 5: this.getL(L_F0); this.getL(L_F1); this.op(0xA1); break; // FSUB st(i), st(0) -> st(i) - st(0)
          case 6: this.getL(L_F1); this.getL(L_F0); this.op(0xA3); break;
          case 7: this.getL(L_F0); this.getL(L_F1); this.op(0xA3); break;
        }
        this.setL(L_F0);
        this.emitFpuSetFromF0(r);
        if (op === 0xDE) this.emitFpuPop();
        return true;
      }
    }
    if (op === 0xDD) {
      if (m.reg === 2 || m.reg === 3) { // FST / FSTP st(i)
        this.emitFpuGet(0); this.setL(L_F0);
        this.emitFpuSetFromF0(r);
        if (m.reg === 3) this.emitFpuPop();
        return true;
      }
      if (m.reg === 4 || m.reg === 5) { // FUCOM / FUCOMP st(i)
        this.emitFpuGet(0); this.setL(L_F0);
        this.emitFpuGet(r); this.setL(L_F1);
        this.emitFpuCmpCC();
        if (m.reg === 5) this.emitFpuPop();
        return true;
      }
    }
    if (op === 0xDF && m.reg === 4 && r === 0) { // FNSTSW AX
      this.emitFlushVFpu();
      // AX = (fpu_sw & ~0x3800) | ((fpu_top & 7) << 11)
      this.getL(L_EAX); this.i32c(~0xFFFF); this.op(0x71);
      this.getL(L_C); this.load32(OFF_FPU_SW); this.i32c(0xC7FF); this.op(0x71);
      this.getL(L_C); this.load32(OFF_FPU_TOP); this.i32c(7); this.op(0x71); this.i32c(11); this.op(0x74);
      this.op(0x72); this.op(0x72);
      this.setL(L_EAX);
      return true;
    }
    if ((op === 0xDB || op === 0xDF) && (m.reg === 5 || m.reg === 6)) { // FUCOMI(P) / FCOMI(P)
      this.emitFpuGet(0); this.setL(L_F0);
      this.emitFpuGet(r); this.setL(L_F1);
      this.i32c(0); this.setL(L_OF);
      this.i32c(0); this.setL(L_SF);
      this.getL(L_F0); this.getL(L_F0); this.op(0x62);
      this.getL(L_F1); this.getL(L_F1); this.op(0x62);
      this.op(0x72);
      this.ifOp();
        this.i32c(1); this.setL(L_ZF); this.i32c(1); this.setL(L_PF); this.i32c(1); this.setL(L_CF);
      this.elseOp();
        this.i32c(0); this.setL(L_PF);
        this.getL(L_F0); this.getL(L_F1); this.op(0x63); this.setL(L_CF);
        this.getL(L_F0); this.getL(L_F1); this.op(0x61); this.setL(L_ZF);
      this.end();
      if (op === 0xDF) this.emitFpuPop();
      return true;
    }
    return false;
  }

  // Emit SSE/SSE2 scalar & basic ops
  emitSse(insn) {
    const op2 = insn.op2;
    const m = insn.modrm;
    const xmmOff = (r) => OFF_XMM + r * 16;

    if (insn.rep === 0xF3) {
      // Scalar single (f32)
      if (op2 === 0x10) { // MOVSS xmm, xmm/m32
        this.getL(L_C);
        if (m.isReg) { this.getL(L_C); this.loadF32(xmmOff(m.rm)); }
        else { this.emitAddr(m); this.loadF32(0); }
        this.storeF32(xmmOff(m.reg));
        if (!m.isReg) {
          // Zero upper 96 bits when loading from memory
          this.getL(L_C); this.i32c(0); this.store32(xmmOff(m.reg) + 4);
          this.getL(L_C); this.i64c(0); this.store64(xmmOff(m.reg) + 8);
        }
        return true;
      }
      if (op2 === 0x11) { // MOVSS xmm/m32, xmm
        if (m.isReg) { this.getL(L_C); this.getL(L_C); this.loadF32(xmmOff(m.reg)); this.storeF32(xmmOff(m.rm)); }
        else { this.emitAddr(m); this.getL(L_C); this.loadF32(xmmOff(m.reg)); this.storeF32(0); }
        return true;
      }
      if (op2 === 0x58 || op2 === 0x59 || op2 === 0x5C || op2 === 0x5D || op2 === 0x5E || op2 === 0x5F) {
        this.getL(L_C);
        this.getL(L_C); this.loadF32(xmmOff(m.reg));
        if (m.isReg) { this.getL(L_C); this.loadF32(xmmOff(m.rm)); }
        else { this.emitAddr(m); this.loadF32(0); }
        const wop = op2 === 0x58 ? 0x92 : op2 === 0x59 ? 0x94 : op2 === 0x5C ? 0x93 :
                    op2 === 0x5E ? 0x95 : op2 === 0x5D ? 0x96 : 0x97;
        this.op(wop);
        this.storeF32(xmmOff(m.reg));
        return true;
      }
      if (op2 === 0x51) { // SQRTSS
        this.getL(L_C);
        if (m.isReg) { this.getL(L_C); this.loadF32(xmmOff(m.rm)); }
        else { this.emitAddr(m); this.loadF32(0); }
        this.op(0x91); // f32.sqrt
        this.storeF32(xmmOff(m.reg));
        return true;
      }
      if (op2 === 0x2A) { // CVTSI2SS xmm, r/m32
        this.getL(L_C);
        this.emitReadRm32(m);
        this.op(0xB2); // f32.convert_i32_s
        this.storeF32(xmmOff(m.reg));
        return true;
      }
      if (op2 === 0x2C) { // CVTTSS2SI r32, xmm/m32
        if (m.isReg) { this.getL(L_C); this.loadF32(xmmOff(m.rm)); }
        else { this.emitAddr(m); this.loadF32(0); }
        // Use trunc_sat_f32_s (0xFC 0x00) to avoid traps on NaN/overflow
        this.op(0xFC); this.b.uleb(0);
        this.setL(L_EAX + m.reg);
        return true;
      }
      if (op2 === 0x5A) { // CVTSS2SD
        this.getL(L_C);
        if (m.isReg) { this.getL(L_C); this.loadF32(xmmOff(m.rm)); }
        else { this.emitAddr(m); this.loadF32(0); }
        this.op(0xBB); // f64.promote_f32
        this.storeF64(xmmOff(m.reg));
        return true;
      }
    }

    if (insn.rep === 0xF2) {
      // Scalar double (f64)
      if (op2 === 0x10) {
        this.getL(L_C);
        if (m.isReg) { this.getL(L_C); this.loadF64(xmmOff(m.rm)); }
        else { this.emitAddr(m); this.loadF64(0); }
        this.storeF64(xmmOff(m.reg));
        if (!m.isReg) { this.getL(L_C); this.i64c(0); this.store64(xmmOff(m.reg) + 8); }
        return true;
      }
      if (op2 === 0x11) {
        if (m.isReg) { this.getL(L_C); this.getL(L_C); this.loadF64(xmmOff(m.reg)); this.storeF64(xmmOff(m.rm)); }
        else { this.emitAddr(m); this.getL(L_C); this.loadF64(xmmOff(m.reg)); this.storeF64(0); }
        return true;
      }
      if (op2 === 0x58 || op2 === 0x59 || op2 === 0x5C || op2 === 0x5D || op2 === 0x5E || op2 === 0x5F) {
        this.getL(L_C);
        this.getL(L_C); this.loadF64(xmmOff(m.reg));
        if (m.isReg) { this.getL(L_C); this.loadF64(xmmOff(m.rm)); }
        else { this.emitAddr(m); this.loadF64(0); }
        const wop = op2 === 0x58 ? 0xA0 : op2 === 0x59 ? 0xA2 : op2 === 0x5C ? 0xA1 :
                    op2 === 0x5E ? 0xA3 : op2 === 0x5D ? 0xA4 : 0xA5;
        this.op(wop);
        this.storeF64(xmmOff(m.reg));
        return true;
      }
      if (op2 === 0x51) {
        this.getL(L_C);
        if (m.isReg) { this.getL(L_C); this.loadF64(xmmOff(m.rm)); }
        else { this.emitAddr(m); this.loadF64(0); }
        this.op(0x9F);
        this.storeF64(xmmOff(m.reg));
        return true;
      }
      if (op2 === 0x2A) {
        this.getL(L_C); this.emitReadRm32(m); this.op(0xB7); this.storeF64(xmmOff(m.reg));
        return true;
      }
      if (op2 === 0x2C) {
        if (m.isReg) { this.getL(L_C); this.loadF64(xmmOff(m.rm)); }
        else { this.emitAddr(m); this.loadF64(0); }
        this.op(0xFC); this.b.uleb(2); // i32.trunc_sat_f64_s
        this.setL(L_EAX + m.reg);
        return true;
      }
      if (op2 === 0x5A) { // CVTSD2SS
        this.getL(L_C);
        if (m.isReg) { this.getL(L_C); this.loadF64(xmmOff(m.rm)); }
        else { this.emitAddr(m); this.loadF64(0); }
        this.op(0xB6);
        this.storeF32(xmmOff(m.reg));
        return true;
      }
    }

    if (!insn.rep) {
      if ((op2 === 0x2E || op2 === 0x2F) && !insn.op16) { // UCOMISS / COMISS
        this.getL(L_C); this.loadF32(xmmOff(m.reg)); this.op(0xBB); this.setL(L_F0);
        if (m.isReg) { this.getL(L_C); this.loadF32(xmmOff(m.rm)); }
        else { this.emitAddr(m); this.loadF32(0); }
        this.op(0xBB); this.setL(L_F1);
        this.i32c(0); this.setL(L_OF); this.i32c(0); this.setL(L_SF);
        this.getL(L_F0); this.getL(L_F0); this.op(0x62);
        this.getL(L_F1); this.getL(L_F1); this.op(0x62);
        this.op(0x72);
        this.ifOp();
          this.i32c(1); this.setL(L_ZF); this.i32c(1); this.setL(L_PF); this.i32c(1); this.setL(L_CF);
        this.elseOp();
          this.i32c(0); this.setL(L_PF);
          this.getL(L_F0); this.getL(L_F1); this.op(0x63); this.setL(L_CF);
          this.getL(L_F0); this.getL(L_F1); this.op(0x61); this.setL(L_ZF);
        this.end();
        return true;
      }
      if ((op2 === 0x2E || op2 === 0x2F) && insn.op16) { // UCOMISD / COMISD
        this.getL(L_C); this.loadF64(xmmOff(m.reg)); this.setL(L_F0);
        if (m.isReg) { this.getL(L_C); this.loadF64(xmmOff(m.rm)); }
        else { this.emitAddr(m); this.loadF64(0); }
        this.setL(L_F1);
        this.i32c(0); this.setL(L_OF); this.i32c(0); this.setL(L_SF);
        this.getL(L_F0); this.getL(L_F0); this.op(0x62);
        this.getL(L_F1); this.getL(L_F1); this.op(0x62);
        this.op(0x72);
        this.ifOp();
          this.i32c(1); this.setL(L_ZF); this.i32c(1); this.setL(L_PF); this.i32c(1); this.setL(L_CF);
        this.elseOp();
          this.i32c(0); this.setL(L_PF);
          this.getL(L_F0); this.getL(L_F1); this.op(0x63); this.setL(L_CF);
          this.getL(L_F0); this.getL(L_F1); this.op(0x61); this.setL(L_ZF);
        this.end();
        return true;
      }
      if (op2 === 0x57 || op2 === 0x54) { // XORPS / XORPD / ANDPS
        const wop = op2 === 0x57 ? 0x85 : 0x83; // i64.xor / i64.and
        if (m.isReg && m.reg === m.rm && op2 === 0x57) {
          this.getL(L_C); this.i64c(0); this.store64(xmmOff(m.reg));
          this.getL(L_C); this.i64c(0); this.store64(xmmOff(m.reg) + 8);
          return true;
        }
        if (!m.isReg) { this.emitAddr(m); this.setL(L_T0); }
        for (let half = 0; half < 16; half += 8) {
          this.getL(L_C);
          this.getL(L_C); this.load64(xmmOff(m.reg) + half);
          if (m.isReg) { this.getL(L_C); this.load64(xmmOff(m.rm) + half); }
          else { this.getL(L_T0); this.load64(half); }
          this.op(wop);
          this.store64(xmmOff(m.reg) + half);
        }
        return true;
      }
      if (op2 === 0x28 || op2 === 0x10) { // MOVAPS / MOVUPS xmm, xmm/m128
        if (!m.isReg) { this.emitAddr(m); this.setL(L_T0); }
        for (let half = 0; half < 16; half += 8) {
          this.getL(L_C);
          if (m.isReg) { this.getL(L_C); this.load64(xmmOff(m.rm) + half); }
          else { this.getL(L_T0); this.load64(half); }
          this.store64(xmmOff(m.reg) + half);
        }
        return true;
      }
      if (op2 === 0x29 || op2 === 0x11) { // MOVAPS / MOVUPS xmm/m128, xmm
        if (!m.isReg) { this.emitAddr(m); this.setL(L_T0); }
        for (let half = 0; half < 16; half += 8) {
          if (m.isReg) this.getL(L_C);
          else this.getL(L_T0);
          this.getL(L_C); this.load64(xmmOff(m.reg) + half);
          this.store64(m.isReg ? xmmOff(m.rm) + half : half);
        }
        return true;
      }
    }
    return false;
  }

  emitBranchTo(targetPc, curPc, blockInsns) {
    this.emitFlushVFpu();
    const targetIdx = this.cfg.blockIndexByPc.get(targetPc);
    if (targetIdx !== undefined && this.multiBlock) {
      this.emitAddInsnCount(blockInsns);
      if (targetPc <= curPc) {
        // Back-edge: flush accumulated insns and check stop_insn budget so loops cannot exceed slice limit
        this.emitFlushInsnCount();
        this.getL(L_C); this.load64(OFF_INSN_COUNT);
        this.getL(L_STOP);
        this.op(0x5A); // i64.ge_u
        this.ifOp();
          this.emitSyncOut();
          this.getL(L_C); this.i32c(targetPc); this.store32(OFF_EIP);
          this.br(this.depthToExit + 1);
        this.end();
      }
      this.i32c(targetIdx); this.setL(L_PC);
      this.br(this.depthToDispatch);
    } else {
      this.emitAddInsnCount(blockInsns);
      const hle = this._lookupHle(targetPc);
      if (hle !== undefined) {
        this.emitSyncOut(this.cfg.writtenFlags);
        this.getL(L_C); this.i32c(hle.fallEip); this.store32(OFF_EIP);
        this.getL(L_C); this.i32c(hle.id); this.call(FN_EXEC_HLE);
        this.br(this.depthToExit);
        return;
      }
      const batchIdx = this.batchMap ? this.batchMap.get(targetPc) : undefined;
      const slot = batchIdx === undefined && this.compiled ? this.compiled.get(targetPc) : undefined;
      if (batchIdx !== undefined || slot !== undefined) {
        this.emitSyncOut(this.cfg.writtenFlags);
        this.getL(L_DEPTH); this.i32c(384); this.op(0x48); // i32.lt_s
        this.ifOp();
          this.getL(L_C); this.getL(L_STOP); this.getL(L_DEPTH); this.i32c(1); this.op(0x6A);
          if (batchIdx !== undefined) this.call(3 + batchIdx);
          else { this.i32c(slot); this.callIndirect(3, 0); }
        this.elseOp();
          this.getL(L_C); this.i32c(targetPc); this.store32(OFF_EIP);
        this.end();
        this.br(this.depthToExit);
        return;
      }
      this.emitExitWithEip(targetPc);
    }
  }

  emitInsn(insn, blockInsns) {
    const m = insn.modrm;
    const seg = insn.seg;
    const live = insn.liveAfter !== undefined ? insn.liveAfter : F_ALL;
    switch (insn.kind) {
      case 'nop':
        return;

      case 'hle':
        this.emitFlushVFpu();
        this.emitAddInsnCount(blockInsns);
        this.emitSyncOut(this.cfg.writtenFlags);
        this.getL(L_C); this.i32c(insn.nextPc); this.store32(OFF_EIP);
        this.getL(L_C); this.i32c(insn.imm); this.call(FN_EXEC_HLE);
        this.br(this.depthToExit);
        return;

      case 'flag_op':
        if (insn.op === 0xF8) { this.i32c(0); this.setL(L_CF); }
        else if (insn.op === 0xF9) { this.i32c(1); this.setL(L_CF); }
        else if (insn.op === 0xFC) { // CLD
          this.getL(L_C); this.getL(L_C); this.load32(OFF_EFLAGS); this.i32c(~0x400); this.op(0x71); this.store32(OFF_EFLAGS);
        } else if (insn.op === 0xFD) { // STD
          this.getL(L_C); this.getL(L_C); this.load32(OFF_EFLAGS); this.i32c(0x400); this.op(0x72); this.store32(OFF_EFLAGS);
        }
        return;

      case 'rep_str': {
        this.emitFlushVFpu();
        // REP MOVSB (A4), MOVSD (A5), STOSB (AA), STOSD (AB)
        // Fast path when DF == 0 using WASM bulk-memory (memory.copy / memory.fill)!
        this.getL(L_EAX + 1); // ECX
        this.ifOp();
          this.getL(L_C); this.load32(OFF_EFLAGS); this.i32c(0x400); this.op(0x71);
          this.ifOp();
            // Rare DF == 1: fallback cleanly to interpreter
            this.depthToExit += 2;
            this.emitStepOneFallback(insn);
            this.depthToExit -= 2;
          this.elseOp();
            if (insn.op === 0xA4 || insn.op === 0xA5) {
              this.getL(L_EAX + 1);
              if (insn.op === 0xA5) { this.i32c(2); this.op(0x74); }
              this.setL(L_T0);
              this.getL(L_EAX + 7); // dst = EDI
              this.getL(L_EAX + 6); // src = ESI
              this.getL(L_T0);      // len
              this.op(0xFC); this.b.uleb(10); this.b.u8(0); this.b.u8(0); // memory.copy
              this.getL(L_EAX + 6); this.getL(L_T0); this.op(0x6A); this.setL(L_EAX + 6);
              this.getL(L_EAX + 7); this.getL(L_T0); this.op(0x6A); this.setL(L_EAX + 7);
              this.i32c(0); this.setL(L_EAX + 1);
            } else if (insn.op === 0xAA) {
              this.getL(L_EAX + 7);
              this.getL(L_EAX);
              this.getL(L_EAX + 1);
              this.op(0xFC); this.b.uleb(11); this.b.u8(0); // memory.fill
              this.getL(L_EAX + 7); this.getL(L_EAX + 1); this.op(0x6A); this.setL(L_EAX + 7);
              this.i32c(0); this.setL(L_EAX + 1);
            } else {
              this.getL(L_EAX); this.op(0x45); // i32.eqz
              this.ifOp();
                this.getL(L_EAX + 1); this.i32c(2); this.op(0x74); this.setL(L_T0);
                this.getL(L_EAX + 7); this.i32c(0); this.getL(L_T0);
                this.op(0xFC); this.b.uleb(11); this.b.u8(0); // memory.fill
                this.getL(L_EAX + 7); this.getL(L_T0); this.op(0x6A); this.setL(L_EAX + 7);
                this.i32c(0); this.setL(L_EAX + 1);
              this.elseOp();
                this.loop();
                  this.getL(L_EAX + 7); this.getL(L_EAX); this.store32(0);
                  this.getL(L_EAX + 7); this.i32c(4); this.op(0x6A); this.setL(L_EAX + 7);
                  this.getL(L_EAX + 1); this.i32c(1); this.op(0x6B); this.teeL(L_EAX + 1);
                  this.brIf(0);
                this.end();
              this.end();
            }
          this.end();
        this.end();
        return;
      }

      case 'mov_rm': {
        const is8 = (insn.op & 1) === 0;
        const dirToReg = (insn.op & 2) !== 0;
        if (is8) {
          if (dirToReg) { this.emitReadRm8(m, seg); this.emitSetR8(m.reg); }
          else if (m.isReg) { this.emitGetR8(m.reg); this.emitSetR8(m.rm); }
          else { this.emitAddr(m, seg); this.emitGetR8(m.reg); this.store8(0); }
        } else if (insn.op16) {
          if (dirToReg) { this.emitReadRm16(m, seg); this.emitSetR16(m.reg); }
          else if (m.isReg) { this.emitGetR16(m.reg); this.emitSetR16(m.rm); }
          else { this.emitAddr(m, seg); this.emitGetR16(m.reg); this.store16(0); }
        } else {
          if (dirToReg) { this.emitReadRm32(m, seg); this.setL(L_EAX + m.reg); }
          else if (m.isReg) { this.getL(L_EAX + m.reg); this.setL(L_EAX + m.rm); }
          else { this.emitAddr(m, seg); this.getL(L_EAX + m.reg); this.store32(0); }
        }
        return;
      }
      case 'mov_r8_imm':
        this.i32c(insn.imm); this.emitSetR8(insn.op - 0xB0);
        return;
      case 'mov_r16_imm':
        this.i32c(insn.imm); this.emitSetR16(insn.op - 0xB8);
        return;
      case 'mov_r32_imm':
        this.i32c(insn.imm); this.setL(L_EAX + (insn.op - 0xB8));
        return;
      case 'mov_rm_imm8':
        if (m.isReg) { this.i32c(insn.imm); this.emitSetR8(m.rm); }
        else { this.emitAddr(m, seg); this.i32c(insn.imm); this.store8(0); }
        return;
      case 'mov_rm_imm16':
        if (m.isReg) { this.i32c(insn.imm); this.emitSetR16(m.rm); }
        else { this.emitAddr(m, seg); this.i32c(insn.imm); this.store16(0); }
        return;
      case 'mov_rm_imm32':
        if (m.isReg) { this.i32c(insn.imm); this.setL(L_EAX + m.rm); }
        else { this.emitAddr(m, seg); this.i32c(insn.imm); this.store32(0); }
        return;
      case 'mov_moffs': {
        this.i32c(insn.imm);
        if (seg === 0x64) { this.getL(L_C); this.load32(OFF_FS_BASE); this.op(0x6A); }
        if (insn.op === 0xA0) { this.load8u(0); this.emitSetR8(0); }
        else if (insn.op === 0xA1) { this.load32(0); this.setL(L_EAX); }
        else if (insn.op === 0xA2) { this.emitGetR8(0); this.store8(0); }
        else { this.getL(L_EAX); this.store32(0); }
        return;
      }
      case 'lea':
        this.emitAddr(m); this.setL(L_EAX + m.reg);
        return;
      case 'movx': {
        const op2 = insn.op2;
        if (op2 === 0xB6) { this.emitReadRm8(m); this.setL(L_EAX + m.reg); }
        else if (op2 === 0xB7) {
          if (m.isReg) { this.getL(L_EAX + m.rm); this.i32c(0xFFFF); this.op(0x71); }
          else { this.emitAddr(m); this.load16u(0); }
          this.setL(L_EAX + m.reg);
        } else if (op2 === 0xBE) {
          if (m.isReg) { this.emitGetR8(m.rm); this.op(0xC0); } // i32.extend8_s
          else { this.emitAddr(m); this.load8s(0); }
          this.setL(L_EAX + m.reg);
        } else { // 0xBF
          if (m.isReg) { this.getL(L_EAX + m.rm); this.op(0xC1); } // i32.extend16_s
          else { this.emitAddr(m); this.load16s(0); }
          this.setL(L_EAX + m.reg);
        }
        return;
      }
      case 'xchg_eax': {
        const r = insn.op - 0x90;
        this.getL(L_EAX); this.setL(L_T0);
        this.getL(L_EAX + r); this.setL(L_EAX);
        this.getL(L_T0); this.setL(L_EAX + r);
        return;
      }
      case 'xchg_rm': {
        if (m.isReg) {
          this.getL(L_EAX + m.reg); this.setL(L_T0);
          this.getL(L_EAX + m.rm); this.setL(L_EAX + m.reg);
          this.getL(L_T0); this.setL(L_EAX + m.rm);
        } else {
          this.emitAddr(m); this.teeL(L_T3); this.load32(0); this.setL(L_T0);
          this.getL(L_T3); this.getL(L_EAX + m.reg); this.store32(0);
          this.getL(L_T0); this.setL(L_EAX + m.reg);
        }
        return;
      }
      case 'bitscan': {
        this.emitReadRm32(m); this.teeL(L_T0);
        this.op(0x45); // i32.eqz
        this.ifOp();
          if (live & F_ZF) { this.i32c(1); this.setL(L_ZF); }
        this.elseOp();
          if (live & F_ZF) { this.i32c(0); this.setL(L_ZF); }
          if (insn.op2 === 0xBC) {
            this.getL(L_T0); this.op(0x68); this.setL(L_EAX + m.reg); // i32.ctz
          } else {
            this.i32c(31); this.getL(L_T0); this.op(0x67); this.op(0x6B); this.setL(L_EAX + m.reg); // 31 - clz
          }
        this.end();
        return;
      }
      case 'bt_rm':
      case 'bt_imm': {
        if (insn.kind === 'bt_imm') {
          const bit = insn.imm & 31;
          this.emitReadRm32(m);
          if (bit > 0) { this.i32c(bit); this.op(0x76); }
          this.i32c(1); this.op(0x71); this.setL(L_CF);
        } else if (m.isReg) {
          this.getL(L_EAX + m.rm); this.getL(L_EAX + m.reg); this.op(0x76);
          this.i32c(1); this.op(0x71); this.setL(L_CF);
        } else {
          this.emitAddr(m);
          this.getL(L_EAX + m.reg); this.i32c(5); this.op(0x75); this.i32c(2); this.op(0x74);
          this.op(0x6A); this.load32(0);
          this.getL(L_EAX + m.reg); this.op(0x76);
          this.i32c(1); this.op(0x71); this.setL(L_CF);
        }
        return;
      }
      case 'bswap': {
        const r = insn.op2 & 7;
        this.getL(L_EAX + r); this.setL(L_T0);
        this.getL(L_T0); this.i32c(24); this.op(0x74);
        this.getL(L_T0); this.i32c(0xFF00); this.op(0x71); this.i32c(8); this.op(0x74); this.op(0x72);
        this.getL(L_T0); this.i32c(8); this.op(0x76); this.i32c(0xFF00); this.op(0x71); this.op(0x72);
        this.getL(L_T0); this.i32c(24); this.op(0x76); this.op(0x72);
        this.setL(L_EAX + r);
        return;
      }
      case 'cwde':
        this.getL(L_EAX); this.op(0xC1); this.setL(L_EAX);
        return;
      case 'cdq':
        this.getL(L_EAX); this.i32c(31); this.op(0x75); this.setL(L_EAX + 2); // shr_s 31
        return;
      case 'sahf':
        this.getL(L_EAX); this.i32c(8); this.op(0x76); this.teeL(L_T0);
        this.i32c(1); this.op(0x71); this.setL(L_CF);
        this.getL(L_T0); this.i32c(2); this.op(0x76); this.i32c(1); this.op(0x71); this.setL(L_PF);
        this.getL(L_T0); this.i32c(6); this.op(0x76); this.i32c(1); this.op(0x71); this.setL(L_ZF);
        this.getL(L_T0); this.i32c(7); this.op(0x76); this.i32c(1); this.op(0x71); this.setL(L_SF);
        return;
      case 'lahf':
        // AH = (SF << 7) | (ZF << 6) | (PF << 2) | 0x02 | CF
        this.getL(L_EAX); this.i32c(~0xFF00); this.op(0x71);
        this.getL(L_CF); this.i32c(2); this.op(0x72);
        this.getL(L_PF); this.i32c(2); this.op(0x74); this.op(0x72);
        this.getL(L_ZF); this.i32c(6); this.op(0x74); this.op(0x72);
        this.getL(L_SF); this.i32c(7); this.op(0x74); this.op(0x72);
        this.i32c(8); this.op(0x74); this.op(0x72);
        this.setL(L_EAX);
        return;

      case 'push_r':
        this.getL(L_EAX + (insn.op - 0x50)); this.setL(L_T0);
        this.emitPush32FromStack();
        return;
      case 'push_imm':
        this.i32c(insn.imm); this.setL(L_T0);
        this.emitPush32FromStack();
        return;
      case 'push_rm':
        this.emitReadRm32(m, seg); this.setL(L_T0);
        this.emitPush32FromStack();
        return;
      case 'pop_r':
        this.emitPop32To(L_EAX + (insn.op - 0x58));
        return;
      case 'pop_rm':
        this.emitPop32To(L_T0);
        if (m.isReg) { this.getL(L_T0); this.setL(L_EAX + m.rm); }
        else { this.emitAddr(m, seg); this.getL(L_T0); this.store32(0); }
        return;
      case 'leave':
        this.getL(L_EAX + 5); this.setL(L_EAX + 4); // esp = ebp
        this.emitPop32To(L_EAX + 5);                 // pop ebp
        return;

      case 'incdec_r': {
        const r = insn.op & 7;
        const isDec = insn.op >= 0x48;
        if ((live & (F_PF | F_ZF | F_SF | F_OF)) === 0) {
          this.getL(L_EAX + r); this.i32c(1); this.op(isDec ? 0x6B : 0x6A); this.setL(L_EAX + r);
          return;
        }
        this.getL(L_EAX + r); this.setL(L_T0);
        this.i32c(1); this.setL(L_T1);
        this.emitAlu32(isDec ? 5 : 0, live & ~F_CF);
        this.getL(L_T2); this.setL(L_EAX + r);
        return;
      }

      case 'alu_rm': {
        const aluOp = (insn.op >> 3) & 7;
        const sub = insn.op & 7;
        const is8 = (sub & 1) === 0;
        const dirToReg = (sub & 2) !== 0;
        if (is8) {
          if (dirToReg) {
            this.emitGetR8(m.reg); this.setL(L_T0);
            this.emitReadRm8(m, seg); this.setL(L_T1);
            this.emitAlu8(aluOp, live);
            if (aluOp !== 7) { this.getL(L_T2); this.emitSetR8(m.reg); }
          } else {
            let addrSaved = false;
            if (!m.isReg) { this.emitAddr(m, seg); this.teeL(L_T3); this.load8u(0); this.setL(L_T0); addrSaved = true; }
            else { this.emitGetR8(m.rm); this.setL(L_T0); }
            this.emitGetR8(m.reg); this.setL(L_T1);
            if (addrSaved) { this.getL(L_T3); this.op(0xAD); this.setL(L_T64); }
            this.emitAlu8(aluOp, live);
            if (aluOp !== 7) {
              if (m.isReg) { this.getL(L_T2); this.emitSetR8(m.rm); }
              else { this.getL(L_T64); this.op(0xA7); this.getL(L_T2); this.store8(0); }
            }
          }
        } else if (insn.op16) {
          if (dirToReg) {
            this.emitGetR16(m.reg); this.setL(L_T0);
            this.emitReadRm16(m, seg); this.setL(L_T1);
            this.emitAlu16(aluOp, live);
            if (aluOp !== 7) { this.getL(L_T2); this.emitSetR16(m.reg); }
          } else {
            let addrSaved = false;
            if (!m.isReg) { this.emitAddr(m, seg); this.teeL(L_T3); this.load16u(0); this.setL(L_T0); addrSaved = true; }
            else { this.emitGetR16(m.rm); this.setL(L_T0); }
            this.emitGetR16(m.reg); this.setL(L_T1);
            if (addrSaved) { this.getL(L_T3); this.op(0xAD); this.setL(L_T64); }
            this.emitAlu16(aluOp, live);
            if (aluOp !== 7) {
              if (m.isReg) { this.getL(L_T2); this.emitSetR16(m.rm); }
              else { this.getL(L_T64); this.op(0xA7); this.getL(L_T2); this.store16(0); }
            }
          }
        } else {
          if (aluOp === 6 && m.isReg && m.reg === m.rm && live === 0) {
            this.i32c(0); this.setL(L_EAX + m.reg);
            return;
          }
          if (dirToReg) {
            this.getL(L_EAX + m.reg); this.setL(L_T0);
            this.emitReadRm32(m, seg); this.setL(L_T1);
            this.emitAlu32(aluOp, live);
            if (aluOp !== 7) { this.getL(L_T2); this.setL(L_EAX + m.reg); }
          } else {
            if (!m.isReg) { this.emitAddr(m, seg); this.teeL(L_T3); this.load32(0); this.setL(L_T0); }
            else { this.getL(L_EAX + m.rm); this.setL(L_T0); }
            this.getL(L_EAX + m.reg); this.setL(L_T1);
            this.emitAlu32(aluOp, live);
            if (aluOp !== 7) {
              if (m.isReg) { this.getL(L_T2); this.setL(L_EAX + m.rm); }
              else { this.getL(L_T3); this.getL(L_T2); this.store32(0); }
            }
          }
        }
        return;
      }

      case 'alu_imm_acc8': {
        const aluOp = (insn.op >> 3) & 7;
        this.emitGetR8(0); this.setL(L_T0);
        this.i32c(insn.imm); this.setL(L_T1);
        this.emitAlu8(aluOp, live);
        if (aluOp !== 7) { this.getL(L_T2); this.emitSetR8(0); }
        return;
      }
      case 'alu_imm_acc16': {
        const aluOp = (insn.op >> 3) & 7;
        this.emitGetR16(0); this.setL(L_T0);
        this.i32c(insn.imm); this.setL(L_T1);
        this.emitAlu16(aluOp, live);
        if (aluOp !== 7) { this.getL(L_T2); this.emitSetR16(0); }
        return;
      }
      case 'alu_imm_acc32': {
        const aluOp = (insn.op >> 3) & 7;
        this.getL(L_EAX); this.setL(L_T0);
        this.i32c(insn.imm); this.setL(L_T1);
        this.emitAlu32(aluOp, live);
        if (aluOp !== 7) { this.getL(L_T2); this.setL(L_EAX); }
        return;
      }
      case 'alu_rm_imm8': {
        const aluOp = m.reg;
        if (!m.isReg) { this.emitAddr(m, seg); this.teeL(L_T3); this.load8u(0); this.setL(L_T0); this.getL(L_T3); this.op(0xAD); this.setL(L_T64); }
        else { this.emitGetR8(m.rm); this.setL(L_T0); }
        this.i32c(insn.imm); this.setL(L_T1);
        this.emitAlu8(aluOp, live);
        if (aluOp !== 7) {
          if (m.isReg) { this.getL(L_T2); this.emitSetR8(m.rm); }
          else { this.getL(L_T64); this.op(0xA7); this.getL(L_T2); this.store8(0); }
        }
        return;
      }
      case 'alu_rm_imm16': {
        const aluOp = m.reg;
        if (!m.isReg) { this.emitAddr(m, seg); this.teeL(L_T3); this.load16u(0); this.setL(L_T0); this.getL(L_T3); this.op(0xAD); this.setL(L_T64); }
        else { this.emitGetR16(m.rm); this.setL(L_T0); }
        this.i32c(insn.imm); this.setL(L_T1);
        this.emitAlu16(aluOp, live);
        if (aluOp !== 7) {
          if (m.isReg) { this.getL(L_T2); this.emitSetR16(m.rm); }
          else { this.getL(L_T64); this.op(0xA7); this.getL(L_T2); this.store16(0); }
        }
        return;
      }
      case 'alu_rm_imm32': {
        const aluOp = m.reg;
        if (!m.isReg) { this.emitAddr(m, seg); this.teeL(L_T3); this.load32(0); this.setL(L_T0); }
        else { this.getL(L_EAX + m.rm); this.setL(L_T0); }
        this.i32c(insn.imm); this.setL(L_T1);
        this.emitAlu32(aluOp, live);
        if (aluOp !== 7) {
          if (m.isReg) { this.getL(L_T2); this.setL(L_EAX + m.rm); }
          else { this.getL(L_T3); this.getL(L_T2); this.store32(0); }
        }
        return;
      }

      case 'test_rm':
        if (insn.op === 0x84) {
          this.emitReadRm8(m, seg); this.setL(L_T0);
          this.emitGetR8(m.reg); this.setL(L_T1);
          this.emitAlu8(4, live);
        } else if (insn.op16) {
          this.emitReadRm16(m, seg); this.setL(L_T0);
          this.emitGetR16(m.reg); this.setL(L_T1);
          this.emitAlu16(4, live);
        } else {
          this.emitReadRm32(m, seg); this.setL(L_T0);
          this.getL(L_EAX + m.reg); this.setL(L_T1);
          this.emitAlu32(4, live);
        }
        return;
      case 'test_acc8':
        this.emitGetR8(0); this.setL(L_T0);
        this.i32c(insn.imm); this.setL(L_T1);
        this.emitAlu8(4, live);
        return;
      case 'test_acc16':
        this.emitGetR16(0); this.setL(L_T0);
        this.i32c(insn.imm); this.setL(L_T1);
        this.emitAlu16(4, live);
        return;
      case 'test_acc32':
        this.getL(L_EAX); this.setL(L_T0);
        this.i32c(insn.imm); this.setL(L_T1);
        this.emitAlu32(4, live);
        return;
      case 'test_rm_imm8':
        this.emitReadRm8(m, seg); this.setL(L_T0);
        this.i32c(insn.imm); this.setL(L_T1);
        this.emitAlu8(4, live);
        return;
      case 'test_rm_imm16':
        this.emitReadRm16(m, seg); this.setL(L_T0);
        this.i32c(insn.imm); this.setL(L_T1);
        this.emitAlu16(4, live);
        return;
      case 'test_rm_imm32':
        this.emitReadRm32(m, seg); this.setL(L_T0);
        this.i32c(insn.imm); this.setL(L_T1);
        this.emitAlu32(4, live);
        return;

      case 'imul_rm':
      case 'imul_imm': {
        if ((live & (F_CF | F_OF)) === 0) {
          if (insn.kind === 'imul_rm') {
            this.getL(L_EAX + m.reg); this.emitReadRm32(m); this.op(0x6C); // i32.mul
          } else {
            this.emitReadRm32(m); this.i32c(insn.imm); this.op(0x6C);
          }
          this.setL(L_EAX + m.reg);
          return;
        }
        if (insn.kind === 'imul_rm') {
          this.getL(L_EAX + m.reg); this.op(0xAC); // i64.extend_i32_s
          this.emitReadRm32(m); this.op(0xAC);
        } else {
          this.emitReadRm32(m); this.op(0xAC);
          this.i64c(insn.imm);
        }
        this.op(0x7E); this.teeL(L_T64); // i64.mul
        this.op(0xA7); this.teeL(L_EAX + m.reg);
        this.op(0xAC); this.getL(L_T64); this.op(0x52); // i64.ne
        this.teeL(L_CF); this.setL(L_OF);
        return;
      }

      case 'grp3_32': {
        if (m.reg === 2) { // NOT r/m32
          if (m.isReg) { this.getL(L_EAX + m.rm); this.i32c(-1); this.op(0x73); this.setL(L_EAX + m.rm); }
          else { this.emitAddr(m); this.teeL(L_T3); this.load32(0); this.i32c(-1); this.op(0x73); this.setL(L_T2); this.getL(L_T3); this.getL(L_T2); this.store32(0); }
          return;
        }
        if (m.reg === 3) { // NEG r/m32 (0 - v)
          this.i32c(0); this.setL(L_T0);
          if (m.isReg) { this.getL(L_EAX + m.rm); this.setL(L_T1); }
          else { this.emitAddr(m); this.teeL(L_T3); this.load32(0); this.setL(L_T1); }
          this.emitAlu32(5, live);
          if (m.isReg) { this.getL(L_T2); this.setL(L_EAX + m.rm); }
          else { this.getL(L_T3); this.getL(L_T2); this.store32(0); }
          return;
        }
        if (m.reg === 4) { // MUL r/m32 -> EDX:EAX
          this.getL(L_EAX); this.op(0xAD);
          this.emitReadRm32(m); this.op(0xAD);
          this.op(0x7E); this.teeL(L_T64);
          this.op(0xA7); this.setL(L_EAX);
          this.getL(L_T64); this.i64c(32); this.op(0x88); this.op(0xA7); this.teeL(L_EAX + 2);
          if (live & (F_CF | F_OF)) { this.i32c(0); this.op(0x47); this.teeL(L_CF); this.setL(L_OF); }
          else { this.op(0x1A); }
          return;
        }
        if (m.reg === 5) { // IMUL r/m32 -> EDX:EAX
          this.getL(L_EAX); this.op(0xAC);
          this.emitReadRm32(m); this.op(0xAC);
          this.op(0x7E); this.teeL(L_T64);
          this.op(0xA7); this.setL(L_EAX);
          this.getL(L_T64); this.i64c(32); this.op(0x88); this.op(0xA7); this.setL(L_EAX + 2);
          if (live & (F_CF | F_OF)) {
            this.getL(L_EAX); this.op(0xAC); this.getL(L_T64); this.op(0x52);
            this.teeL(L_CF); this.setL(L_OF);
          }
          return;
        }
        if (m.reg === 6 || m.reg === 7) { // DIV / IDIV r/m32
          // Flush virtual x87 FPU stack BEFORE conditional branch so the div-by-zero
          // fallback path cannot wipe compile-time vFpu state for the non-zero else path!
          this.emitFlushVFpu();
          this.emitReadRm32(m); this.teeL(L_T0);
          this.op(0x45);
          this.ifOp();
            this.depthToExit++;
            this.emitStepOneFallback(insn);
            this.depthToExit--;
          this.elseOp();
            this.getL(L_EAX + 2); this.op(0xAD); this.i64c(32); this.op(0x86);
            this.getL(L_EAX); this.op(0xAD); this.op(0x84);
            this.setL(L_T64);
            if (m.reg === 6) {
              this.getL(L_T64); this.getL(L_T0); this.op(0xAD); this.op(0x80); this.op(0xA7); this.setL(L_EAX);
              this.getL(L_T64); this.getL(L_T0); this.op(0xAD); this.op(0x82); this.op(0xA7); this.setL(L_EAX + 2);
            } else {
              this.getL(L_T64); this.getL(L_T0); this.op(0xAC); this.op(0x7F); this.op(0xA7); this.setL(L_EAX);
              this.getL(L_T64); this.getL(L_T0); this.op(0xAC); this.op(0x81); this.op(0xA7); this.setL(L_EAX + 2);
            }
          this.end();
          return;
        }
        return;
      }

      case 'shift_imm':
      case 'shift_1cl': {
        const is8 = (insn.op & 1) === 0;
        const sop = m.reg; // 4=SHL, 5=SHR, 7=SAR
        if (insn.kind === 'shift_imm') {
          const cnt = insn.imm & 31;
          if (cnt === 0) return;
          this.i32c(cnt); this.setL(L_T1);
        } else if (insn.op <= 0xD1) {
          this.i32c(1); this.setL(L_T1);
        } else {
          this.getL(L_EAX + 1); this.i32c(31); this.op(0x71); this.setL(L_T1);
        }

        const emitShiftBody = () => {
          if (!m.isReg) {
            this.emitAddr(m); this.teeL(L_T3);
            if (is8) this.load8u(0); else this.load32(0);
            this.setL(L_T0);
          } else {
            if (is8) this.emitGetR8(m.rm); else this.getL(L_EAX + m.rm);
            this.setL(L_T0);
          }
          if (is8) {
            if (!m.isReg) { this.getL(L_T3); this.op(0xAD); this.setL(L_T64); }
            if (sop === 4) {
              this.getL(L_T0); this.getL(L_T1); this.op(0x74); this.teeL(L_T3);
              this.i32c(0xFF); this.op(0x71); this.setL(L_T2);
              if (live & (F_CF | F_OF)) { this.getL(L_T3); this.i32c(8); this.op(0x76); this.i32c(1); this.op(0x71); this.setL(L_CF); }
              if (live & F_OF) { this.getL(L_T2); this.i32c(7); this.op(0x76); this.getL(L_CF); this.op(0x73); this.i32c(1); this.op(0x71); this.setL(L_OF); }
            } else if (sop === 5) {
              if (live & F_CF) { this.getL(L_T0); this.getL(L_T1); this.i32c(1); this.op(0x6B); this.op(0x76); this.i32c(1); this.op(0x71); this.setL(L_CF); }
              this.getL(L_T0); this.getL(L_T1); this.op(0x76); this.i32c(0xFF); this.op(0x71); this.setL(L_T2);
              if (live & F_OF) { this.getL(L_T0); this.i32c(7); this.op(0x76); this.i32c(1); this.op(0x71); this.setL(L_OF); }
            } else {
              if (live & F_CF) { this.getL(L_T0); this.op(0xC0); this.getL(L_T1); this.i32c(1); this.op(0x6B); this.op(0x75); this.i32c(1); this.op(0x71); this.setL(L_CF); }
              this.getL(L_T0); this.op(0xC0); this.getL(L_T1); this.op(0x75); this.i32c(0xFF); this.op(0x71); this.setL(L_T2);
              if (live & F_OF) { this.i32c(0); this.setL(L_OF); }
            }
            if (live & (F_ZF | F_SF | F_PF)) this.emitSetZSP8(L_T2, live);
            if (m.isReg) { this.getL(L_T2); this.emitSetR8(m.rm); }
            else { this.getL(L_T64); this.op(0xA7); this.getL(L_T2); this.store8(0); }
          } else {
            if (sop === 4) {
              if (live & (F_CF | F_OF)) { this.getL(L_T0); this.i32c(32); this.getL(L_T1); this.op(0x6B); this.op(0x76); this.i32c(1); this.op(0x71); this.setL(L_CF); }
              this.getL(L_T0); this.getL(L_T1); this.op(0x74); this.setL(L_T2);
              if (live & F_OF) { this.getL(L_T2); this.i32c(31); this.op(0x76); this.getL(L_CF); this.op(0x73); this.setL(L_OF); }
            } else if (sop === 5) {
              if (live & F_CF) { this.getL(L_T0); this.getL(L_T1); this.i32c(1); this.op(0x6B); this.op(0x76); this.i32c(1); this.op(0x71); this.setL(L_CF); }
              this.getL(L_T0); this.getL(L_T1); this.op(0x76); this.setL(L_T2);
              if (live & F_OF) { this.getL(L_T0); this.i32c(31); this.op(0x76); this.setL(L_OF); }
            } else {
              if (live & F_CF) { this.getL(L_T0); this.getL(L_T1); this.i32c(1); this.op(0x6B); this.op(0x75); this.i32c(1); this.op(0x71); this.setL(L_CF); }
              this.getL(L_T0); this.getL(L_T1); this.op(0x75); this.setL(L_T2);
              if (live & F_OF) { this.i32c(0); this.setL(L_OF); }
            }
            if (live & (F_ZF | F_SF | F_PF)) this.emitSetZSP32(L_T2, live);
            if (m.isReg) { this.getL(L_T2); this.setL(L_EAX + m.rm); }
            else { this.getL(L_T3); this.getL(L_T2); this.store32(0); }
          }
        };

        if (insn.kind === 'shift_1cl' && insn.op >= 0xD2) {
          this.getL(L_T1);
          this.ifOp();
            emitShiftBody();
          this.end();
        } else {
          emitShiftBody();
        }
        return;
      }

      case 'cmovcc':
        this.emitCond(insn.op2 & 15);
        this.ifOp();
          this.emitReadRm32(m); this.setL(L_EAX + m.reg);
        this.end();
        return;

      case 'setcc':
        if (m.isReg) { this.emitCond(insn.op2 & 15); this.emitSetR8(m.rm); }
        else { this.emitAddr(m); this.emitCond(insn.op2 & 15); this.store8(0); }
        return;

      case 'fpu':
        if (!this.emitFpu(insn)) this.emitStepOneFallback(insn);
        return;

      case 'sse':
        if (!this.emitSse(insn)) this.emitStepOneFallback(insn);
        return;

      case 'call_rel':
      case 'call_rm': {
        // Check direct leaf inlining FIRST (pure integer leaf never touches FPU!)
        if (insn.kind === 'call_rel') {
          const leaf = this.leafCfgs ? this.leafCfgs.get(insn.target) : undefined;
          if (leaf && leaf.entryLiveFlags === 0 && (live & ~leaf.writtenFlags) === 0) {
            this.i32c(insn.nextPc); this.setL(L_T0);
            this.emitPush32FromStack();
            const bodyInsns = leaf.blocks[0].insns;
            const lastRet = bodyInsns[bodyInsns.length - 1];
            for (let li = 0; li < bodyInsns.length - 1; li++) {
              const lins = bodyInsns[li];
              if (lins.kind === 'incdec_rm') this.emitIncDecRm(lins);
              else this.emitInsn(lins, bodyInsns.length);
            }
            this.getL(L_EAX + 4); this.i32c(4 + (lastRet.imm || 0)); this.op(0x6A); this.setL(L_EAX + 4);
            this.emitAddInsnCount(bodyInsns.length);
            return;
          }
        }

        this.emitFlushVFpu();
        if (insn.kind === 'call_rm') {
          this.emitReadRm32(m, seg); this.setL(L_T1);
        }
        this.i32c(insn.nextPc); this.setL(L_T0);
        this.emitPush32FromStack();

        // Check direct HLE shortcut, direct intra-batch call, or direct table slot call!
        if (insn.kind === 'call_rel') {
          const hle = this._lookupHle(insn.target);
          if (hle !== undefined) {
            this.emitSyncOut(0);
            this.getL(L_C); this.i32c(hle.fallEip); this.store32(OFF_EIP);
            this.getL(L_C); this.i32c(hle.id); this.call(FN_EXEC_HLE);
            this.getL(L_C); this.load32(OFF_STOP_REASON);
            this.getL(L_C); this.load32(OFF_EIP); this.i32c(insn.nextPc); this.op(0x47);
            this.op(0x72);
            this.ifOp();
              this.getL(L_C); this.load32(OFF_STOP_REASON); this.op(0x45);
              this.getL(L_C); this.load64(OFF_INSN_COUNT); this.getL(L_STOP); this.op(0x54); // i64.lt_u
              this.op(0x71);
              this.ifOp();
                this.getL(L_C); this.getL(L_C); this.load32(OFF_EIP);
                this.i32c(insn.nextPc); this.getL(L_STOP); this.getL(L_DEPTH);
                this.call(FN_JIT_CALL);
              this.end();
              this.getL(L_C); this.load32(OFF_STOP_REASON);
              this.getL(L_C); this.load32(OFF_EIP); this.i32c(insn.nextPc); this.op(0x47);
              this.op(0x72);
              this.getL(L_C); this.load64(OFF_INSN_COUNT); this.getL(L_STOP); this.op(0x5A); // i64.ge_u
              this.op(0x72);
              this.ifOp();
                this.br(this.depthToExit + 2);
              this.end();
            this.end();
            this.emitSyncIn(live);
            return;
          }

          const batchIdx = this.batchMap ? this.batchMap.get(insn.target) : undefined;
          const slot = batchIdx === undefined && this.compiled ? this.compiled.get(insn.target) : undefined;
          if (batchIdx !== undefined || slot !== undefined) {
            this.emitSyncOut(0);
            this.getL(L_DEPTH); this.i32c(384); this.op(0x48); // i32.lt_s
            this.ifOp();
              this.getL(L_C); this.getL(L_STOP); this.getL(L_DEPTH); this.i32c(1); this.op(0x6A);
              if (batchIdx !== undefined) this.call(3 + batchIdx);
              else { this.i32c(slot); this.callIndirect(3, 0); }
            this.elseOp();
              this.getL(L_C); this.i32c(insn.target); this.i32c(insn.nextPc); this.getL(L_STOP); this.getL(L_DEPTH);
              this.call(FN_JIT_CALL);
            this.end();
            this.getL(L_C); this.load32(OFF_STOP_REASON);
            this.getL(L_C); this.load32(OFF_EIP); this.i32c(insn.nextPc); this.op(0x47);
            this.op(0x72);
            this.getL(L_C); this.load64(OFF_INSN_COUNT); this.getL(L_STOP); this.op(0x5A); // i64.ge_u
            this.op(0x72);
            this.ifOp();
              this.getL(L_C); this.load32(OFF_STOP_REASON); this.op(0x45);
              this.getL(L_C); this.load64(OFF_INSN_COUNT); this.getL(L_STOP); this.op(0x54); // i64.lt_u
              this.op(0x71);
              this.ifOp();
                this.getL(L_C); this.getL(L_C); this.load32(OFF_EIP);
                this.i32c(insn.nextPc); this.getL(L_STOP); this.getL(L_DEPTH);
                this.call(FN_JIT_CALL);
              this.end();
              this.getL(L_C); this.load32(OFF_STOP_REASON);
              this.getL(L_C); this.load32(OFF_EIP); this.i32c(insn.nextPc); this.op(0x47);
              this.op(0x72);
              this.getL(L_C); this.load64(OFF_INSN_COUNT); this.getL(L_STOP); this.op(0x5A); // i64.ge_u
              this.op(0x72);
              this.ifOp();
                this.br(this.depthToExit + 2);
              this.end();
            this.end();
            this.emitSyncIn(live);
            return;
          }
        }

        // Inline 1-probe hash lookup + direct call_indirect for indirect/virtual calls (call_rm)!
        if (insn.kind === 'call_rm') {
          this.emitSyncOut(0);
          // L_T2 = ((L_T1 * 2654435761) >>> 15) << 2
          this.getL(L_T1); this.i32c(2654435761 | 0); this.op(0x6C); // i32.mul
          this.i32c(JIT_HT_SHIFT); this.op(0x76); // i32.shr_u
          this.i32c(2); this.op(0x74); // i32.shl
          this.teeL(L_T2);
          // Check depth < 384 && keys[idx] == target && slot != 0 && slot != -1
          this.load32(JIT_KEYS_ADDR); this.getL(L_T1); this.op(0x46); // key == target
          this.getL(L_DEPTH); this.i32c(384); this.op(0x48); // depth < 384
          this.op(0x71); // and
          this.ifOp();
            this.getL(L_T2); this.load32(JIT_SLOTS_ADDR); this.teeL(L_T3);
            this.i32c(0); this.op(0x47); // slot != 0
            this.getL(L_T3); this.i32c(-1); this.op(0x47); // slot != JIT_BLACKLIST
            this.op(0x71);
            this.ifOp();
              this.getL(L_C); this.getL(L_STOP); this.getL(L_DEPTH); this.i32c(1); this.op(0x6A);
              this.getL(L_T3); this.callIndirect(3, 0);
            this.elseOp();
              this.getL(L_C); this.getL(L_T1); this.i32c(insn.nextPc); this.getL(L_STOP); this.getL(L_DEPTH);
              this.call(FN_JIT_CALL);
            this.end();
          this.elseOp();
            this.getL(L_C); this.getL(L_T1); this.i32c(insn.nextPc); this.getL(L_STOP); this.getL(L_DEPTH);
            this.call(FN_JIT_CALL);
          this.end();
          // Handle rare non-return / fallback / budget exhaustion
          this.getL(L_C); this.load32(OFF_STOP_REASON);
          this.getL(L_C); this.load32(OFF_EIP); this.i32c(insn.nextPc); this.op(0x47);
          this.op(0x72);
          this.getL(L_C); this.load64(OFF_INSN_COUNT); this.getL(L_STOP); this.op(0x5A); // i64.ge_u
          this.op(0x72);
          this.ifOp();
            this.getL(L_C); this.load32(OFF_STOP_REASON); this.op(0x45);
            this.getL(L_C); this.load64(OFF_INSN_COUNT); this.getL(L_STOP); this.op(0x54); // i64.lt_u
            this.op(0x71);
            this.ifOp();
              this.getL(L_C); this.getL(L_C); this.load32(OFF_EIP);
              this.i32c(insn.nextPc); this.getL(L_STOP); this.getL(L_DEPTH);
              this.call(FN_JIT_CALL);
            this.end();
            this.getL(L_C); this.load32(OFF_STOP_REASON);
            this.getL(L_C); this.load32(OFF_EIP); this.i32c(insn.nextPc); this.op(0x47);
            this.op(0x72);
            this.getL(L_C); this.load64(OFF_INSN_COUNT); this.getL(L_STOP); this.op(0x5A); // i64.ge_u
            this.op(0x72);
            this.ifOp();
              this.br(this.depthToExit + 2);
            this.end();
          this.end();
          this.emitSyncIn(live);
          return;
        }

        // General call via x86_jit_call(c, target, ret_eip, stop_insn, depth)
        this.emitSyncOut(0);
        this.getL(L_C);
        this.i32c(insn.target);
        this.i32c(insn.nextPc);
        this.getL(L_STOP);
        this.getL(L_DEPTH);
        this.call(FN_JIT_CALL);
        this.getL(L_C); this.load32(OFF_STOP_REASON);
        this.getL(L_C); this.load32(OFF_EIP); this.i32c(insn.nextPc); this.op(0x47);
        this.op(0x72);
        this.getL(L_C); this.load64(OFF_INSN_COUNT); this.getL(L_STOP); this.op(0x5A); // i64.ge_u
        this.op(0x72);
        this.ifOp();
          this.br(this.depthToExit + 1);
        this.end();
        this.emitSyncIn(live);
        return;
      }

      case 'ret':
        this.emitFlushVFpu();
        this.emitPop32To(L_T0);
        if (insn.imm > 0) {
          this.getL(L_EAX + 4); this.i32c(insn.imm); this.op(0x6A); this.setL(L_EAX + 4);
        }
        this.emitAddInsnCount(blockInsns);
        this.emitSyncOut(this.cfg.writtenFlags);
        this.getL(L_C); this.getL(L_T0); this.store32(OFF_EIP);
        this.br(this.depthToExit);
        return;

      case 'jmp_rel':
        this.emitBranchTo(insn.target, insn.pc, blockInsns);
        return;

      case 'jmp_rm': {
        this.emitFlushVFpu();
        if (insn.jumpTable && this.multiBlock) {
          const jt = insn.jumpTable;
          const len = jt.targets.length;
          const biList = jt.targets.map((t) => {
            const bi = this.cfg.blockIndexByPc.get(t);
            return bi !== undefined ? bi : -1;
          });
          // Fast-path: bounds-checked native WebAssembly br_table switch dispatch!
          this.getL(L_EAX + jt.reg); this.teeL(L_T0);
          this.i32c(len); this.op(0x49); // i32.lt_u
          this.ifOp();
            this.i32c(-1); this.setL(L_T1);
            this.block(); // $jtDone
            if (len <= 32) {
              for (let i = 0; i < len; i++) this.block();
              this.getL(L_T0);
              this.b.u8(0x0E); this.b.uleb(len);
              for (let i = 0; i < len; i++) this.b.uleb(i);
              this.b.uleb(len); // default -> $jtDone
              for (let i = 0; i < len; i++) {
                this.end();
                this.i32c(biList[i]); this.setL(L_T1);
                this.br(len - 1 - i); // -> $jtDone
              }
            } else {
              // 2-level br_table (groups of 16) keeps max nesting depth <= 18 even for 256 cases!
              const G = 16;
              const M = Math.ceil(len / G);
              for (let g = 0; g < M; g++) this.block();
              this.getL(L_T0); this.i32c(4); this.op(0x76); // idx >> 4
              this.b.u8(0x0E); this.b.uleb(M);
              for (let g = 0; g < M; g++) this.b.uleb(g);
              this.b.uleb(M); // default -> $jtDone
              for (let g = 0; g < M; g++) {
                this.end(); // closes $grp_g
                const base = g * G;
                const k = Math.min(G, len - base);
                const remGroups = M - 1 - g;
                for (let j = 0; j < k; j++) this.block();
                this.getL(L_T0); this.i32c(15); this.op(0x71); // idx & 15
                this.b.u8(0x0E); this.b.uleb(k);
                for (let j = 0; j < k; j++) this.b.uleb(j);
                this.b.uleb(k + remGroups); // default -> $jtDone
                for (let j = 0; j < k; j++) {
                  this.end();
                  this.i32c(biList[base + j]); this.setL(L_T1);
                  this.br((k - 1 - j) + remGroups); // -> $jtDone
                }
              }
            }
            this.end(); // $jtDone
            this.getL(L_T1); this.i32c(0); this.op(0x4E); // i32.ge_s
            this.ifOp();
              this.emitAddInsnCount(blockInsns);
              if (jt.targets.some((t) => t <= insn.pc)) {
                this.emitFlushInsnCount();
                this.getL(L_C); this.load64(OFF_INSN_COUNT);
                this.getL(L_STOP); this.op(0x5A); // i64.ge_u
                this.ifOp();
                  this.emitSyncOut();
                  this.getL(L_T0); this.i32c(2); this.op(0x74); this.load32(jt.tblAddr);
                  this.setL(L_T2);
                  this.getL(L_C); this.getL(L_T2); this.store32(OFF_EIP);
                  this.br(this.depthToExit + 3);
                this.end();
              }
              this.getL(L_T1); this.setL(L_PC);
              this.br(this.depthToDispatch + 2);
            this.end();
          this.end();
        }
        // Fallback: out-of-bounds or non-switch indirect jmp exits JIT cleanly
        this.emitReadRm32(m, seg); this.setL(L_T0);
        this.emitAddInsnCount(blockInsns);
        this.emitSyncOut(this.cfg.writtenFlags);
        this.getL(L_C); this.getL(L_T0); this.store32(OFF_EIP);
        this.br(this.depthToExit);
        return;
      }

      case 'jcc': {
        this.emitFlushVFpu();
        const cc = (insn.op === 0x0F ? insn.op2 : insn.op) & 15;
        this.emitCond(cc);
        this.ifOp();
          this.depthToDispatch++;
          this.depthToExit++;
          this.emitBranchTo(insn.target, insn.pc, blockInsns);
          this.depthToDispatch--;
          this.depthToExit--;
        this.end();
        this.emitBranchTo(insn.nextPc, insn.pc, blockInsns);
        return;
      }

      case 'fallback':
      default:
        this.emitStepOneFallback(insn);
        return;
    }
  }

  emitIncDecRm(insn) {
    const m = insn.modrm;
    const isDec = m.reg === 1;
    const live = (insn.liveAfter !== undefined ? insn.liveAfter : F_ALL) & ~F_CF;
    if (!m.isReg) { this.emitAddr(m, insn.seg); this.teeL(L_T3); this.load32(0); this.setL(L_T0); }
    else { this.getL(L_EAX + m.rm); this.setL(L_T0); }
    this.i32c(1); this.setL(L_T1);
    this.emitAlu32(isDec ? 5 : 0, live);
    if (m.isReg) { this.getL(L_T2); this.setL(L_EAX + m.rm); }
    else { this.getL(L_T3); this.getL(L_T2); this.store32(0); }
  }

  emitBlockBody(block) {
    this.vFpu.length = 0;
    const insns = block.insns;
    for (let i = 0; i < insns.length; i++) {
      const ins = insns[i];
      if (ins.kind === 'incdec_rm') this.emitIncDecRm(ins);
      else this.emitInsn(ins, insns.length);
    }
    // If block did not end in a terminator, flush virtual FPU and fall through to nextPc
    const last = insns[insns.length - 1];
    if (last && last.kind !== 'ret' && last.kind !== 'jmp_rel' && last.kind !== 'jmp_rm' && last.kind !== 'jcc' && last.kind !== 'hle') {
      this.emitBranchTo(last.nextPc, last.pc, insns.length);
    } else {
      this.vFpu.length = 0;
    }
  }

  buildBodyBytes() {
    // Local declarations: 19 i32 (3..21), 1 i64 (22), 10 f64 (23..32), 2 f32 (33..34)
    this.b.uleb(4); // 4 local groups
    this.b.uleb(19); this.b.u8(W_I32);
    this.b.uleb(1);  this.b.u8(W_I64);
    this.b.uleb(10); this.b.u8(W_F64);
    this.b.uleb(2);  this.b.u8(W_F32);

    this.emitSyncIn(this.cfg.entryLiveFlags);

    const N = this.cfg.blocks.length;
    if (N === 1) {
      this.block(); // $exit
      this.depthToExit = 0;
      this.depthToDispatch = 0;
      this.emitBlockBody(this.cfg.blocks[0]);
      this.end();
    } else if (N <= 64) {
      this.i32c(0); this.setL(L_PC);
      this.block(); // $exit
      this.loop();  // $dispatch
      for (let i = 0; i < N; i++) this.block(); // $bb_{N-1} .. $bb_0
      this.getL(L_PC);
      this.b.u8(0x0E); // br_table
      this.b.uleb(N);
      for (let i = 0; i < N; i++) this.b.uleb(i);
      this.b.uleb(N + 1); // default -> $exit
      for (let bi = 0; bi < N; bi++) {
        this.end(); // closes $bb_{bi}
        this.depthToDispatch = N - 1 - bi;
        this.depthToExit = N - bi;
        this.emitBlockBody(this.cfg.blocks[bi]);
      }
      this.end(); // loop $dispatch
      this.end(); // block $exit
    } else {
      // 2-level br_table dispatch (groups of 32) keeps WASM nesting depth <= 66 even for 1024 blocks!
      const G = 32;
      const M = Math.ceil(N / G);
      this.i32c(0); this.setL(L_PC);
      this.block(); // $exit
      this.loop();  // $dispatch
      for (let g = 0; g < M; g++) this.block(); // $grp_{M-1} .. $grp_0
      this.getL(L_PC); this.i32c(5); this.op(0x76); // L_PC >> 5
      this.b.u8(0x0E); // br_table
      this.b.uleb(M);
      for (let g = 0; g < M; g++) this.b.uleb(g);
      this.b.uleb(M + 1); // default -> $exit
      for (let g = 0; g < M; g++) {
        this.end(); // closes $grp_g
        const base = g * G;
        const k = Math.min(G, N - base);
        const remGroups = M - 1 - g;
        for (let j = 0; j < k; j++) this.block(); // $b_{k-1} .. $b_0
        this.getL(L_PC); this.i32c(31); this.op(0x71); // L_PC & 31
        this.b.u8(0x0E); // br_table
        this.b.uleb(k);
        for (let j = 0; j < k; j++) this.b.uleb(j);
        this.b.uleb(k + remGroups + 1); // default -> $exit
        for (let j = 0; j < k; j++) {
          this.end(); // closes $b_j
          this.depthToDispatch = (k - 1 - j) + remGroups;
          this.depthToExit = this.depthToDispatch + 1;
          this.emitBlockBody(this.cfg.blocks[base + j]);
        }
      }
      this.end(); // loop $dispatch
      this.end(); // block $exit
    }

    this.end(); // end of function
    return this.b.toUint8Array();
  }
}

function makeSection(id, payload) {
  const out = new ByteBuf(payload.length + 16);
  out.u8(id);
  out.uleb(payload.length);
  out.bytes(payload);
  return out.toUint8Array();
}

// Assemble a complete WebAssembly binary module containing a batch of JIT functions
export function buildJitModuleBytes(compiledFuncs) {
  // Type 0: (i32, i32, i32, i64, i32) -> ()  [x86_jit_call]
  // Type 1: (i32, i32) -> ()                 [x86_exec_hle]
  // Type 2: (i32) -> ()                      [x86_step_one]
  // Type 3: (i32, i64, i32) -> ()            [JitFn]
  const typeSec = new ByteBuf(64);
  typeSec.uleb(4);
  typeSec.bytes([0x60, 5, W_I32, W_I32, W_I32, W_I64, W_I32, 0]);
  typeSec.bytes([0x60, 2, W_I32, W_I32, 0]);
  typeSec.bytes([0x60, 1, W_I32, 0]);
  typeSec.bytes([0x60, 3, W_I32, W_I64, W_I32, 0]);

  const impSec = new ByteBuf(160);
  impSec.uleb(5);
  // env.memory (min 8192 pages, no max)
  impSec.str('env'); impSec.str('memory'); impSec.u8(0x02); impSec.u8(0x00); impSec.uleb(8192);
  // env.tbl (funcref table, min 0, no max — x86_core's __indirect_function_table)
  impSec.str('env'); impSec.str('tbl'); impSec.u8(0x01); impSec.u8(0x70); impSec.u8(0x00); impSec.uleb(0);
  // env.jit_call (type 0)
  impSec.str('env'); impSec.str('jit_call'); impSec.u8(0x00); impSec.uleb(0);
  // env.exec_hle (type 1)
  impSec.str('env'); impSec.str('exec_hle'); impSec.u8(0x00); impSec.uleb(1);
  // env.step_one (type 2)
  impSec.str('env'); impSec.str('step_one'); impSec.u8(0x00); impSec.uleb(2);

  const n = compiledFuncs.length;
  const funcSec = new ByteBuf(n + 8);
  funcSec.uleb(n);
  for (let i = 0; i < n; i++) funcSec.uleb(3); // all Type 3 (JitFn)

  const expSec = new ByteBuf(n * 12 + 8);
  expSec.uleb(n);
  for (let i = 0; i < n; i++) {
    expSec.str(`f${i}`);
    expSec.u8(0x00);
    expSec.uleb(3 + i); // function index (after 3 imported functions)
  }

  const codeSec = new ByteBuf(n * 512 + 16);
  codeSec.uleb(n);
  for (let i = 0; i < n; i++) {
    const body = compiledFuncs[i].body;
    codeSec.uleb(body.length);
    codeSec.bytes(body);
  }

  const parts = [
    Uint8Array.from([0x00, 0x61, 0x73, 0x6D, 0x01, 0x00, 0x00, 0x00]),
    makeSection(1, typeSec.toUint8Array()),
    makeSection(2, impSec.toUint8Array()),
    makeSection(3, funcSec.toUint8Array()),
    makeSection(7, expSec.toUint8Array()),
    makeSection(10, codeSec.toUint8Array()),
  ];
  const total = parts.reduce((a, p) => a + p.length, 0);
  const out = new Uint8Array(total);
  let off = 0;
  for (const p of parts) { out.set(p, off); off += p.length; }
  return out;
}

// ---- Runtime Dynamic JIT Manager ----
export class DynamicX86Jit {
  constructor(runtime) {
    this.runtime = runtime;
    this.compiled = new Map(); // eip -> slot
    this.leafCfgs = new Map(); // eip -> pure 1-block leaf CFG eligible for zero-overhead inlining
    this.failed = new Set();
    this.pending = [];
    this.inFlight = false;
    this.hleMap = new Map();   // optional addr -> hleId for direct in-WASM HLE calls
    this.funcEndMap = null;    // optional sorted array of function start addresses from .map
    this.totalFunctions = 0;
    this.totalModules = 0;
    this.totalCompileMs = 0;
    this.enabled = true;
  }

  // Build sorted function boundary table from runtime.symbols (when .map is loaded)
  indexSymbolBoundaries() {
    const syms = this.runtime.symbols;
    if (!syms) return;
    if (Array.isArray(syms.entries) && syms.entries.length > 0) {
      this.funcEndMap = syms.entries.map((e) => e.addr);
    } else if (syms.byAddr && syms.byAddr.size > 0) {
      this.funcEndMap = Array.from(syms.byAddr.keys()).sort((a, b) => a - b);
    }
  }

  _findMaxEnd(eip) {
    if (!this.funcEndMap) return 0;
    const arr = this.funcEndMap;
    let lo = 0, hi = arr.length - 1;
    while (lo <= hi) {
      const mid = (lo + hi) >>> 1;
      if (arr[mid] <= eip) lo = mid + 1;
      else hi = mid - 1;
    }
    return lo < arr.length ? arr[lo] : 0;
  }

  // Fast-path hot queue drain: compiles synchronously when supported (0ms latency during boot/track loads!),
  // with automatic async WebAssembly.instantiate fallback if a browser rejects sync compilation.
  compileHotFast(maxBatch = 96) {
    if (!this.enabled || !this.runtime.wasmCore || !this.runtime.wasmCore.x86_jit_pop_hot) return 0;
    const core = this.runtime.wasmCore;
    const eips = [];
    while (eips.length < maxBatch) {
      const eip = core.x86_jit_pop_hot() >>> 0;
      if (eip === 0) break;
      if (this.compiled.has(eip) || this.failed.has(eip)) continue;
      eips.push(eip);
    }
    if (eips.length === 0) return 0;
    const batch = this._prepareBatch(eips);
    if (batch.length === 0) return 0;
    const t0 = performance.now();
    const wasmBytes = buildJitModuleBytes(batch);
    try {
      const mod = new WebAssembly.Module(wasmBytes);
      const inst = new WebAssembly.Instance(mod, this._imports());
      this._installBatch(batch, inst);
      this.totalCompileMs += performance.now() - t0;
      return batch.length;
    } catch {
      WebAssembly.instantiate(wasmBytes, this._imports()).then(({ instance }) => {
        this._installBatch(batch, instance);
        this.totalCompileMs += performance.now() - t0;
      }).catch((e) => console.warn('[JIT] Async fallback compile failed:', e));
      return 0;
    }
  }

  // Drain hot EIPs reported by x86_core.wasm and queue them for compilation
  drainHotQueue(maxBatch = 96) {
    if (!this.enabled || !this.runtime.wasmCore || !this.runtime.wasmCore.x86_jit_pop_hot) return 0;
    return this.compileHotFast(maxBatch);
  }

  // Synchronously compile a batch of EIPs (used in Node tests or startup pre-warming)
  compileBatchSync(eips) {
    if (!this.enabled || !this.runtime.wasmCore) return 0;
    const batch = this._prepareBatch(eips);
    if (batch.length === 0) return 0;
    const t0 = performance.now();
    const wasmBytes = buildJitModuleBytes(batch);
    const mod = new WebAssembly.Module(wasmBytes);
    const inst = new WebAssembly.Instance(mod, this._imports());
    this._installBatch(batch, inst);
    this.totalCompileMs += performance.now() - t0;
    return batch.length;
  }

  // Asynchronous compilation (spec-safe in all browsers for any module size, never blocks frames)
  async _scheduleCompile() {
    if (this.inFlight || this.pending.length === 0) return;
    this.inFlight = true;
    try {
      while (this.pending.length > 0) {
        const slice = this.pending.splice(0, 32);
        const batch = this._prepareBatch(slice);
        if (batch.length === 0) continue;
        const t0 = performance.now();
        const wasmBytes = buildJitModuleBytes(batch);
        const { instance } = await WebAssembly.instantiate(wasmBytes, this._imports());
        this._installBatch(batch, instance);
        this.totalCompileMs += performance.now() - t0;
      }
    } catch (e) {
      console.warn('[JIT] Batch compile failed:', e);
    } finally {
      this.inFlight = false;
    }
  }

  _imports() {
    const core = this.runtime.wasmCore;
    return {
      env: {
        memory: this.runtime.wasmMemory,
        tbl: core.__indirect_function_table,
        jit_call: core.x86_jit_call,
        exec_hle: core.x86_exec_hle,
        step_one: core.x86_step_one,
      },
    };
  }

  _prepareBatch(eips) {
    const u8 = this.runtime.mem.u8;
    const memLimit = u8.length;
    const core = this.runtime.wasmCore;
    const cfgs = [];
    const seen = new Set();

    // Pass 1: Discover CFGs for hot EIPs + 1-level callee co-compilation so hot
    // call trees share ONE WASM module and dispatch via direct WASM `call`!
    const tryAdd = (eip) => {
      if (seen.has(eip) || this.compiled.has(eip) || this.failed.has(eip)) return null;
      seen.add(eip);
      if (eip < 0x00401000 || eip >= 0x01800000) return null;
      if (u8[eip] === 0x0F && u8[eip + 1] === 0x3F) {
        this.failed.add(eip);
        core.x86_jit_blacklist(eip);
        return null;
      }
      if (u8[eip] === 0xE9 && eip + 5 <= memLimit) {
        const rel = (u8[eip + 1] | (u8[eip + 2] << 8) | (u8[eip + 3] << 16) | (u8[eip + 4] << 24)) | 0;
        const stub = (eip + 5 + rel) >>> 0;
        if (stub >= 0x01910000 && stub + 3 < 0x01914000 && u8[stub] === 0x0F && u8[stub + 1] === 0x3F) {
          this.failed.add(eip);
          core.x86_jit_blacklist(eip);
          return null;
        }
      }
      const maxEnd = this._findMaxEnd(eip);
      const cfg = discoverCFG(u8, eip, memLimit, maxEnd);
      if (!cfg) {
        this.failed.add(eip);
        core.x86_jit_blacklist(eip);
        return null;
      }
      cfgs.push(cfg);
      return cfg;
    };

    for (const eip of eips) tryAdd(eip);

    const primaryCount = cfgs.length;
    const MAX_BATCH_FUNCS = 192;
    for (let i = 0; i < primaryCount && cfgs.length < MAX_BATCH_FUNCS; i++) {
      for (const b of cfgs[i].blocks) {
        for (const ins of b.insns) {
          if (cfgs.length >= MAX_BATCH_FUNCS) break;
          if (ins.kind === 'call_rel' || (ins.kind === 'jmp_rel' && !cfgs[i].blockIndexByPc.has(ins.target))) {
            tryAdd(ins.target);
          }
        }
      }
    }

    if (cfgs.length === 0) return [];

    // Pass 2: Register pure 1-block integer leaf functions for zero-overhead inlining,
    // then emit all functions in the batch with direct intra-batch call & cross-batch slot maps
    for (const cfg of cfgs) {
      if (cfg.blocks.length === 1 && cfg.entryLiveFlags === 0) {
        const insns = cfg.blocks[0].insns;
        if (insns.length >= 1 && insns.length <= 20 && insns[insns.length - 1].kind === 'ret') {
          let pure = true;
          for (let k = 0; k < insns.length - 1; k++) {
            const kind = insns[k].kind;
            if (kind === 'call_rel' || kind === 'call_rm' || kind === 'jmp_rel' || kind === 'jmp_rm' ||
                kind === 'jcc' || kind === 'hle' || kind === 'fallback' || kind === 'fpu' ||
                kind === 'sse' || kind === 'rep_str' ||
                (kind === 'grp3_32' && insns[k].modrm && (insns[k].modrm.reg === 6 || insns[k].modrm.reg === 7))) {
              pure = false;
              break;
            }
          }
          if (pure) this.leafCfgs.set(cfg.entryEip, cfg);
        }
      }
    }

    const batchMap = new Map();
    for (let i = 0; i < cfgs.length; i++) batchMap.set(cfgs[i].entryEip, i);

    const opts = { u8, compiled: this.compiled, batchMap, leafCfgs: this.leafCfgs };
    const batch = [];
    for (let i = 0; i < cfgs.length; i++) {
      const cfg = cfgs[i];
      try {
        const emitter = new WasmFuncEmitter(cfg, this.hleMap, opts);
        const body = emitter.buildBodyBytes();
        batch.push({ eip: cfg.entryEip, body, insns: cfg.totalCount });
      } catch (e) {
        this.failed.add(cfg.entryEip);
        core.x86_jit_blacklist(cfg.entryEip);
        batchMap.delete(cfg.entryEip);
      }
    }
    if (batch.length !== cfgs.length) {
      batchMap.clear();
      const validCfgs = cfgs.filter((c) => !this.failed.has(c.entryEip));
      validCfgs.forEach((c, idx) => batchMap.set(c.entryEip, idx));
      batch.length = 0;
      for (const cfg of validCfgs) {
        const emitter = new WasmFuncEmitter(cfg, this.hleMap, opts);
        batch.push({ eip: cfg.entryEip, body: emitter.buildBodyBytes(), insns: cfg.totalCount });
      }
    }
    return batch;
  }

  _installBatch(batch, instance) {
    const core = this.runtime.wasmCore;
    const table = core.__indirect_function_table;
    const baseSlot = table.grow(batch.length);
    for (let i = 0; i < batch.length; i++) {
      const slot = baseSlot + i;
      table.set(slot, instance.exports[`f${i}`]);
      core.x86_jit_register(batch[i].eip, slot);
      this.compiled.set(batch[i].eip, slot);
    }
    this.totalFunctions += batch.length;
    this.totalModules++;
  }
}
