// Direct3D 9 Shader Bytecode (vs_1_1/vs_2_0/vs_3_0 & ps_1_1..ps_2_0/ps_3_0) -> GLSL ES 3.00 Compiler

const SWIZ_CH = ['x', 'y', 'z', 'w'];

function getRegType(tok) {
  return ((tok >>> 28) & 0x7) | ((tok >>> 8) & 0x18);
}

function getWriteMaskStr(tok) {
  const m = (tok >>> 16) & 0xF;
  if (m === 0xF || m === 0) return '';
  let s = '.';
  if (m & 1) s += 'x';
  if (m & 2) s += 'y';
  if (m & 4) s += 'z';
  if (m & 8) s += 'w';
  return s;
}

function getWriteMaskLen(tok) {
  const m = (tok >>> 16) & 0xF;
  if (m === 0xF || m === 0) return 4;
  return ((m & 1) ? 1 : 0) + ((m & 2) ? 1 : 0) + ((m & 4) ? 1 : 0) + ((m & 8) ? 1 : 0);
}

function getSwizzleStr(tok) {
  const sw = (tok >>> 16) & 0xFF;
  if (sw === 0xE4) return ''; // .xyzw
  const x = SWIZ_CH[sw & 3];
  const y = SWIZ_CH[(sw >> 2) & 3];
  const z = SWIZ_CH[(sw >> 4) & 3];
  const w = SWIZ_CH[(sw >> 6) & 3];
  return `.${x}${y}${z}${w}`;
}

function f32FromU32(u) {
  const buf = new ArrayBuffer(4);
  new Uint32Array(buf)[0] = u >>> 0;
  const f = new Float32Array(buf)[0];
  if (!Number.isFinite(f)) return '0.0';
  const s = f.toPrecision(7);
  return (s.includes('.') || s.includes('e') || s.includes('E')) ? s : s + '.0';
}

// D3D9 DCL usage -> canonical attribute location (matching our WebGL2 vertex layout)
// 0=POS0, 1=NORMAL0, 2=COLOR0, 3=COLOR1, 4..9=TEXCOORD0..5, 10=POS1, 11=NORMAL1, 12=BLENDWEIGHT, 13=BLENDINDICES, 14=TANGENT, 15=BINORMAL
export function usageToAttrLoc(usage, usageIndex) {
  switch (usage) {
    case 0: return usageIndex === 0 ? 0 : 10; // POSITION0 / POSITION1
    case 9: return 0; // POSITIONT (pre-transformed RHW position)
    case 1: return 12; // BLENDWEIGHT
    case 2: return 13; // BLENDINDICES
    case 3: return usageIndex === 0 ? 1 : 11; // NORMAL0 / NORMAL1
    case 5: return 4 + Math.min(5, usageIndex); // TEXCOORD0..5
    case 6: return 14; // TANGENT
    case 7: return 15; // BINORMAL
    case 10: return usageIndex === 0 ? 2 : 3; // COLOR0 / COLOR1
    default: return 4 + Math.min(5, usageIndex);
  }
}

export function compileDx9ShaderToGlsl(tokens, shadowSamplerMask = 0) {
  if (!tokens || tokens.length < 2) return null;
  const ver = tokens[0] >>> 0;
  const isPS = (ver >>> 16) === 0xFFFF;
  const isVS = (ver >>> 16) === 0xFFFE;
  if (!isPS && !isVS) return null;
  const major = (ver >>> 8) & 0xFF;
  const minor = ver & 0xFF;

  const usedTemps = new Set();
  const usedInputs = new Map(); // regNum -> { loc, usage, usageIndex }
  const usedSamplers = new Map(); // s# -> '2D' | 'CUBE'
  const usedTexCoords = new Set();
  const usedColors = new Set();
  const vsOutMap = new Map(); // SM3.0 VS o# -> GLSL varying name ('oPos', 'v_color0', 'v_tex0', ...)
  const psInMap = new Map();  // SM3.0 PS v# -> GLSL varying name ('v_color0', 'v_tex0', ...)
  const defs = []; // { reg, vals: [f,f,f,f] }
  const defis = []; // { reg, vals: [i0,i1,i2,i3] }
  const defbs = []; // { reg, val: 0|1 }
  let usesAddr = false;
  let usesLoopReg = false;
  let usesDepthOut = false;
  let usesPtsOut = false;
  let usesVpos = false;
  let maxConst = 0;

  const lines = [];
  let idx = 1;

  function srcRegName(tok, relTok) {
    const rt = getRegType(tok);
    const rn = tok & 0x7FF;
    let base = 'vec4(0.0)';
    if (rt === 0) { usedTemps.add(rn); base = `r${rn}`; }
    else if (rt === 1) {
      if (isVS) {
        if (!usedInputs.has(rn)) usedInputs.set(rn, { loc: rn < 16 ? rn : 0, usage: 0, usageIndex: 0 });
        base = `v_in_${rn}`;
      } else if (major >= 3) {
        base = psInMap.get(rn) || (rn < 2 ? `v_color${rn}` : `v_tex${Math.min(9, rn)}`);
      } else {
        usedColors.add(rn);
        base = `v_color${Math.min(1, rn)}`;
      }
    } else if (rt === 2) {
      const prefix = isVS ? 'u_vc' : 'u_pc';
      const maxC = isVS ? 255 : 223;
      if (relTok !== null) {
        const relRt = getRegType(relTok);
        if (relRt === 15) {
          usesLoopReg = true;
          base = `${prefix}[clamp(${rn} + aL, 0, ${maxC})]`;
        } else {
          usesAddr = true;
          const sw = SWIZ_CH[(relTok >>> 16) & 3];
          base = `${prefix}[clamp(${rn} + int(a0.${sw}), 0, ${maxC})]`;
        }
        maxConst = Math.max(maxConst, maxC + 1);
      } else {
        const clamped = Math.min(rn, maxC);
        maxConst = Math.max(maxConst, clamped + 1);
        base = `${prefix}[${clamped}]`;
      }
    } else if (rt === 3) {
      if (isVS) { usesAddr = true; base = 'a0'; }
      else { usedTexCoords.add(rn); base = major < 2 ? `t_out_${rn}` : `v_tex${Math.min(9, rn)}`; }
    } else if (rt === 15) {
      usesLoopReg = true;
      base = 'vec4(float(aL))';
    } else if (rt === 10) {
      if (!usedSamplers.has(rn)) usedSamplers.set(rn, '2D');
      base = `u_samp${rn}`;
    } else if (rt === 17) {
      if (rn === 0) {
        usesVpos = true;
        base = 'vec4(floor(gl_FragCoord.x), floor(u_rtParams.z > 0.5 ? gl_FragCoord.y : (u_rtParams.y - gl_FragCoord.y)), gl_FragCoord.z, 1.0 / gl_FragCoord.w)';
      } else {
        base = 'vec4(gl_FrontFacing ? 1.0 : -1.0)';
      }
    }

    const sw = getSwizzleStr(tok);
    let expr = base + sw;
    const mod = (tok >>> 24) & 0xF;
    switch (mod) {
      case 1: expr = `(-(${expr}))`; break;
      case 2: expr = `((${expr}) - 0.5)`; break;
      case 3: expr = `(-((${expr}) - 0.5))`; break;
      case 4: expr = `((${expr}) * 2.0 - 1.0)`; break;
      case 5: expr = `(-((${expr}) * 2.0 - 1.0))`; break;
      case 6: expr = `(1.0 - (${expr}))`; break;
      case 7: expr = `((${expr}) * 2.0)`; break;
      case 8: expr = `((${expr}) / (((${base}).z == 0.0) ? 1e-6 : (${base}).z))`; break;
      case 9: expr = `((${expr}) / (((${base}).w == 0.0) ? 1e-6 : (${base}).w))`; break;
      case 11: expr = `abs(${expr})`; break;
      case 12: expr = `(-abs(${expr}))`; break;
    }
    return expr;
  }

  function dstRegName(tok) {
    const rt = getRegType(tok);
    const rn = tok & 0x7FF;
    if (rt === 0) { usedTemps.add(rn); return `r${rn}`; }
    if (rt === 3) {
      if (isVS) { usesAddr = true; return 'a0'; }
      usedTexCoords.add(rn); return `t_out_${rn}`;
    }
    if (rt === 4) {
      if (rn === 0) return 'oPos';
      if (rn === 1) return 'oFog';
      usesPtsOut = true;
      return 'oPts';
    }
    if (rt === 5) { usedColors.add(rn); return `v_color${Math.min(1, rn)}`; }
    if (rt === 6) {
      if (isVS && major >= 3) {
        return vsOutMap.get(rn) || (rn === 0 ? 'oPos' : `v_tex${Math.min(9, rn)}`);
      }
      usedTexCoords.add(rn);
      return `v_tex${Math.min(9, rn)}`;
    }
    if (rt === 8) return rn === 0 ? 'oC0' : `oC${rn}`;
    if (rt === 9) { usesDepthOut = true; return 'oDepth'; }
    usedTemps.add(rn);
    return `r${rn}`;
  }

  function assignDst(dstTok, rhsExpr) {
    const dst = dstRegName(dstTok);
    const mask = getWriteMaskStr(dstTok);
    const len = getWriteMaskLen(dstTok);
    const sat = (dstTok & 0x00100000) !== 0;
    const shift = (dstTok >>> 24) & 0xF;
    let val = rhsExpr;
    if (shift === 1) val = `((${val}) * 2.0)`;
    else if (shift === 2) val = `((${val}) * 4.0)`;
    else if (shift === 3) val = `((${val}) * 8.0)`;
    else if (shift === 15) val = `((${val}) * 0.5)`;
    else if (shift === 14) val = `((${val}) * 0.25)`;
    else if (shift === 13) val = `((${val}) * 0.125)`;
    if (sat) val = `clamp(${val}, 0.0, 1.0)`;
    if (dst === 'oFog') {
      lines.push(`  v_fog = (${val}).x;`);
      return;
    }
    if (dst === 'oPts' || dst === 'oDepth') {
      if (dst === 'oPts') usesPtsOut = true;
      lines.push(`  ${dst} = (${val}).x;`);
      return;
    }
    if (mask === '') {
      lines.push(`  ${dst} = ${val};`);
    } else if (len === 1) {
      lines.push(`  ${dst}${mask} = (${val})${mask};`);
    } else {
      lines.push(`  ${dst}${mask} = (${val})${mask};`);
    }
  }

  function readSrcParam(endIdx) {
    if (idx >= endIdx) return 'vec4(0.0)';
    const tok = tokens[idx++] >>> 0;
    let relTok = null;
    if ((tok & 0x00002000) && major >= 2 && idx < endIdx) {
      relTok = tokens[idx++] >>> 0;
    }
    return srcRegName(tok, relTok);
  }

  // Fallback instruction parameter count for SM1.x where length bits are 0
  function sm1ParamCount(op) {
    switch (op) {
      case 0: return 0; // NOP
      case 31: return 2; // DCL
      case 81: return 5; // DEF
      case 1: case 6: case 7: case 14: case 15: case 16: case 19: case 35: case 36: case 46: case 78: case 79: return 2;
      case 2: case 3: case 5: case 8: case 9: case 10: case 11: case 12: case 13: case 17: case 20: case 21: case 22: case 23: case 24: case 32: case 33: return 3;
      case 4: case 18: case 80: case 88: case 90: return 4;
      case 65: return 1; // TEXKILL
      case 66: return major >= 2 ? 3 : (minor >= 4 ? 2 : 1); // TEXLD / TEX
      default: return 0;
    }
  }

  while (idx < tokens.length) {
    const inst = tokens[idx++] >>> 0;
    if (inst === 0x0000FFFF) break;
    const op = inst & 0xFFFF;
    if (op === 0xFFFE) {
      // Comment block
      const skip = (inst >>> 16) & 0x7FFF;
      idx += skip;
      continue;
    }

    let paramCount = (inst >>> 24) & 0xF;
    if (major < 2 && paramCount === 0) paramCount = sm1ParamCount(op);
    const nextIdx = Math.min(tokens.length, idx + paramCount);

    if (op === 0) { idx = nextIdx; continue; }

    if (op === 31) { // DCL
      const usageTok = tokens[idx++] >>> 0;
      const dstTok = tokens[idx++] >>> 0;
      const rt = getRegType(dstTok);
      const rn = dstTok & 0x7FF;
      const usage = usageTok & 0x1F;
      const usageIdx = (usageTok >>> 16) & 0xF;
      if (rt === 10) {
        const texType = (usageTok >>> 27) & 0xF;
        usedSamplers.set(rn, texType === 3 ? 'CUBE' : '2D');
      } else if (isVS && rt === 1) {
        usedInputs.set(rn, { loc: usageToAttrLoc(usage, usageIdx), usage, usageIndex: usageIdx });
      } else if (isVS && major >= 3 && rt === 6) {
        // SM3.0 VS output declarations: dcl_position o#, dcl_texcoordN o#, dcl_colorN o#
        if (usage === 0) vsOutMap.set(rn, 'oPos');
        else if (usage === 10) { const ci = Math.min(1, usageIdx); usedColors.add(ci); vsOutMap.set(rn, `v_color${ci}`); }
        else if (usage === 5) { const ti = Math.min(9, usageIdx); usedTexCoords.add(ti); vsOutMap.set(rn, `v_tex${ti}`); }
        else if (usage === 11) vsOutMap.set(rn, 'oFog');
        else if (usage === 4) vsOutMap.set(rn, 'oPts');
        else { const ti = Math.min(9, rn); usedTexCoords.add(ti); vsOutMap.set(rn, `v_tex${ti}`); }
      } else if (isPS && major >= 3 && rt === 1) {
        // SM3.0 PS input declarations: dcl_texcoordN v#, dcl_colorN v#
        if (usage === 10) { const ci = Math.min(1, usageIdx); usedColors.add(ci); psInMap.set(rn, `v_color${ci}`); }
        else if (usage === 5) { const ti = Math.min(9, usageIdx); usedTexCoords.add(ti); psInMap.set(rn, `v_tex${ti}`); }
        else if (usage === 11) psInMap.set(rn, 'vec4(v_fog)');
        else { const ti = Math.min(9, rn); usedTexCoords.add(ti); psInMap.set(rn, `v_tex${ti}`); }
      } else if (isPS && rt === 3) {
        usedTexCoords.add(rn);
      } else if (isPS && rt === 1) {
        usedColors.add(rn);
      }
      idx = nextIdx;
      continue;
    }

    if (op === 81) { // DEF c#, f0, f1, f2, f3
      const dstTok = tokens[idx++] >>> 0;
      const rn = dstTok & 0x7FF;
      const f0 = f32FromU32(tokens[idx++]);
      const f1 = f32FromU32(tokens[idx++]);
      const f2 = f32FromU32(tokens[idx++]);
      const f3 = f32FromU32(tokens[idx++]);
      defs.push({ reg: rn, vals: [f0, f1, f2, f3] });
      idx = nextIdx;
      continue;
    }

    if (op === 65) { // TEXKILL
      const s0 = readSrcParam(nextIdx);
      lines.push(`  if (any(lessThan((${s0}).xyz, vec3(0.0)))) discard;`);
      idx = nextIdx;
      continue;
    }

    if (op === 27) { // LOOP aL, i#
      const aTok = idx < nextIdx ? (tokens[idx++] >>> 0) : 0;
      const iTok = idx < nextIdx ? (tokens[idx++] >>> 0) : 0;
      const inum = iTok & 0xF;
      const ipfx = isVS ? 'u_vic' : 'u_pic';
      usesLoopReg = true;
      lines.push(`  for (int _li_${idx} = 0; _li_${idx} < clamp(${ipfx}[${inum}].x, 0, 255); _li_${idx}++) {`);
      lines.push(`    aL = ${ipfx}[${inum}].y + _li_${idx} * ${ipfx}[${inum}].z;`);
      idx = nextIdx;
      continue;
    }
    if (op === 29) { lines.push('  }'); idx = nextIdx; continue; } // ENDLOOP
    if (op === 38) { // REP i#
      const iTok = idx < nextIdx ? (tokens[idx++] >>> 0) : 0;
      const inum = iTok & 0xF;
      const ipfx = isVS ? 'u_vic' : 'u_pic';
      lines.push(`  for (int _ri_${idx} = 0; _ri_${idx} < clamp(${ipfx}[${inum}].x, 0, 255); _ri_${idx}++) {`);
      idx = nextIdx;
      continue;
    }
    if (op === 39) { lines.push('  }'); idx = nextIdx; continue; } // ENDREP
    if (op === 40) { // IF b#
      const bTok = idx < nextIdx ? (tokens[idx++] >>> 0) : 0;
      const bn = bTok & 0xF;
      lines.push(`  if (${isVS ? 'u_vbc' : 'u_pbc'}[${bn}] != 0) {`);
      idx = nextIdx;
      continue;
    }
    if (op === 41) { // IFC
      const cmp = (inst >>> 16) & 7;
      const s0 = readSrcParam(nextIdx), s1 = readSrcParam(nextIdx);
      const ops = ['==', '>', '==', '>=', '<', '!=', '<=', '=='];
      lines.push(`  if ((${s0}).x ${ops[cmp] || '=='} (${s1}).x) {`);
      idx = nextIdx;
      continue;
    }
    if (op === 42) { lines.push('  } else {'); idx = nextIdx; continue; } // ELSE
    if (op === 43) { lines.push('  }'); idx = nextIdx; continue; } // ENDIF
    if (op === 44) { lines.push('  break;'); idx = nextIdx; continue; } // BREAK
    if (op === 45) { // BREAKC
      const cmp = (inst >>> 16) & 7;
      const s0 = readSrcParam(nextIdx), s1 = readSrcParam(nextIdx);
      const ops = ['==', '>', '==', '>=', '<', '!=', '<=', '=='];
      lines.push(`  if ((${s0}).x ${ops[cmp] || '=='} (${s1}).x) break;`);
      idx = nextIdx;
      continue;
    }
    if (op === 47) { // DEFB b#, bool
      const dstTok = tokens[idx++] >>> 0;
      const rn = dstTok & 0xF;
      const val = (tokens[idx++] >>> 0) ? 1 : 0;
      defbs.push({ reg: rn, val });
      idx = nextIdx;
      continue;
    }
    if (op === 48) { // DEFI i#, i0, i1, i2, i3
      const dstTok = tokens[idx++] >>> 0;
      const rn = dstTok & 0x7FF;
      const i0 = (tokens[idx++] | 0);
      const i1 = (tokens[idx++] | 0);
      const i2 = (tokens[idx++] | 0);
      const i3 = (tokens[idx++] | 0);
      defis.push({ reg: rn, vals: [i0, i1, i2, i3] });
      idx = nextIdx;
      continue;
    }

    const dstTok = idx < nextIdx ? (tokens[idx++] >>> 0) : 0;

    switch (op) {
      case 1: { const s0 = readSrcParam(nextIdx); assignDst(dstTok, s0); break; } // MOV
      case 46: { const s0 = readSrcParam(nextIdx); assignDst(dstTok, `floor((${s0}) + 0.5)`); break; } // MOVA
      case 2: { const s0 = readSrcParam(nextIdx), s1 = readSrcParam(nextIdx); assignDst(dstTok, `(${s0}) + (${s1})`); break; } // ADD
      case 3: { const s0 = readSrcParam(nextIdx), s1 = readSrcParam(nextIdx); assignDst(dstTok, `(${s0}) - (${s1})`); break; } // SUB
      case 4: { const s0 = readSrcParam(nextIdx), s1 = readSrcParam(nextIdx), s2 = readSrcParam(nextIdx); assignDst(dstTok, `(${s0}) * (${s1}) + (${s2})`); break; } // MAD
      case 5: { const s0 = readSrcParam(nextIdx), s1 = readSrcParam(nextIdx); assignDst(dstTok, `(${s0}) * (${s1})`); break; } // MUL
      case 6: { const s0 = readSrcParam(nextIdx); assignDst(dstTok, `vec4(1.0 / ((${s0}).x == 0.0 ? 1e-6 : (${s0}).x))`); break; } // RCP
      case 7: { const s0 = readSrcParam(nextIdx); assignDst(dstTok, `vec4(inversesqrt(max(abs((${s0}).x), 1e-6)))`); break; } // RSQ
      case 8: { const s0 = readSrcParam(nextIdx), s1 = readSrcParam(nextIdx); assignDst(dstTok, `vec4(dot((${s0}).xyz, (${s1}).xyz))`); break; } // DP3
      case 9: { const s0 = readSrcParam(nextIdx), s1 = readSrcParam(nextIdx); assignDst(dstTok, `vec4(dot(${s0}, ${s1}))`); break; } // DP4
      case 90: { const s0 = readSrcParam(nextIdx), s1 = readSrcParam(nextIdx), s2 = readSrcParam(nextIdx); assignDst(dstTok, `vec4(dot((${s0}).xy, (${s1}).xy) + (${s2}).x)`); break; } // DP2ADD
      case 10: { const s0 = readSrcParam(nextIdx), s1 = readSrcParam(nextIdx); assignDst(dstTok, `min(${s0}, ${s1})`); break; } // MIN
      case 11: { const s0 = readSrcParam(nextIdx), s1 = readSrcParam(nextIdx); assignDst(dstTok, `max(${s0}, ${s1})`); break; } // MAX
      case 12: { const s0 = readSrcParam(nextIdx), s1 = readSrcParam(nextIdx); assignDst(dstTok, `vec4(lessThan(${s0}, ${s1}))`); break; } // SLT
      case 13: { const s0 = readSrcParam(nextIdx), s1 = readSrcParam(nextIdx); assignDst(dstTok, `vec4(greaterThanEqual(${s0}, ${s1}))`); break; } // SGE
      case 14: case 78: { const s0 = readSrcParam(nextIdx); assignDst(dstTok, `vec4(exp2((${s0}).x))`); break; } // EXP/EXPP
      case 15: case 79: { const s0 = readSrcParam(nextIdx); assignDst(dstTok, `vec4(log2(max(abs((${s0}).x), 1e-6)))`); break; } // LOG/LOGP
      case 32: { const s0 = readSrcParam(nextIdx), s1 = readSrcParam(nextIdx); assignDst(dstTok, `vec4(pow(max(abs((${s0}).x), 1e-6), (${s1}).x))`); break; } // POW
      case 17: { // DST: (1, s0.y * s1.y, s0.z, s1.w)
        const s0 = readSrcParam(nextIdx), s1 = readSrcParam(nextIdx);
        assignDst(dstTok, `vec4(1.0, (${s0}).y * (${s1}).y, (${s0}).z, (${s1}).w)`);
        break;
      }
      case 18: { const s0 = readSrcParam(nextIdx), s1 = readSrcParam(nextIdx), s2 = readSrcParam(nextIdx); assignDst(dstTok, `mix(${s2}, ${s1}, ${s0})`); break; } // LRP
      case 19: { const s0 = readSrcParam(nextIdx); assignDst(dstTok, `fract(${s0})`); break; } // FRC
      case 35: { const s0 = readSrcParam(nextIdx); assignDst(dstTok, `abs(${s0})`); break; } // ABS
      case 36: { const s0 = readSrcParam(nextIdx); assignDst(dstTok, `((${s0}) * inversesqrt(max(dot((${s0}).xyz, (${s0}).xyz), 1e-12)))`); break; } // NRM (NaN-safe!)
      case 33: { const s0 = readSrcParam(nextIdx), s1 = readSrcParam(nextIdx); assignDst(dstTok, `vec4(cross((${s0}).xyz, (${s1}).xyz), 0.0)`); break; } // CRS
      case 37: { const s0 = readSrcParam(nextIdx); assignDst(dstTok, `vec4(cos((${s0}).x), sin((${s0}).x), 0.0, 1.0)`); break; } // SINCOS
      case 16: { // LIT
        const s0 = readSrcParam(nextIdx);
        assignDst(dstTok, `vec4(1.0, max((${s0}).x, 0.0), ((${s0}).x > 0.0 && (${s0}).y > 0.0) ? pow((${s0}).y, clamp((${s0}).w, -128.0, 128.0)) : 0.0, 1.0)`);
        break;
      }
      case 80: { // CND (s0 > 0.5 ? s1 : s2)
        const s0 = readSrcParam(nextIdx), s1 = readSrcParam(nextIdx), s2 = readSrcParam(nextIdx);
        assignDst(dstTok, `mix(${s2}, ${s1}, vec4(greaterThan(${s0}, vec4(0.5))))`);
        break;
      }
      case 88: { // CMP (s0 >= 0 ? s1 : s2)
        const s0 = readSrcParam(nextIdx), s1 = readSrcParam(nextIdx), s2 = readSrcParam(nextIdx);
        assignDst(dstTok, `mix(${s2}, ${s1}, vec4(greaterThanEqual(${s0}, vec4(0.0))))`);
        break;
      }
      case 20: case 21: case 22: case 23: case 24: { // M4x4, M4x3, M3x4, M3x3, M3x2
        const s0 = readSrcParam(nextIdx);
        const s1Tok = tokens[idx++] >>> 0;
        const rn = s1Tok & 0x7FF;
        const prefix = isVS ? 'u_vc' : 'u_pc';
        const rows = (op === 20 || op === 22) ? 4 : (op === 24 ? 2 : 3);
        const isDp3 = (op === 22 || op === 23 || op === 24);
        maxConst = Math.max(maxConst, rn + rows);
        const comps = [];
        for (let r = 0; r < 4; r++) {
          if (r < rows) comps.push(isDp3 ? `dot((${s0}).xyz, ${prefix}[${rn + r}].xyz)` : `dot(${s0}, ${prefix}[${rn + r}])`);
          else comps.push('0.0');
        }
        assignDst(dstTok, `vec4(${comps.join(', ')})`);
        break;
      }
      case 66: { // TEXLD / TEX
        if (major >= 2) {
          const coord = readSrcParam(nextIdx);
          const sampTok = tokens[idx++] >>> 0;
          const sn = sampTok & 0x7FF;
          if (!usedSamplers.has(sn)) usedSamplers.set(sn, '2D');
          const kind = usedSamplers.get(sn);
          const proj = (inst & 0x00010000) !== 0;
          const bias = (inst & 0x00020000) !== 0;
          const isShadow = (shadowSamplerMask & (1 << sn)) !== 0;
          if (kind === 'CUBE') {
            assignDst(dstTok, bias ? `texture(u_samp${sn}, (${coord}).xyz, (${coord}).w)` : `texture(u_samp${sn}, (${coord}).xyz)`);
          } else if (isShadow) {
            assignDst(dstTok, proj ? `vec4(textureProj(u_samp${sn}, (${coord}).xyzw))` : `vec4(texture(u_samp${sn}, (${coord}).xyz))`);
          } else if (proj) {
            assignDst(dstTok, `textureProj(u_samp${sn}, (${coord}).xyw)`);
          } else if (bias) {
            assignDst(dstTok, `texture(u_samp${sn}, (${coord}).xy, (${coord}).w)`);
          } else {
            assignDst(dstTok, `texture(u_samp${sn}, (${coord}).xy)`);
          }
        } else {
          // ps_1_x: tex t#
          const rn = dstTok & 0x7FF;
          usedTexCoords.add(rn);
          if (!usedSamplers.has(rn)) usedSamplers.set(rn, '2D');
          const kind = usedSamplers.get(rn);
          lines.push(`  t_out_${rn} = texture(u_samp${rn}, v_tex${rn}.${kind === 'CUBE' ? 'xyz' : 'xy'});`);
        }
        break;
      }
      case 91: { const s0 = readSrcParam(nextIdx); assignDst(dstTok, `dFdx(${s0})`); break; } // DSX (0x5B)
      case 92: { const s0 = readSrcParam(nextIdx); assignDst(dstTok, `dFdy(${s0})`); break; } // DSY (0x5C)
      case 93: { // TEXLDD (0x5D): dst, coord, sampler, ddx, ddy
        const coord = readSrcParam(nextIdx);
        const sampTok = tokens[idx++] >>> 0;
        const ddx = readSrcParam(nextIdx);
        const ddy = readSrcParam(nextIdx);
        const sn = sampTok & 0x7FF;
        if (!usedSamplers.has(sn)) usedSamplers.set(sn, '2D');
        const kind = usedSamplers.get(sn);
        assignDst(dstTok, kind === 'CUBE'
          ? `textureGrad(u_samp${sn}, (${coord}).xyz, (${ddx}).xyz, (${ddy}).xyz)`
          : `textureGrad(u_samp${sn}, (${coord}).xy, (${ddx}).xy, (${ddy}).xy)`);
        break;
      }
      case 95: { // TEXLDL (0x5F)
        const coord = readSrcParam(nextIdx);
        const sampTok = tokens[idx++] >>> 0;
        const sn = sampTok & 0x7FF;
        if (!usedSamplers.has(sn)) usedSamplers.set(sn, '2D');
        const kind = usedSamplers.get(sn);
        assignDst(dstTok, kind === 'CUBE' ? `textureLod(u_samp${sn}, (${coord}).xyz, (${coord}).w)` : `textureLod(u_samp${sn}, (${coord}).xy, (${coord}).w)`);
        break;
      }
      default:
        lines.push(`  // unimpl dx9 op ${op}`);
        break;
    }

    idx = nextIdx;
  }

  // Apply local DEF / DEFI constant replacements BEFORE sizing uniform arrays
  const constPrefix = isVS ? 'u_vc' : 'u_pc';
  const intPrefix = isVS ? 'u_vic' : 'u_pic';
  if (defs.length > 0) {
    const defMap = new Map(defs.map((d) => [d.reg, `vec4(${d.vals.join(', ')})`]));
    const reConst = new RegExp(`${constPrefix}\\[(\\d+)\\]`, 'g');
    for (let i = 0; i < lines.length; i++) {
      lines[i] = lines[i].replace(reConst, (m, num) => defMap.get(Number(num)) || m);
    }
  }
  if (defis.length > 0) {
    const defiMap = new Map(defis.map((d) => [d.reg, `ivec4(${d.vals.join(', ')})`]));
    const reInt = new RegExp(`${intPrefix}\\[(\\d+)\\]`, 'g');
    for (let i = 0; i < lines.length; i++) {
      lines[i] = lines[i].replace(reInt, (m, num) => defiMap.get(Number(num)) || m);
    }
  }

  if (defbs.length > 0) {
    const boolPrefix = isVS ? 'u_vbc' : 'u_pbc';
    const defbMap = new Map(defbs.map((d) => [d.reg, String(d.val)]));
    const reBool = new RegExp(`${boolPrefix}\\[(\\d+)\\]`, 'g');
    for (let i = 0; i < lines.length; i++) {
      lines[i] = lines[i].replace(reBool, (m, num) => defbMap.get(Number(num)) ?? m);
    }
  }

  // Compute exact minimum constant register array size needed by this shader!
  const maxAllowed = isVS ? 256 : 224;
  let constCount = 0;
  let usesRelConst = false;
  const relMarker = `${constPrefix}[clamp(`;
  const reUsedConst = new RegExp(`${constPrefix}\\[(\\d+)\\]`, 'g');
  for (let i = 0; i < lines.length; i++) {
    const l = lines[i];
    if (l.includes(relMarker)) {
      usesRelConst = true;
      constCount = maxAllowed;
      break;
    }
    let m;
    reUsedConst.lastIndex = 0;
    while ((m = reUsedConst.exec(l)) !== null) {
      const idxN = Number(m[1]) + 1;
      if (idxN > constCount) constCount = idxN;
    }
  }
  if (constCount > maxAllowed) constCount = maxAllowed;

  // Assemble final GLSL ES 3.00 source
  const out = ['#version 300 es', 'precision highp float;', 'precision highp int;'];

  if (isVS) {
    if (constCount > 0) out.push(`uniform vec4 u_vc[${constCount}];`);
    out.push(`uniform int u_vbc[16];`);
    out.push(`uniform ivec4 u_vic[16];`);
    out.push(`uniform float u_flipY;`);
    for (const [sn, kind] of usedSamplers.entries()) {
      out.push(`uniform ${kind === 'CUBE' ? 'samplerCube' : 'sampler2D'} u_samp${sn};`);
    }
    const usedLocs = new Set();
    for (const [rn, info] of usedInputs.entries()) {
      let loc = info.loc;
      if (usedLocs.has(loc)) {
        for (let alt = 0; alt < 16; alt++) {
          if (!usedLocs.has(alt)) { loc = alt; break; }
        }
      }
      usedLocs.add(loc);
      out.push(`layout(location = ${loc}) in vec4 v_in_${rn};`);
    }
    for (let i = 0; i < 2; i++) out.push(`out vec4 v_color${i};`);
    for (let i = 0; i < 10; i++) out.push(`out vec4 v_tex${i};`);
    out.push(`out float v_fog;`);
    out.push('void main() {');
    out.push('  vec4 oPos = vec4(0.0, 0.0, 0.0, 1.0);');
    out.push('  v_fog = 1.0; float oPts = 1.0;');
    for (let i = 0; i < 2; i++) out.push(`  v_color${i} = vec4(1.0);`);
    for (let i = 0; i < 10; i++) out.push(`  v_tex${i} = vec4(0.0);`);
    if (usesAddr) out.push('  vec4 a0 = vec4(0.0);');
    if (usesLoopReg) out.push('  int aL = 0;');
    for (const r of usedTemps) out.push(`  vec4 r${r} = vec4(0.0);`);
    out.push(...lines);
    // D3D9 [0, w] clip Z -> WebGL2 [-w, w] clip Z, and Y-flip for offscreen RTTs (u_flipY = -1.0)
    out.push('  oPos.z = oPos.z * 2.0 - oPos.w;');
    out.push('  oPos.y *= u_flipY;');
    out.push('  gl_Position = oPos;');
    if (usesPtsOut) out.push('  gl_PointSize = oPts;');
    out.push('}');
  } else {
    if (constCount > 0) out.push(`uniform vec4 u_pc[${constCount}];`);
    out.push(`uniform int u_pbc[16];`);
    out.push(`uniform ivec4 u_pic[16];`);
    if (major < 3) out.push(`uniform vec4 u_fogColor;`);
    if (usesVpos) out.push(`uniform vec4 u_rtParams;`);
    for (const [sn, kind] of usedSamplers.entries()) {
      const isShadow = (shadowSamplerMask & (1 << sn)) !== 0;
      const declType = kind === 'CUBE' ? 'samplerCube' : (isShadow ? 'sampler2DShadow' : 'sampler2D');
      out.push(`uniform ${declType} u_samp${sn};`);
    }
    for (let i = 0; i < 2; i++) out.push(`in vec4 v_color${i};`);
    for (let i = 0; i < 10; i++) out.push(`in vec4 v_tex${i};`);
    out.push(`in float v_fog;`);
    out.push('out vec4 fragColor;');
    out.push('void main() {');
    out.push('  vec4 oC0 = vec4(1.0);');
    if (usesDepthOut) out.push('  float oDepth = gl_FragCoord.z;');
    if (usesAddr) out.push('  vec4 a0 = vec4(0.0);');
    if (usesLoopReg) out.push('  int aL = 0;');
    for (const r of usedTemps) out.push(`  vec4 r${r} = vec4(0.0);`);
    if (major < 2) {
      for (const t of usedTexCoords) out.push(`  vec4 t_out_${t} = v_tex${t};`);
    }
    out.push(...lines);
    if (major < 2 && usedTemps.has(0)) {
      out.push('  fragColor = r0;');
    } else {
      out.push('  fragColor = oC0;');
    }
    if (major < 3) {
      out.push('  if (u_fogColor.a > 0.5) fragColor.rgb = mix(u_fogColor.rgb, fragColor.rgb, clamp(v_fog, 0.0, 1.0));');
    }
    if (usesDepthOut) out.push('  gl_FragDepth = oDepth;');
    out.push('}');
  }

  return {
    type: isVS ? 'vs' : 'ps',
    version: `${isVS ? 'vs' : 'ps'}_${major}_${minor}`,
    glsl: out.join('\n'),
    constCount,
    usesRelConst,
    samplers: Array.from(usedSamplers.entries()),
    inputs: Array.from(usedInputs.entries()),
  };
}
