import { decodeSurfaceToRGBA, decodeSignedBumpToSNorm, decodeG16R16ToFloat32 } from './dxt.js';
import { compileDx9ShaderToGlsl, usageToAttrLoc } from './dx9_shader.js';

const _f32ScratchBuf = new ArrayBuffer(4);
const _u32Scratch = new Uint32Array(_f32ScratchBuf);
const _f32Scratch = new Float32Array(_f32ScratchBuf);
function u32ToF32(u) {
  _u32Scratch[0] = u >>> 0;
  return _f32Scratch[0];
}

function isDepthFormat(fmt) {
  return fmt === 70 || fmt === 71 || fmt === 73 || fmt === 75 || fmt === 77 || fmt === 79 || fmt === 80;
}

function d3dBlendOpToGL(gl, op) {
  switch (op) {
    case 2: return gl.FUNC_SUBTRACT;
    case 3: return gl.FUNC_REVERSE_SUBTRACT;
    case 4: return gl.MIN;
    case 5: return gl.MAX;
    default: return gl.FUNC_ADD;
  }
}

function d3dStencilOpToGL(gl, op) {
  switch (op) {
    case 1: return gl.KEEP;
    case 2: return gl.ZERO;
    case 3: return gl.REPLACE;
    case 4: return gl.INCR;
    case 5: return gl.DECR;
    case 6: return gl.INVERT;
    case 7: return gl.INCR_WRAP;
    case 8: return gl.DECR_WRAP;
    default: return gl.KEEP;
  }
}

function alphaDiscardGlsl(alphaMode) {
  switch (alphaMode) {
    case 1: return 'discard;'; // NEVER
    case 2: return 'if (!(fragColor.a < u_alphaRef)) discard;'; // LESS
    case 3: return 'if (abs(fragColor.a - u_alphaRef) > 0.004) discard;'; // EQUAL
    case 4: return 'if (!(fragColor.a <= u_alphaRef)) discard;'; // LESSEQUAL
    case 5: return 'if (!(fragColor.a > u_alphaRef)) discard;'; // GREATER
    case 6: return 'if (abs(fragColor.a - u_alphaRef) <= 0.004) discard;'; // NOTEQUAL
    case 7: return 'if (!(fragColor.a >= u_alphaRef)) discard;'; // GREATEREQUAL
    default: return ''; // ALWAYS / disabled
  }
}

function d3dBlendToGL(gl, b) {
  switch (b) {
    case 1: return gl.ZERO;
    case 2: return gl.ONE;
    case 3: return gl.SRC_COLOR;
    case 4: return gl.ONE_MINUS_SRC_COLOR;
    case 5: return gl.SRC_ALPHA;
    case 6: return gl.ONE_MINUS_SRC_ALPHA;
    case 7: return gl.DST_ALPHA;
    case 8: return gl.ONE_MINUS_DST_ALPHA;
    case 9: return gl.DST_COLOR;
    case 10: return gl.ONE_MINUS_DST_COLOR;
    case 11: return gl.SRC_ALPHA_SATURATE;
    case 14: return gl.CONSTANT_COLOR;
    case 15: return gl.ONE_MINUS_CONSTANT_COLOR;
    default: return gl.ONE;
  }
}

function d3dCmpToGL(gl, f) {
  switch (f) {
    case 1: return gl.NEVER;
    case 2: return gl.LESS;
    case 3: return gl.EQUAL;
    case 4: return gl.LEQUAL;
    case 5: return gl.GREATER;
    case 6: return gl.NOTEQUAL;
    case 7: return gl.GEQUAL;
    case 8: return gl.ALWAYS;
    default: return gl.LEQUAL;
  }
}

function d3dAddressToGL(gl, a) {
  switch (a) {
    case 1: return gl.REPEAT;
    case 2: return gl.MIRRORED_REPEAT;
    case 3: return gl.CLAMP_TO_EDGE;
    case 4: return gl.CLAMP_TO_EDGE;
    default: return gl.REPEAT;
  }
}

function d3dPrimToGL(gl, primType, primCount) {
  switch (primType) {
    case 1: return { mode: gl.POINTS, count: primCount };
    case 2: return { mode: gl.LINES, count: primCount * 2 };
    case 3: return { mode: gl.LINE_STRIP, count: primCount + 1 };
    case 4: return { mode: gl.TRIANGLES, count: primCount * 3 };
    case 5: return { mode: gl.TRIANGLE_STRIP, count: primCount + 2 };
    case 6: return { mode: gl.TRIANGLE_FAN, count: primCount + 2 };
    default: return { mode: gl.TRIANGLES, count: primCount * 3 };
  }
}

function mulMat4(a, b) {
  const o = new Float32Array(16);
  for (let r = 0; r < 4; r++) {
    for (let c = 0; c < 4; c++) {
      o[r * 4 + c] =
        a[r * 4 + 0] * b[0 * 4 + c] +
        a[r * 4 + 1] * b[1 * 4 + c] +
        a[r * 4 + 2] * b[2 * 4 + c] +
        a[r * 4 + 3] * b[3 * 4 + c];
    }
  }
  return o;
}

const IDENTITY_MAT4 = new Float32Array([1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1]);

function parseFvfElements(fvf) {
  const elems = [];
  let off = 0;
  const posMask = fvf & 0x000E;
  if (posMask === 0x0004) { // XYZRHW
    elems.push({ stream: 0, offset: off, type: 3, usage: 0, usageIndex: 0, isRhw: true });
    off += 16;
  } else if (posMask === 0x0002) { // XYZ
    elems.push({ stream: 0, offset: off, type: 2, usage: 0, usageIndex: 0 });
    off += 12;
  } else if (posMask >= 0x0006) { // XYZB1..5
    const nWeights = ((posMask - 0x0006) >> 1) + 1;
    elems.push({ stream: 0, offset: off, type: 2, usage: 0, usageIndex: 0 });
    off += 12 + nWeights * 4;
  }
  if (fvf & 0x0010) { elems.push({ stream: 0, offset: off, type: 2, usage: 3, usageIndex: 0 }); off += 12; } // NORMAL
  if (fvf & 0x0020) { off += 4; } // PSIZE
  if (fvf & 0x0040) { elems.push({ stream: 0, offset: off, type: 4, usage: 10, usageIndex: 0 }); off += 4; } // DIFFUSE (D3DCOLOR)
  if (fvf & 0x0080) { elems.push({ stream: 0, offset: off, type: 4, usage: 10, usageIndex: 1 }); off += 4; } // SPECULAR
  const texCount = (fvf >> 8) & 0xF;
  for (let i = 0; i < texCount; i++) {
    const fmtBits = (fvf >> (16 + i * 2)) & 3;
    const nFloat = fmtBits === 0 ? 2 : (fmtBits === 1 ? 3 : (fmtBits === 2 ? 4 : 1));
    elems.push({ stream: 0, offset: off, type: nFloat - 1, usage: 5, usageIndex: i });
    off += nFloat * 4;
  }
  return { elements: elems, stride: off };
}

export class WebGL2D3D9Renderer {
  constructor(canvas, runtime) {
    this.canvas = canvas;
    this.runtime = runtime;
    const gl = canvas.getContext('webgl2', {
      alpha: false,
      depth: true,
      stencil: true,
      antialias: false,
      preserveDrawingBuffer: false,
      powerPreference: 'high-performance',
    });
    if (!gl) throw new Error('WebGL2 context unavailable');
    this.gl = gl;
    this.s3tc = gl.getExtension('WEBGL_compressed_texture_s3tc');
    this.s3tcSrgb = gl.getExtension('WEBGL_compressed_texture_s3tc_srgb');
    this.extColorFloat = gl.getExtension('EXT_color_buffer_float');
    this.extColorHalfFloat = gl.getExtension('EXT_color_buffer_half_float');
    this.floatLinearExt = gl.getExtension('OES_texture_float_linear');
    this.extFloatBlend = gl.getExtension('EXT_float_blend');
    this.supportsFloatRT = !!(this.extColorFloat || this.extColorHalfFloat);
    const quality = (runtime?.options?.quality || 'pc2').toLowerCase();
    const aaOpt = String(runtime?.options?.aa ?? 'auto').toLowerCase();
    const pixels = (runtime?.width || canvas.width || 1280) * (runtime?.height || canvas.height || 720);
    const targetAniso = quality === 'pc0' ? 2 : (quality === 'pc1' ? 8 : 16);
    // Configurable MSAA: 'auto' uses 4x MSAA up to 1440p/1080p and 2x MSAA on 3K/4K Retina (0 on PC0)
    let targetMsaa = quality === 'pc0' ? 0 : (quality === 'pc1' ? 2 : (pixels > 2500000 ? 2 : 4));
    if (aaOpt === '0' || aaOpt === 'off') targetMsaa = 0;
    else if (aaOpt === '2') targetMsaa = 2;
    else if (aaOpt === '4') targetMsaa = 4;
    this.anisoExt = gl.getExtension('EXT_texture_filter_anisotropic')
      || gl.getExtension('WEBKIT_EXT_texture_filter_anisotropic')
      || gl.getExtension('MOZ_EXT_texture_filter_anisotropic');
    this.maxAniso = this.anisoExt
      ? Math.min(targetAniso, gl.getParameter(this.anisoExt.MAX_TEXTURE_MAX_ANISOTROPY_EXT) || 1)
      : 1;
    this.msaaSamples = targetMsaa > 0 ? Math.min(targetMsaa, gl.getParameter(gl.MAX_SAMPLES) || 0) : 0;
    this.programs = new Map();
    this.progIntCache = new Map();
    this.compiledShaders = new Map();
    this._glShaderCache = new Map(); // `${type}:${src}` -> WebGLShader (reused across programs!)
    this.fbos = new Map();
    this._samplerCache = new Map();
    this._fvfCache = new Map();
    this._vsConstViews = new Map();
    this._psConstViews = new Map();
    this._vsConstBufRef = null;
    this._invDepth = [gl.DEPTH_STENCIL_ATTACHMENT];
    this.dynVb = gl.createBuffer();
    this.dynIb = gl.createBuffer();
    this.vao = gl.createVertexArray(); // scratch VAO for multi-stream / UP draws & IB uploads
    gl.bindVertexArray(this.vao);
    this._allVaos = new Set(); // tracked cached VAOs for clean cap eviction
    this._vaoCap = 3072;

    // Constant fallback attribute values (persist across enable/disable in WebGL2!)
    gl.vertexAttrib4f(2, 1, 1, 1, 1);
    gl.vertexAttrib4f(3, 0, 0, 0, 0);
    gl.frontFace(gl.CW);

    // Full WebGL2 state shadow cache (eliminates ~90% of redundant gl.* calls + ZERO allocations per draw!)
    this._st = {
      fbo: undefined,
      fboIsBack: false,
      curRt: null,
      curVao: this.vao,
      curRec: null,
      curRhw: false,
      curBgraMask: 0,
      frontFace: gl.CW,
      vpX: -1, vpY: -1, vpW: -1, vpH: -1,
      depthMin: 0, depthMax: 1,
      depthTest: -1,
      depthFunc: -1,
      depthMask: -1,
      polyOffset: 0, polyFactor: 0, polyUnits: 0,
      cullEnabled: -1,
      cullFace: -1,
      blendEnabled: -1,
      srcBlend: -1, dstBlend: -1, srcBlendAlpha: -1, dstBlendAlpha: -1,
      blendEqRgb: -1, blendEqAlpha: -1, blendFactor: -1,
      stencilEnabled: -1, stencilFunc: -1, stencilRef: -1, stencilMask: -1, stencilWriteMask: -1,
      stencilFail: -1, stencilZFail: -1, stencilPass: -1,
      scissorEnabled: -1,
      scX: -1, scY: -1, scW: -1, scH: -1,
      colorMask: -1,
      prog: null,
      activeTex: -1,
      tex2D: new Array(16).fill(null),
      texCube: new Array(16).fill(null),
      samplers: new Array(16).fill(null),
      arrayBuf: null,
      elemBuf: null,
      enabledAttrMask: 0,
      // Last vertex layout cache (for fallback scratch VAO)
      vlValid: false,
      vlVdecl: 0, vlFvf: 0, vlVb0: 0, vlOff0: 0, vlStr0: 0, vlBase: 0,
      vlIsRhw: false,
      vlBgraMask: 0,
      // Last programmable shader & COM handle lookup caches (zero Map lookups on hits!)
      lastVsPtr: 0, lastPsPtr: 0, lastAlphaMode: -1, lastBgraMask: -1, lastShadowMask: -1, lastRec: null,
      lastIbPtr: 0, lastIbObj: null,
      lastVb0Ptr: 0, lastVb0Obj: null,
      lastVdeclPtr: 0, lastVdeclObj: null,
    };
    this._primMode = gl.TRIANGLES;
    this._primCount = 0;

    // 1x1 white fallback texture for unbound samplers
    this.whiteTex = gl.createTexture();
    gl.activeTexture(gl.TEXTURE0);
    this._st.activeTex = 0;
    gl.bindTexture(gl.TEXTURE_2D, this.whiteTex);
    this._st.tex2D[0] = this.whiteTex;
    gl.texImage2D(gl.TEXTURE_2D, 0, gl.RGBA, 1, 1, 0, gl.RGBA, gl.UNSIGNED_BYTE, new Uint8Array([255, 255, 255, 255]));
    gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MIN_FILTER, gl.LINEAR);
    gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MAG_FILTER, gl.LINEAR);

    this.whiteCube = gl.createTexture();
    gl.bindTexture(gl.TEXTURE_CUBE_MAP, this.whiteCube);
    this._st.texCube[0] = this.whiteCube;
    for (let f = 0; f < 6; f++) {
      gl.texImage2D(gl.TEXTURE_CUBE_MAP_POSITIVE_X + f, 0, gl.RGBA, 1, 1, 0, gl.RGBA, gl.UNSIGNED_BYTE, new Uint8Array([180, 210, 255, 255]));
    }
    gl.texParameteri(gl.TEXTURE_CUBE_MAP, gl.TEXTURE_MIN_FILTER, gl.LINEAR);
    gl.texParameteri(gl.TEXTURE_CUBE_MAP, gl.TEXTURE_MAG_FILTER, gl.LINEAR);

    this.stats = { compiledPrograms: 0, shaderErrors: 0, drawsThisFrame: 0 };
  }

  _bindFbo(fbo, isBack = false) {
    if (this._st.fbo !== fbo) {
      this.gl.bindFramebuffer(this.gl.FRAMEBUFFER, fbo);
      this._st.fbo = fbo;
      this._st.fboIsBack = isBack;
    }
  }

  _bindSampler(unit, sampler) {
    if (this._st.samplers[unit] !== sampler) {
      this.gl.bindSampler(unit, sampler);
      this._st.samplers[unit] = sampler;
    }
  }

  _getSampler(addrU, addrV, addrW, magF, minF, mipF, hasMips, filterable, maxAniso) {
    const gl = this.gl;
    const effMag = filterable ? (magF === 1 ? 1 : 2) : 1;
    const effMin = filterable ? (minF === 1 ? 1 : 2) : 1;
    const effMip = (hasMips && filterable) ? (mipF === 0 ? 0 : (mipF === 1 ? 1 : 2)) : 0;
    const effAniso = (filterable && effMin === 2 && this.anisoExt && this.maxAniso > 1)
      ? Math.min(this.maxAniso, Math.max(1, maxAniso || this.maxAniso))
      : 1;
    const key = ((addrU & 7)) | ((addrV & 7) << 3) | ((addrW & 7) << 6) |
      ((effMag & 3) << 9) | ((effMin & 3) << 11) | ((effMip & 3) << 13) | ((effAniso & 31) << 15);
    let s = this._samplerCache.get(key);
    if (!s) {
      s = gl.createSampler();
      gl.samplerParameteri(s, gl.TEXTURE_WRAP_S, d3dAddressToGL(gl, addrU));
      gl.samplerParameteri(s, gl.TEXTURE_WRAP_T, d3dAddressToGL(gl, addrV));
      gl.samplerParameteri(s, gl.TEXTURE_WRAP_R, d3dAddressToGL(gl, addrW));
      gl.samplerParameteri(s, gl.TEXTURE_MAG_FILTER, effMag === 1 ? gl.NEAREST : gl.LINEAR);
      let minGl = effMin === 1 ? gl.NEAREST : gl.LINEAR;
      if (effMip === 1) minGl = effMin === 1 ? gl.NEAREST_MIPMAP_NEAREST : gl.LINEAR_MIPMAP_NEAREST;
      else if (effMip === 2) minGl = effMin === 1 ? gl.NEAREST_MIPMAP_LINEAR : gl.LINEAR_MIPMAP_LINEAR;
      gl.samplerParameteri(s, gl.TEXTURE_MIN_FILTER, minGl);
      if (effAniso > 1 && this.anisoExt) {
        gl.samplerParameterf(s, this.anisoExt.TEXTURE_MAX_ANISOTROPY_EXT, effAniso);
      }
      this._samplerCache.set(key, s);
    }
    return s;
  }

  _glRtFormat(d3dFmt) {
    const gl = this.gl;
    if (d3dFmt === 31) return { intFmt: gl.RGB10_A2, fmt: gl.RGBA, type: gl.UNSIGNED_INT_2_10_10_10_REV, filterable: true };
    if (d3dFmt === 111 && this.supportsFloatRT) return { intFmt: gl.R16F, fmt: gl.RED, type: gl.HALF_FLOAT, filterable: true };
    if (d3dFmt === 112 && this.supportsFloatRT) return { intFmt: gl.RG16F, fmt: gl.RG, type: gl.HALF_FLOAT, filterable: true };
    if (d3dFmt === 113 && this.supportsFloatRT) return { intFmt: gl.RGBA16F, fmt: gl.RGBA, type: gl.HALF_FLOAT, filterable: true };
    if (d3dFmt === 114 && this.extColorFloat) return { intFmt: gl.R32F, fmt: gl.RED, type: gl.FLOAT, filterable: !!this.floatLinearExt };
    if (d3dFmt === 115 && this.extColorFloat) return { intFmt: gl.RG32F, fmt: gl.RG, type: gl.FLOAT, filterable: !!this.floatLinearExt };
    if (d3dFmt === 116 && this.extColorFloat) return { intFmt: gl.RGBA32F, fmt: gl.RGBA, type: gl.FLOAT, filterable: !!this.floatLinearExt };
    if (d3dFmt === 75 || d3dFmt === 77) return { intFmt: gl.DEPTH24_STENCIL8, fmt: gl.DEPTH_STENCIL, type: gl.UNSIGNED_INT_24_8, isDepth: true, isStencil: true, filterable: true };
    if (d3dFmt === 70 || d3dFmt === 80) return { intFmt: gl.DEPTH_COMPONENT16, fmt: gl.DEPTH_COMPONENT, type: gl.UNSIGNED_SHORT, isDepth: true, isStencil: false, filterable: true };
    return { intFmt: gl.RGBA8, fmt: gl.RGBA, type: gl.UNSIGNED_BYTE, filterable: true };
  }

  _setActiveTex(unit) {
    if (this._st.activeTex !== unit) {
      this.gl.activeTexture(this.gl.TEXTURE0 + unit);
      this._st.activeTex = unit;
    }
  }

  _bindTex2D(unit, glTex) {
    if (this._st.tex2D[unit] !== glTex) {
      this._setActiveTex(unit);
      this.gl.bindTexture(this.gl.TEXTURE_2D, glTex);
      this._st.tex2D[unit] = glTex;
    }
  }

  _bindTexCube(unit, glTex) {
    if (this._st.texCube[unit] !== glTex) {
      this._setActiveTex(unit);
      this.gl.bindTexture(this.gl.TEXTURE_CUBE_MAP, glTex);
      this._st.texCube[unit] = glTex;
    }
  }

  _bindArrayBuf(buf) {
    if (this._st.arrayBuf !== buf) {
      this.gl.bindBuffer(this.gl.ARRAY_BUFFER, buf);
      this._st.arrayBuf = buf;
    }
  }

  _bindElemBuf(buf) {
    if (this._st.elemBuf !== buf) {
      this.gl.bindBuffer(this.gl.ELEMENT_ARRAY_BUFFER, buf);
      this._st.elemBuf = buf;
    }
  }

  _getVsConstView(dev, count) {
    if (this._vsConstBufRef !== dev.vsConstF.buffer) {
      this._vsConstViews.clear();
      this._psConstViews.clear();
      this._vsConstBufRef = dev.vsConstF.buffer;
    }
    let v = this._vsConstViews.get(count);
    if (!v) {
      v = dev.vsConstF.subarray(0, count * 4);
      this._vsConstViews.set(count, v);
    }
    return v;
  }

  _getPsConstView(dev, count) {
    if (this._vsConstBufRef !== dev.vsConstF.buffer) {
      this._vsConstViews.clear();
      this._psConstViews.clear();
      this._vsConstBufRef = dev.vsConstF.buffer;
    }
    let v = this._psConstViews.get(count);
    if (!v) {
      v = dev.psConstF.subarray(0, count * 4);
      this._psConstViews.set(count, v);
    }
    return v;
  }

  _ensureBackbuffer(w, h) {
    const gl = this.gl;
    if (this.backFbo && this.backFbo.width === w && this.backFbo.height === h) {
      return this.backFbo;
    }
    if (this.backFbo) {
      gl.deleteFramebuffer(this.backFbo.fbo);
      if (this.backFbo.tex) gl.deleteTexture(this.backFbo.tex);
      if (this.backFbo.colorRb) gl.deleteRenderbuffer(this.backFbo.colorRb);
      gl.deleteRenderbuffer(this.backFbo.rb);
    }
    if (this.resolveFbo) {
      gl.deleteFramebuffer(this.resolveFbo.fbo);
      gl.deleteTexture(this.resolveFbo.tex);
      this.resolveFbo = null;
    }
    const fbo = gl.createFramebuffer();
    this._bindFbo(fbo);
    const samples = this.msaaSamples || 0;
    let tex = null;
    let colorRb = null;
    const rb = gl.createRenderbuffer();
    if (samples >= 2) {
      colorRb = gl.createRenderbuffer();
      gl.bindRenderbuffer(gl.RENDERBUFFER, colorRb);
      gl.renderbufferStorageMultisample(gl.RENDERBUFFER, samples, gl.RGBA8, w, h);
      gl.framebufferRenderbuffer(gl.FRAMEBUFFER, gl.COLOR_ATTACHMENT0, gl.RENDERBUFFER, colorRb);
      gl.bindRenderbuffer(gl.RENDERBUFFER, rb);
      gl.renderbufferStorageMultisample(gl.RENDERBUFFER, samples, gl.DEPTH24_STENCIL8, w, h);
      gl.framebufferRenderbuffer(gl.FRAMEBUFFER, gl.DEPTH_STENCIL_ATTACHMENT, gl.RENDERBUFFER, rb);
    } else {
      tex = gl.createTexture();
      this._bindTex2D(15, tex);
      gl.texImage2D(gl.TEXTURE_2D, 0, gl.RGBA, w, h, 0, gl.RGBA, gl.UNSIGNED_BYTE, null);
      gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MIN_FILTER, gl.LINEAR);
      gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MAG_FILTER, gl.LINEAR);
      gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_BASE_LEVEL, 0);
      gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MAX_LEVEL, 0);
      gl.framebufferTexture2D(gl.FRAMEBUFFER, gl.COLOR_ATTACHMENT0, gl.TEXTURE_2D, tex, 0);
      gl.bindRenderbuffer(gl.RENDERBUFFER, rb);
      gl.renderbufferStorage(gl.RENDERBUFFER, gl.DEPTH24_STENCIL8, w, h);
      gl.framebufferRenderbuffer(gl.FRAMEBUFFER, gl.DEPTH_STENCIL_ATTACHMENT, gl.RENDERBUFFER, rb);
    }
    this.backFbo = { fbo, tex, colorRb, rb, width: w, height: h, isBackbuffer: true, isFlipped: false, isMultisample: samples >= 2 };
    return this.backFbo;
  }

  _ensureResolveFbo(w, h) {
    const gl = this.gl;
    if (this.resolveFbo && this.resolveFbo.width === w && this.resolveFbo.height === h) {
      return this.resolveFbo;
    }
    if (this.resolveFbo) {
      gl.deleteFramebuffer(this.resolveFbo.fbo);
      gl.deleteTexture(this.resolveFbo.tex);
    }
    const fbo = gl.createFramebuffer();
    this._bindFbo(fbo);
    const tex = gl.createTexture();
    this._bindTex2D(15, tex);
    gl.texImage2D(gl.TEXTURE_2D, 0, gl.RGBA, w, h, 0, gl.RGBA, gl.UNSIGNED_BYTE, null);
    gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MIN_FILTER, gl.LINEAR);
    gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MAG_FILTER, gl.LINEAR);
    gl.framebufferTexture2D(gl.FRAMEBUFFER, gl.COLOR_ATTACHMENT0, gl.TEXTURE_2D, tex, 0);
    this.resolveFbo = { fbo, tex, width: w, height: h, isBackbuffer: true, isFlipped: false };
    return this.resolveFbo;
  }

  _getOrCreateFbo(dev, surfPtr, dsPtr = 0) {
    const gl = this.gl;
    const com = this.runtime.com;
    const surf = surfPtr ? com.get(surfPtr) : null;
    const dsSurf = dsPtr ? com.get(dsPtr) : null;
    const dsIsTex = !!(dsSurf && dsSurf.ownerTex);
    const isBack = (!surfPtr || surfPtr === dev.backBufferPtr || !surf);
    if (isBack && !dsIsTex) {
      return this._ensureBackbuffer(dev.width, dev.height);
    }
    const w = surf ? surf.width : (dsSurf ? dsSurf.width : dev.width);
    const h = surf ? surf.height : (dsSurf ? dsSurf.height : dev.height);
    // Key FBO by (colorSurf, depthSurf) when custom depth texture or shared depth surface is active
    const fboKey = dsSurf ? `${surfPtr || 0}_${dsPtr}` : `${surfPtr || 0}`;
    let fboRec = this.fbos.get(fboKey);
    if (!fboRec) {
      const fbo = gl.createFramebuffer();
      this._bindFbo(fbo);
      let ownedTex = null;
      let ownedRb = null;
      let isNullColor = false;
      if (surf && surf.format === 0x4C4C554E) {
        // D3DFMT_NULL dummy color surface for depth-only shadow map pass
        isNullColor = true;
        gl.drawBuffers([gl.NONE]);
      } else if (surf && surf.ownerTex) {
        if (surf.ownerTex._iface === 'IDirect3DCubeTexture9') {
          if (!surf.ownerTex.glTex) this.uploadCubeTexture(surf.ownerTex);
          gl.framebufferTexture2D(
            gl.FRAMEBUFFER, gl.COLOR_ATTACHMENT0,
            gl.TEXTURE_CUBE_MAP_POSITIVE_X + (surf.face || 0),
            surf.ownerTex.glTex, surf.level || 0,
          );
        } else {
          if (!surf.ownerTex.glTex) this.uploadTexture(surf.ownerTex);
          gl.framebufferTexture2D(gl.FRAMEBUFFER, gl.COLOR_ATTACHMENT0, gl.TEXTURE_2D, surf.ownerTex.glTex, surf.level || 0);
        }
      } else if (surf) {
        const fmtInfo = this._glRtFormat(surf.format);
        const tex = gl.createTexture();
        ownedTex = tex;
        this._bindTex2D(15, tex);
        gl.texImage2D(gl.TEXTURE_2D, 0, fmtInfo.intFmt, w, h, 0, fmtInfo.fmt, fmtInfo.type, null);
        gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MIN_FILTER, fmtInfo.filterable ? gl.LINEAR : gl.NEAREST);
        gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MAG_FILTER, fmtInfo.filterable ? gl.LINEAR : gl.NEAREST);
        gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_BASE_LEVEL, 0);
        gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MAX_LEVEL, 0);
        gl.framebufferTexture2D(gl.FRAMEBUFFER, gl.COLOR_ATTACHMENT0, gl.TEXTURE_2D, tex, 0);
      } else {
        isNullColor = true;
        gl.drawBuffers([gl.NONE]);
      }

      // Attach bound depth-stencil surface (shared across RTs if same dsPtr, or D24S8/D16 shadow map texture!)
      if (dsSurf && dsSurf.width === w && dsSurf.height === h) {
        if (dsSurf.ownerTex) {
          if (!dsSurf.ownerTex.glTex) this.uploadTexture(dsSurf.ownerTex);
          const att = (dsSurf.format === 75 || dsSurf.format === 77) ? gl.DEPTH_STENCIL_ATTACHMENT : gl.DEPTH_ATTACHMENT;
          gl.framebufferTexture2D(gl.FRAMEBUFFER, att, gl.TEXTURE_2D, dsSurf.ownerTex.glTex, dsSurf.level || 0);
        } else {
          if (!dsSurf._glRb) {
            dsSurf._glRb = gl.createRenderbuffer();
            gl.bindRenderbuffer(gl.RENDERBUFFER, dsSurf._glRb);
            gl.renderbufferStorage(gl.RENDERBUFFER, gl.DEPTH24_STENCIL8, dsSurf.width, dsSurf.height);
          }
          gl.framebufferRenderbuffer(gl.FRAMEBUFFER, gl.DEPTH_STENCIL_ATTACHMENT, gl.RENDERBUFFER, dsSurf._glRb);
        }
      } else if (!isNullColor) {
        ownedRb = gl.createRenderbuffer();
        gl.bindRenderbuffer(gl.RENDERBUFFER, ownedRb);
        gl.renderbufferStorage(gl.RENDERBUFFER, gl.DEPTH24_STENCIL8, w, h);
        gl.framebufferRenderbuffer(gl.FRAMEBUFFER, gl.DEPTH_STENCIL_ATTACHMENT, gl.RENDERBUFFER, ownedRb);
      }
      fboRec = {
        fbo, rb: ownedRb, ownedTex, width: w, height: h,
        isBackbuffer: false, isFlipped: true, isNullColor,
        ownerTex: surf?.ownerTex || null,
        surfPtr: surfPtr || 0, dsPtr: dsPtr || 0,
      };
      this.fbos.set(fboKey, fboRec);
    }
    if (fboRec.ownerTex && (fboRec.ownerTex.usage & 0x400)) {
      fboRec.ownerTex._needsAutogenMip = true;
    }
    return fboRec;
  }

  _bindRenderTarget(dev) {
    const rtPtr = dev.renderTargets[0];
    const dsPtr = dev.depthStencilPtr;
    const rec = this._getOrCreateFbo(dev, rtPtr, dsPtr);
    this._bindFbo(rec.fbo, !!rec.isBackbuffer);
    return rec;
  }

  stretchRect(dev, srcPtr, dstPtr, srcRect = null, dstRect = null) {
    const gl = this.gl;
    const st = this._st;
    let src = this._getOrCreateFbo(dev, srcPtr, 0);
    const dst = this._getOrCreateFbo(dev, dstPtr, 0);
    if (st.scissorEnabled !== 0) { gl.disable(gl.SCISSOR_TEST); st.scissorEnabled = 0; }
    if (st.colorMask !== 0xF) { gl.colorMask(true, true, true, true); st.colorMask = 0xF; }
    if (src.isMultisample) {
      const res = this._ensureResolveFbo(src.width, src.height);
      gl.bindFramebuffer(gl.READ_FRAMEBUFFER, src.fbo);
      gl.bindFramebuffer(gl.DRAW_FRAMEBUFFER, res.fbo);
      gl.blitFramebuffer(0, 0, src.width, src.height, 0, 0, res.width, res.height, gl.COLOR_BUFFER_BIT, gl.NEAREST);
      src = res;
    }
    gl.bindFramebuffer(gl.READ_FRAMEBUFFER, src.fbo);
    gl.bindFramebuffer(gl.DRAW_FRAMEBUFFER, dst.fbo);
    const sx0 = srcRect ? srcRect.l : 0;
    const sx1 = srcRect ? srcRect.r : src.width;
    const sTop = srcRect ? srcRect.t : 0;
    const sBot = srcRect ? srcRect.b : src.height;
    const syTop = src.isFlipped ? sTop : (src.height - sTop);
    const syBot = src.isFlipped ? sBot : (src.height - sBot);

    const dx0 = dstRect ? dstRect.l : 0;
    const dx1 = dstRect ? dstRect.r : dst.width;
    const dTop = dstRect ? dstRect.t : 0;
    const dBot = dstRect ? dstRect.b : dst.height;
    const dyTop = dst.isFlipped ? dTop : (dst.height - dTop);
    const dyBot = dst.isFlipped ? dBot : (dst.height - dBot);

    gl.blitFramebuffer(sx0, syBot, sx1, syTop, dx0, dyBot, dx1, dyTop, gl.COLOR_BUFFER_BIT, dst.isMultisample ? gl.NEAREST : gl.LINEAR);
    if (dst.ownerTex && (dst.ownerTex.usage & 0x400)) dst.ownerTex._needsAutogenMip = true;
    gl.bindFramebuffer(gl.FRAMEBUFFER, null);
    st.fbo = null;
    st.curRt = null;
  }

  colorFill(dev, surfPtr, rect, color) {
    const gl = this.gl;
    const st = this._st;
    const rec = this._getOrCreateFbo(dev, surfPtr, 0);
    this._bindFbo(rec.fbo, !!rec.isBackbuffer);
    if (st.colorMask !== 0xF) { gl.colorMask(true, true, true, true); st.colorMask = 0xF; }
    if (rect) {
      const sx = rect.l;
      const sy = rec.isFlipped ? rect.t : Math.max(0, rec.height - rect.b);
      const sw = Math.max(0, rect.r - rect.l);
      const sh = Math.max(0, rect.b - rect.t);
      if (st.scissorEnabled !== 1) { gl.enable(gl.SCISSOR_TEST); st.scissorEnabled = 1; }
      gl.scissor(sx, sy, sw, sh);
      st.scX = sx; st.scY = sy; st.scW = sw; st.scH = sh;
    } else if (st.scissorEnabled !== 0) {
      gl.disable(gl.SCISSOR_TEST); st.scissorEnabled = 0;
    }
    const a = ((color >>> 24) & 0xFF) / 255;
    const r = ((color >>> 16) & 0xFF) / 255;
    const g = ((color >>> 8) & 0xFF) / 255;
    const b = (color & 0xFF) / 255;
    gl.clearColor(r, g, b, a);
    gl.clear(gl.COLOR_BUFFER_BIT);
  }

  generateMipmaps(tex) {
    if (!tex || !tex.glTex || !tex._canGenMip) {
      if (tex) tex._needsAutogenMip = false;
      return;
    }
    // Defer if this texture is still attached to the currently bound FBO (avoids WebGL2 feedback GL_INVALID_OPERATION!)
    if (this._st.curRt && this._st.curRt.ownerTex === tex) {
      tex._needsAutogenMip = true;
      return;
    }
    const gl = this.gl;
    if (tex._iface === 'IDirect3DCubeTexture9') {
      this._bindTexCube(15, tex.glTex);
      gl.generateMipmap(gl.TEXTURE_CUBE_MAP);
    } else {
      this._bindTex2D(15, tex.glTex);
      gl.generateMipmap(gl.TEXTURE_2D);
    }
    tex._hasMips = true;
    tex._needsAutogenMip = false;
  }

  issueOcclusionQuery(qObj, flags) {
    const gl = this.gl;
    // D3DISSUE_BEGIN = 2, D3DISSUE_END = 1
    if (flags & 2) {
      if (this._activeOccQuery) return; // WebGL2 allows only 1 active ANY_SAMPLES_PASSED query at a time
      if (!qObj.glQuery) qObj.glQuery = gl.createQuery();
      gl.beginQuery(gl.ANY_SAMPLES_PASSED, qObj.glQuery);
      qObj.active = true;
      this._activeOccQuery = qObj;
    } else if (flags & 1) {
      if (qObj.active && this._activeOccQuery === qObj) {
        gl.endQuery(gl.ANY_SAMPLES_PASSED);
        qObj.active = false;
        qObj.pending = true;
        this._activeOccQuery = null;
      }
    }
  }

  getOcclusionQueryData(qObj) {
    const gl = this.gl;
    if (qObj.glQuery && qObj.pending && !qObj.active) {
      if (gl.getQueryParameter(qObj.glQuery, gl.QUERY_RESULT_AVAILABLE)) {
        const passed = gl.getQueryParameter(qObj.glQuery, gl.QUERY_RESULT);
        qObj.lastVal = passed ? 4096 : 0;
        qObj.pending = false;
      }
    }
    return qObj.lastVal || 0;
  }

  deleteQuery(qObj) {
    if (!qObj) return;
    const gl = this.gl;
    if (qObj.active && this._activeOccQuery === qObj) {
      gl.endQuery(gl.ANY_SAMPLES_PASSED);
      this._activeOccQuery = null;
      qObj.active = false;
    }
    if (qObj.glQuery) {
      gl.deleteQuery(qObj.glQuery);
      qObj.glQuery = null;
    }
  }

  setViewport(vp) {
    const gl = this.gl;
    const h = this.canvas.height;
    const vy = Math.max(0, h - vp.y - vp.height);
    const st = this._st;
    if (st.vpX !== vp.x || st.vpY !== vy || st.vpW !== vp.width || st.vpH !== vp.height) {
      gl.viewport(vp.x, vy, vp.width, vp.height);
      st.vpX = vp.x; st.vpY = vy; st.vpW = vp.width; st.vpH = vp.height;
    }
    gl.depthRange(vp.minZ, vp.maxZ);
  }

  clear(dev, flags, color, z, stencil) {
    const gl = this.gl;
    const st = this._st;
    this._bindRenderTarget(dev);
    if (st.scissorEnabled !== 0) { gl.disable(gl.SCISSOR_TEST); st.scissorEnabled = 0; }
    if (st.colorMask !== 0xF) { gl.colorMask(true, true, true, true); st.colorMask = 0xF; }
    if (st.depthMask !== 1) { gl.depthMask(true); st.depthMask = 1; }
    let mask = 0;
    if (flags & 1) {
      const a = ((color >>> 24) & 0xFF) / 255;
      const r = ((color >>> 16) & 0xFF) / 255;
      const g = ((color >>> 8) & 0xFF) / 255;
      const b = (color & 0xFF) / 255;
      gl.clearColor(r, g, b, a);
      mask |= gl.COLOR_BUFFER_BIT;
    }
    if (flags & 2) { gl.clearDepth(z); mask |= gl.DEPTH_BUFFER_BIT; }
    if (flags & 4) { gl.clearStencil(stencil); mask |= gl.STENCIL_BUFFER_BIT; }
    if (mask) gl.clear(mask);
  }

  _bindVao(vao) {
    if (this._st.curVao !== vao) {
      this.gl.bindVertexArray(vao);
      this._st.curVao = vao;
    }
  }

  _destroyVaoEntry(entry) {
    const gl = this.gl;
    if (this._st.curVao === entry.vao) {
      gl.bindVertexArray(this.vao);
      this._st.curVao = this.vao;
    }
    gl.deleteVertexArray(entry.vao);
    this._allVaos.delete(entry);
    if (entry.subMap) entry.subMap.delete(entry.offKey);
    if (entry.ibObj && entry.ibObj._ibVaos) entry.ibObj._ibVaos.delete(entry);
  }

  deleteBuffer(glBuf, bufObj = null) {
    if (!glBuf) return;
    const gl = this.gl;
    // Destroy any cached VAOs referencing this VB or IB
    if (bufObj) {
      if (this._st.lastVb0Obj === bufObj) { this._st.lastVb0Ptr = 0; this._st.lastVb0Obj = null; }
      if (this._st.lastIbObj === bufObj) { this._st.lastIbPtr = 0; this._st.lastIbObj = null; }
      if (bufObj._vaos) {
        for (const subMap of bufObj._vaos.values()) {
          for (const entry of subMap.values()) {
            if (this._st.curVao === entry.vao) {
              gl.bindVertexArray(this.vao);
              this._st.curVao = this.vao;
            }
            gl.deleteVertexArray(entry.vao);
            this._allVaos.delete(entry);
            if (entry.ibObj && entry.ibObj._ibVaos) entry.ibObj._ibVaos.delete(entry);
          }
          subMap.clear();
        }
        bufObj._vaos.clear();
        bufObj._lastDeclKey = 0;
        bufObj._lastSubMap = null;
      }
      if (bufObj._ibVaos) {
        for (const entry of bufObj._ibVaos) {
          if (this._st.curVao === entry.vao) {
            gl.bindVertexArray(this.vao);
            this._st.curVao = this.vao;
          }
          gl.deleteVertexArray(entry.vao);
          this._allVaos.delete(entry);
          if (entry.subMap) entry.subMap.delete(entry.offKey);
        }
        bufObj._ibVaos.clear();
      }
    }
    this._bindVao(this.vao);
    if (this._st.arrayBuf === glBuf) {
      gl.bindBuffer(gl.ARRAY_BUFFER, null);
      this._st.arrayBuf = null;
    }
    if (this._st.elemBuf === glBuf) {
      gl.bindBuffer(gl.ELEMENT_ARRAY_BUFFER, null);
      this._st.elemBuf = null;
    }
    this._st.vlValid = false;
    gl.deleteBuffer(glBuf);
  }

  deleteTexture(glTex) {
    if (!glTex) return;
    const gl = this.gl;
    for (let i = 0; i < this._st.tex2D.length; i++) {
      if (this._st.tex2D[i] === glTex) {
        this._setActiveTex(i);
        gl.bindTexture(gl.TEXTURE_2D, this.whiteTex);
        this._st.tex2D[i] = this.whiteTex;
      }
      if (this._st.texCube[i] === glTex) {
        this._setActiveTex(i);
        gl.bindTexture(gl.TEXTURE_CUBE_MAP, this.whiteCube);
        this._st.texCube[i] = this.whiteCube;
      }
    }
    gl.deleteTexture(glTex);
  }

  deleteSurfaceFbo(surfPtr) {
    const gl = this.gl;
    const surf = this.runtime.com.get(surfPtr);
    if (surf && surf._glRb) {
      gl.deleteRenderbuffer(surf._glRb);
      surf._glRb = null;
    }
    for (const [k, rec] of this.fbos.entries()) {
      if (rec.surfPtr === surfPtr || rec.dsPtr === surfPtr) {
        if (this._st.fbo === rec.fbo) {
          gl.bindFramebuffer(gl.FRAMEBUFFER, null);
          this._st.fbo = null;
          this._st.fboIsBack = false;
          this._st.curRt = null;
        }
        if (rec.fbo) gl.deleteFramebuffer(rec.fbo);
        if (rec.rb) gl.deleteRenderbuffer(rec.rb);
        if (rec.ownedTex) this.deleteTexture(rec.ownedTex);
        this.fbos.delete(k);
      }
    }
  }

  uploadVertexBuffer(vb) {
    const gl = this.gl;
    const isNew = !vb.glBuf;
    if (isNew) vb.glBuf = gl.createBuffer();
    this._bindArrayBuf(vb.glBuf);
    const mem = this.runtime.mem;
    const u8 = mem.u8;
    // Merge dirty range from both in-WASM fast Lock (vb._ptr+16..24) and JS Lock
    let dMin = vb.dirtyMin;
    let dMax = vb.dirtyMax;
    if (vb._ptr) {
      const base = vb._ptr >> 2;
      const wMin = mem.u32[base + 5];
      const wMax = mem.u32[base + 6];
      if (wMax > wMin) {
        if (dMin === undefined || wMin < dMin) dMin = wMin;
        if (dMax === undefined || wMax > dMax) dMax = wMax;
      }
      mem.u32[base + 4] = 0;          // clear dirtyFlag
      mem.u32[base + 5] = 0xFFFFFFFF; // reset dirtyMin
      mem.u32[base + 6] = 0;          // reset dirtyMax
    }
    if (!isNew && vb._glAllocLen === vb.length && dMin !== undefined && dMax !== undefined && dMax > dMin && dMax <= vb.length) {
      gl.bufferSubData(gl.ARRAY_BUFFER, dMin, u8.subarray(vb.bufPtr + dMin, vb.bufPtr + dMax));
    } else {
      gl.bufferData(gl.ARRAY_BUFFER, u8.subarray(vb.bufPtr, vb.bufPtr + vb.length), (vb.usage & 512) ? gl.DYNAMIC_DRAW : gl.STATIC_DRAW);
      vb._glAllocLen = vb.length;
    }
    vb.dirty = false;
    vb.dirtyMin = undefined;
    vb.dirtyMax = undefined;
  }

  uploadIndexBuffer(ib) {
    const gl = this.gl;
    const isNew = !ib.glBuf;
    if (isNew) ib.glBuf = gl.createBuffer();
    // Bind scratch VAO before touching ELEMENT_ARRAY_BUFFER so cached VAOs keep their bound IB intact!
    this._bindVao(this.vao);
    this._bindElemBuf(ib.glBuf);
    const u8 = this.runtime.mem.u8;
    if (!isNew && ib._glAllocLen === ib.length && ib.dirtyMin !== undefined && ib.dirtyMax !== undefined && ib.dirtyMax > ib.dirtyMin && ib.dirtyMax <= ib.length) {
      gl.bufferSubData(gl.ELEMENT_ARRAY_BUFFER, ib.dirtyMin, u8.subarray(ib.bufPtr + ib.dirtyMin, ib.bufPtr + ib.dirtyMax));
    } else {
      gl.bufferData(gl.ELEMENT_ARRAY_BUFFER, u8.subarray(ib.bufPtr, ib.bufPtr + ib.length), (ib.usage & 512) ? gl.DYNAMIC_DRAW : gl.STATIC_DRAW);
      ib._glAllocLen = ib.length;
    }
    ib.dirty = false;
    ib.dirtyMin = undefined;
    ib.dirtyMax = undefined;
  }

  _s3tcFormat(d3dFmt) {
    if (!this.s3tc) return null;
    if (d3dFmt === 0x31545844) return { glFmt: this.s3tc.COMPRESSED_RGBA_S3TC_DXT1_EXT, blockBytes: 8 };
    if (d3dFmt === 0x33545844) return { glFmt: this.s3tc.COMPRESSED_RGBA_S3TC_DXT3_EXT, blockBytes: 16 };
    if (d3dFmt === 0x35545844) return { glFmt: this.s3tc.COMPRESSED_RGBA_S3TC_DXT5_EXT, blockBytes: 16 };
    return null;
  }

  uploadTexture(tex) {
    const gl = this.gl;
    const isNew = !tex.glTex;
    if (isNew) tex.glTex = gl.createTexture();
    // Use scratch texture unit 15 so texture uploads never clobber active shader units 0..14!
    this._bindTex2D(15, tex.glTex);
    const com = this.runtime.com;
    const mem = this.runtime.mem;

    // Hardware depth-stencil shadow map texture (D24S8 / D24X8 / D16)
    const isDS = (tex.usage & 2) !== 0 || isDepthFormat(tex.format);
    if (isDS) {
      if (isNew) {
        const fmtInfo = this._glRtFormat(tex.format);
        gl.texImage2D(gl.TEXTURE_2D, 0, fmtInfo.intFmt, Math.max(1, tex.width), Math.max(1, tex.height), 0, fmtInfo.fmt, fmtInfo.type, null);
        gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_BASE_LEVEL, 0);
        gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MAX_LEVEL, 0);
        gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MIN_FILTER, gl.LINEAR);
        gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MAG_FILTER, gl.LINEAR);
        gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_S, gl.CLAMP_TO_EDGE);
        gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_T, gl.CLAMP_TO_EDGE);
        gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_COMPARE_MODE, gl.COMPARE_REF_TO_TEXTURE);
        gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_COMPARE_FUNC, gl.LEQUAL);
      }
      tex._isDepthTex = true;
      tex._hasMips = false;
      tex._filterable = true;
      tex.dirty = false;
      return;
    }

    // For render-target textures with no CPU data, allocate once with true D3D9 internal format (A2B10G10R10 / R16F / RGBA16F / R32F / RGBA8)
    const isRT = (tex.usage & 1) !== 0;
    const levelCount = tex.levels ? tex.levels.length : 0;
    if (isRT && !isNew) {
      const s0 = levelCount > 0 ? com.get(tex.levels[0]) : null;
      if (!s0 || (!s0.rgba && !s0.bufPtr)) {
        tex.dirty = false;
        return;
      }
    }

    // Check if we can upload directly via hardware S3TC (4x-8x lower GPU memory & bandwidth!)
    let useS3tc = null;
    if (!isRT && levelCount > 0) {
      const s0 = com.get(tex.levels[0]);
      if (s0 && !s0.rgba && s0.bufPtr && s0.width >= 4 && s0.height >= 4 && (s0.width & 3) === 0 && (s0.height & 3) === 0) {
        const info = this._s3tcFormat(s0.format);
        if (info) {
          let allOk = true;
          for (let i = 0; i < levelCount; i++) {
            const sf = com.get(tex.levels[i]);
            if (!sf || (!sf.rgba && !sf.bufPtr)) break;
            if (sf.rgba || sf.format !== s0.format) { allOk = false; break; }
            const need = Math.max(1, (sf.width + 3) >> 2) * Math.max(1, (sf.height + 3) >> 2) * info.blockBytes;
            if (sf.bufPtr + need > mem.u8.length) { allOk = false; break; }
          }
          if (allOk) useS3tc = info;
        }
      }
    }

    let maxUploaded = -1;
    let filterable = true;
    const fmt = tex.format;
    const isSignedBump = !isRT && (fmt === 60 || fmt === 63 || fmt === 64 || fmt === 117);
    const isG16R16 = !isRT && fmt === 34;

    if (useS3tc) {
      for (let i = 0; i < levelCount; i++) {
        const surf = com.get(tex.levels[i]);
        if (!surf || !surf.bufPtr) break;
        const byteLen = Math.max(1, (surf.width + 3) >> 2) * Math.max(1, (surf.height + 3) >> 2) * useS3tc.blockBytes;
        gl.compressedTexImage2D(gl.TEXTURE_2D, i, useS3tc.glFmt, surf.width, surf.height, 0, mem.u8.subarray(surf.bufPtr, surf.bufPtr + byteLen));
        surf.dirty = false;
        maxUploaded = i;
      }
    } else if (isRT) {
      const rtFmt = this._glRtFormat(fmt);
      filterable = rtFmt.filterable;
      const autoMip = (tex.usage & 0x400) !== 0;
      const allocLevels = autoMip ? levelCount : Math.min(1, levelCount);
      for (let i = 0; i < allocLevels; i++) {
        const surf = com.get(tex.levels[i]);
        if (!surf) break;
        gl.texImage2D(gl.TEXTURE_2D, i, rtFmt.intFmt, surf.width, surf.height, 0, rtFmt.fmt, rtFmt.type, null);
        surf.dirty = false;
        maxUploaded = i;
      }
    } else {
      for (let i = 0; i < levelCount; i++) {
        const surf = com.get(tex.levels[i]);
        if (!surf) break;
        if (!isNew && surf.dirty === false && (surf.rgba || surf.bufPtr)) {
          maxUploaded = i;
          continue;
        }
        if (surf.rgba) {
          gl.texImage2D(gl.TEXTURE_2D, i, gl.RGBA, surf.width, surf.height, 0, gl.RGBA, gl.UNSIGNED_BYTE, surf.rgba);
          surf.dirty = false;
          maxUploaded = i;
        } else if (surf.bufPtr) {
          if (isSignedBump) {
            const sn = decodeSignedBumpToSNorm(mem.u8, surf.bufPtr, surf.width, surf.height, surf.pitch, surf.format);
            gl.texImage2D(gl.TEXTURE_2D, i, gl.RGBA8_SNORM, surf.width, surf.height, 0, gl.RGBA, gl.BYTE, sn);
          } else if (isG16R16) {
            const f32 = decodeG16R16ToFloat32(mem.u8, surf.bufPtr, surf.width, surf.height, surf.pitch);
            gl.texImage2D(gl.TEXTURE_2D, i, gl.RG16F, surf.width, surf.height, 0, gl.RG, gl.FLOAT, f32);
          } else {
            const rgba = decodeSurfaceToRGBA(mem.u8, surf.bufPtr, surf.width, surf.height, surf.pitch, surf.format);
            gl.texImage2D(gl.TEXTURE_2D, i, gl.RGBA, surf.width, surf.height, 0, gl.RGBA, gl.UNSIGNED_BYTE, rgba);
          }
          surf.dirty = false;
          maxUploaded = i;
        } else if (i === 0) {
          gl.texImage2D(gl.TEXTURE_2D, i, gl.RGBA, surf.width, surf.height, 0, gl.RGBA, gl.UNSIGNED_BYTE, null);
          surf.dirty = false;
          maxUploaded = i;
          break;
        } else {
          break;
        }
      }
    }

    let hasMips = maxUploaded > 0;
    if (maxUploaded >= 0) {
      gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_BASE_LEVEL, 0);
      if (maxUploaded === 0 && !isRT && !useS3tc && !isSignedBump && !isG16R16 && levelCount > 1) {
        gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MAX_LEVEL, levelCount - 1);
        gl.generateMipmap(gl.TEXTURE_2D);
        gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MIN_FILTER, gl.LINEAR_MIPMAP_LINEAR);
        hasMips = true;
      } else {
        gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MAX_LEVEL, maxUploaded);
        gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MIN_FILTER, filterable ? (maxUploaded > 0 ? gl.LINEAR_MIPMAP_LINEAR : gl.LINEAR) : gl.NEAREST);
      }
      gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MAG_FILTER, filterable ? gl.LINEAR : gl.NEAREST);
      if (!isRT && filterable && this.anisoExt && this.maxAniso > 1) {
        gl.texParameterf(gl.TEXTURE_2D, this.anisoExt.TEXTURE_MAX_ANISOTROPY_EXT, this.maxAniso);
      }
    }
    tex._hasMips = hasMips;
    tex._filterable = filterable;
    tex._canGenMip = !useS3tc && !isSignedBump && !isG16R16 && filterable && (!isRT || fmt === 21 || fmt === 22 || fmt === 31 || fmt === 111 || fmt === 112 || fmt === 113);
    tex._wrapS = 0;
    tex._wrapT = 0;
    tex.dirty = false;
  }

  uploadCubeTexture(cube) {
    const gl = this.gl;
    const isNew = !cube.glTex;
    if (isNew) cube.glTex = gl.createTexture();
    this._bindTexCube(15, cube.glTex);
    const com = this.runtime.com;
    const mem = this.runtime.mem;
    const isRT = (cube.usage & 1) !== 0;

    // Never overwrite GPU-rendered dynamic reflection cubemap faces!
    if (isRT && !isNew) {
      cube.dirty = false;
      return;
    }

    const levelCount = Math.max(1, cube.levelCount || 1);
    const edge = Math.max(1, cube.edge || 1);
    if (isRT) {
      const rtFmt = this._glRtFormat(cube.format);
      for (let f = 0; f < 6; f++) {
        gl.texImage2D(gl.TEXTURE_CUBE_MAP_POSITIVE_X + f, 0, rtFmt.intFmt, edge, edge, 0, rtFmt.fmt, rtFmt.type, null);
      }
      gl.texParameteri(gl.TEXTURE_CUBE_MAP, gl.TEXTURE_BASE_LEVEL, 0);
      gl.texParameteri(gl.TEXTURE_CUBE_MAP, gl.TEXTURE_MAX_LEVEL, 0);
      gl.texParameteri(gl.TEXTURE_CUBE_MAP, gl.TEXTURE_MIN_FILTER, rtFmt.filterable ? gl.LINEAR : gl.NEAREST);
      gl.texParameteri(gl.TEXTURE_CUBE_MAP, gl.TEXTURE_MAG_FILTER, rtFmt.filterable ? gl.LINEAR : gl.NEAREST);
      cube._hasMips = false;
      cube._filterable = rtFmt.filterable;
      cube.dirty = false;
      return;
    }

    // Check if ALL 6 faces across populated mip levels can upload natively via S3TC (e.g. EnvCubic / EnvCubicSpecA 6-mip DXT5!)
    const s3tcInfo = this._s3tcFormat(cube.format);
    let maxMip = -1;
    let useS3tc = false;
    if (s3tcInfo) {
      useS3tc = true;
      for (let lvl = 0; lvl < levelCount; lvl++) {
        let allFacesPresent = true;
        for (let f = 0; f < 6; f++) {
          const sp = cube.faces.get(`${f}_${lvl}`);
          const surf = sp ? com.get(sp) : null;
          if (!surf || !surf.bufPtr || surf.rgba) { allFacesPresent = false; break; }
          if (surf.width < 4 || surf.height < 4 || (surf.width & 3) !== 0 || (surf.height & 3) !== 0) {
            // Small mip (<4x4): DXT blocks are 4x4, still valid in WebGL2 compressedTexImage2D!
          }
          const need = Math.max(1, (surf.width + 3) >> 2) * Math.max(1, (surf.height + 3) >> 2) * s3tcInfo.blockBytes;
          if (surf.bufPtr + need > mem.u8.length) { allFacesPresent = false; break; }
        }
        if (!allFacesPresent) {
          if (lvl === 0) useS3tc = false;
          break;
        }
        maxMip = lvl;
      }
    }

    const isG16R16 = cube.format === 34;
    if (useS3tc && maxMip >= 0) {
      for (let lvl = 0; lvl <= maxMip; lvl++) {
        for (let f = 0; f < 6; f++) {
          const surf = com.get(cube.faces.get(`${f}_${lvl}`));
          const byteLen = Math.max(1, (surf.width + 3) >> 2) * Math.max(1, (surf.height + 3) >> 2) * s3tcInfo.blockBytes;
          gl.compressedTexImage2D(
            gl.TEXTURE_CUBE_MAP_POSITIVE_X + f, lvl, s3tcInfo.glFmt,
            surf.width, surf.height, 0,
            mem.u8.subarray(surf.bufPtr, surf.bufPtr + byteLen),
          );
          surf.dirty = false;
        }
      }
    } else {
      maxMip = -1;
      for (let lvl = 0; lvl < levelCount; lvl++) {
        let anyFace = false;
        let allComplete = true;
        for (let f = 0; f < 6; f++) {
          const sp = cube.faces.get(`${f}_${lvl}`);
          const surf = sp ? com.get(sp) : null;
          if (surf && (surf.rgba || surf.bufPtr)) anyFace = true;
          else if (lvl > 0) { allComplete = false; break; }
        }
        if (lvl > 0 && (!anyFace || !allComplete)) break;
        const sz = Math.max(1, edge >> lvl);
        for (let f = 0; f < 6; f++) {
          const sp = cube.faces.get(`${f}_${lvl}`);
          const surf = sp ? com.get(sp) : null;
          const target = gl.TEXTURE_CUBE_MAP_POSITIVE_X + f;
          if (surf && surf.rgba) {
            gl.texImage2D(target, lvl, gl.RGBA, surf.width, surf.height, 0, gl.RGBA, gl.UNSIGNED_BYTE, surf.rgba);
            surf.dirty = false;
          } else if (surf && surf.bufPtr) {
            if (isG16R16) {
              const f32 = decodeG16R16ToFloat32(mem.u8, surf.bufPtr, surf.width, surf.height, surf.pitch);
              gl.texImage2D(target, lvl, gl.RG16F, surf.width, surf.height, 0, gl.RG, gl.FLOAT, f32);
            } else {
              const rgba = decodeSurfaceToRGBA(mem.u8, surf.bufPtr, surf.width, surf.height, surf.pitch, surf.format);
              gl.texImage2D(target, lvl, gl.RGBA, surf.width, surf.height, 0, gl.RGBA, gl.UNSIGNED_BYTE, rgba);
            }
            surf.dirty = false;
          } else {
            gl.texImage2D(target, lvl, gl.RGBA, sz, sz, 0, gl.RGBA, gl.UNSIGNED_BYTE, null);
          }
        }
        maxMip = lvl;
      }
    }

    if (maxMip >= 0) {
      gl.texParameteri(gl.TEXTURE_CUBE_MAP, gl.TEXTURE_BASE_LEVEL, 0);
      gl.texParameteri(gl.TEXTURE_CUBE_MAP, gl.TEXTURE_MAX_LEVEL, maxMip);
      gl.texParameteri(gl.TEXTURE_CUBE_MAP, gl.TEXTURE_MIN_FILTER, maxMip > 0 ? gl.LINEAR_MIPMAP_LINEAR : gl.LINEAR);
      gl.texParameteri(gl.TEXTURE_CUBE_MAP, gl.TEXTURE_MAG_FILTER, gl.LINEAR);
    }
    cube._hasMips = maxMip > 0;
    cube._filterable = true;
    cube._canGenMip = !useS3tc && !isG16R16;
    cube.dirty = false;
  }

  _getFfpVsSource(isRhw, bgraMask) {
    const colExpr = (bgraMask & (1 << 2)) ? 'a_col.bgra' : 'a_col';
    const specExpr = (bgraMask & (1 << 3)) ? 'a_spec.bgra' : 'a_spec';
    if (isRhw) {
      return `#version 300 es
precision highp float;
layout(location=0) in vec4 a_pos;
layout(location=2) in vec4 a_col;
layout(location=4) in vec4 a_uv0;
uniform vec2 u_screenSize;
uniform float u_flipY;
out vec4 v_color0; out vec4 v_color1;
out vec4 v_tex0; out vec4 v_tex1; out vec4 v_tex2; out vec4 v_tex3;
out vec4 v_tex4; out vec4 v_tex5; out vec4 v_tex6; out vec4 v_tex7;
out float v_fog;
void main() {
  float x = (a_pos.x / max(u_screenSize.x, 1.0)) * 2.0 - 1.0;
  float y = (1.0 - (a_pos.y / max(u_screenSize.y, 1.0)) * 2.0) * u_flipY;
  gl_Position = vec4(x, y, a_pos.z * 2.0 - 1.0, 1.0);
  v_color0 = ${colExpr}; v_color1 = vec4(0.0);
  v_tex0 = a_uv0; v_tex1 = vec4(0.0); v_tex2 = vec4(0.0); v_tex3 = vec4(0.0);
  v_tex4 = vec4(0.0); v_tex5 = vec4(0.0); v_tex6 = vec4(0.0); v_tex7 = vec4(0.0);
  v_fog = 1.0;
}`;
    }
    return `#version 300 es
precision highp float;
layout(location=0) in vec4 a_pos;
layout(location=2) in vec4 a_col;
layout(location=3) in vec4 a_spec;
layout(location=4) in vec4 a_uv0;
layout(location=5) in vec4 a_uv1;
layout(location=6) in vec4 a_uv2;
layout(location=7) in vec4 a_uv3;
uniform mat4 u_wvp;
uniform float u_flipY;
out vec4 v_color0; out vec4 v_color1;
out vec4 v_tex0; out vec4 v_tex1; out vec4 v_tex2; out vec4 v_tex3;
out vec4 v_tex4; out vec4 v_tex5; out vec4 v_tex6; out vec4 v_tex7;
out float v_fog;
void main() {
  vec4 p = u_wvp * vec4(a_pos.xyz, 1.0);
  p.z = p.z * 2.0 - p.w;
  p.y *= u_flipY;
  gl_Position = p;
  v_color0 = ${colExpr}; v_color1 = ${specExpr};
  v_tex0 = a_uv0; v_tex1 = a_uv1; v_tex2 = a_uv2; v_tex3 = a_uv3;
  v_tex4 = vec4(0.0); v_tex5 = vec4(0.0); v_tex6 = vec4(0.0); v_tex7 = vec4(0.0);
  v_fog = 1.0;
}`;
  }

  _getFfpTssConfig(dev) {
    const tss = dev.texStageStates;
    const stages = [];
    for (let i = 0; i < 4; i++) {
      const b = i << 5;
      const defCop = i === 0 ? (dev.textures[0] ? 4 : 2) : 1; // MODULATE / SELECTARG1 / DISABLE
      const rawCop = tss[b | 1];
      const cop = rawCop !== 0xFFFFFFFF ? rawCop : defCop;
      if (cop === 1) break; // D3DTOP_DISABLE
      const hasTex = !!(dev.textures[i]);
      const rCa1 = tss[b | 2], rCa2 = tss[b | 3], rAop = tss[b | 4], rAa1 = tss[b | 5], rAa2 = tss[b | 6], rTci = tss[b | 11];
      const ca1 = rCa1 !== 0xFFFFFFFF ? rCa1 : (hasTex ? 2 : 0);
      const ca2 = rCa2 !== 0xFFFFFFFF ? rCa2 : 1;
      const aop = rAop !== 0xFFFFFFFF ? rAop : (i === 0 ? (hasTex ? 2 : 3) : 1);
      const aa1 = rAa1 !== 0xFFFFFFFF ? rAa1 : (hasTex ? 2 : 0);
      const aa2 = rAa2 !== 0xFFFFFFFF ? rAa2 : 1;
      const tci = rTci !== 0xFFFFFFFF ? (rTci & 7) : i;
      stages.push({ i, hasTex, cop, ca1, ca2, aop, aa1, aa2, tci });
    }
    const key = stages.map(s => `${s.i}:${s.hasTex?1:0}:${s.cop}:${s.ca1}:${s.ca2}:${s.aop}:${s.aa1}:${s.aa2}:${s.tci}`).join('|') || 'none';
    return { stages, key };
  }

  _getFfpPsSource(ffpCfg, alphaMode) {
    const argExpr = (arg, stage, isAlpha) => {
      const base = arg & 0x0F;
      let e = 'cur';
      if (base === 0) e = 'v_color0';
      else if (base === 1) e = 'cur';
      else if (base === 2) e = stage.hasTex ? `t${stage.i}` : 'vec4(1.0)';
      else if (base === 3) e = 'u_tfactor';
      else if (base === 4) e = 'v_color1';
      if (arg & 0x20) e = `vec4((${e}).a)`; // D3DTA_ALPHAREPLICATE
      if (arg & 0x10) e = `(vec4(1.0) - (${e}))`; // D3DTA_COMPLEMENT
      return isAlpha ? `(${e}).a` : `(${e}).rgb`;
    };
    const opExpr = (op, a1, a2, texA, isAlpha) => {
      switch (op) {
        case 2: return a1; // SELECTARG1
        case 3: return a2; // SELECTARG2
        case 4: return `(${a1} * ${a2})`; // MODULATE
        case 5: return `clamp(${a1} * ${a2} * 2.0, 0.0, 1.0)`; // MODULATE2X
        case 6: return `clamp(${a1} * ${a2} * 4.0, 0.0, 1.0)`; // MODULATE4X
        case 7: return `clamp(${a1} + ${a2}, 0.0, 1.0)`; // ADD
        case 8: return `clamp(${a1} + ${a2} - 0.5, 0.0, 1.0)`; // ADDSIGNED
        case 9: return `clamp((${a1} + ${a2} - 0.5) * 2.0, 0.0, 1.0)`; // ADDSIGNED2X
        case 10: return `max(${a1} - ${a2}, 0.0)`; // SUBTRACT
        case 12: return `mix(${a2}, ${a1}, v_color0.a)`; // BLENDDIFFUSEALPHA
        case 13: return `mix(${a2}, ${a1}, ${texA})`; // BLENDTEXTUREALPHA
        case 14: return `mix(${a2}, ${a1}, u_tfactor.a)`; // BLENDFACTORALPHA
        case 16: return `mix(${a2}, ${a1}, cur.a)`; // BLENDCURRENTALPHA
        default: return isAlpha ? 'cur.a' : `(${a1} * ${a2})`;
      }
    };
    const samplerDecls = [];
    const body = ['  vec4 cur = v_color0;'];
    const samplers = [];
    for (const st of ffpCfg.stages) {
      if (st.hasTex) {
        samplerDecls.push(`uniform sampler2D u_samp${st.i};`);
        samplers.push([st.i, '2D']);
        body.push(`  vec4 t${st.i} = texture(u_samp${st.i}, v_tex${st.tci}.xy);`);
      }
      const c1 = argExpr(st.ca1, st, false), c2 = argExpr(st.ca2, st, false);
      const texA = st.hasTex ? `t${st.i}.a` : '1.0';
      body.push(`  vec3 c_${st.i} = ${opExpr(st.cop, c1, c2, texA, false)};`);
      if (st.aop !== 1) {
        const a1 = argExpr(st.aa1, st, true), a2 = argExpr(st.aa2, st, true);
        body.push(`  float a_${st.i} = ${opExpr(st.aop, a1, a2, texA, true)};`);
        body.push(`  cur = vec4(c_${st.i}, a_${st.i});`);
      } else {
        body.push(`  cur.rgb = c_${st.i};`);
      }
    }
    body.push('  fragColor = cur;');
    const aDisc = alphaDiscardGlsl(alphaMode);
    if (aDisc) body.push(`  ${aDisc}`);
    body.push('  if (u_fogColor.a > 0.5) fragColor.rgb = mix(u_fogColor.rgb, fragColor.rgb, clamp(v_fog, 0.0, 1.0));');
    const glsl = `#version 300 es
precision highp float;
${samplerDecls.join('\n')}
uniform float u_alphaRef;
uniform vec4 u_tfactor;
uniform vec4 u_fogColor;
in vec4 v_color0; in vec4 v_color1;
in vec4 v_tex0; in vec4 v_tex1; in vec4 v_tex2; in vec4 v_tex3;
in vec4 v_tex4; in vec4 v_tex5; in vec4 v_tex6; in vec4 v_tex7;
in float v_fog;
out vec4 fragColor;
void main() {
${body.join('\n')}
}`;
    return { glsl, samplers };
  }

  // Kick off background GPU shader compilation as soon as CreateVertexShader/CreatePixelShader runs
  // (avoids synchronous 1+ second shader-compile stalls on the first rendered frame of a track!)
  precompileShader(kind, obj) {
    if (!obj || !obj.tokens) return;
    const key = kind + obj.id;
    let info = this.compiledShaders.get(key);
    if (!info) {
      info = compileDx9ShaderToGlsl(obj.tokens);
      this.compiledShaders.set(key, info);
    }
    if (!info || !info.glsl) return;
    const gl = this.gl;
    const type = kind === 'v' ? gl.VERTEX_SHADER : gl.FRAGMENT_SHADER;
    this._getOrCompileShaderAsync(type, info.glsl);
  }

  _getOrCompileShaderAsync(type, src) {
    const cacheKey = `${type}:${src}`;
    const existing = this._glShaderCache.get(cacheKey);
    if (existing) return existing;
    const gl = this.gl;
    const sh = gl.createShader(type);
    gl.shaderSource(sh, src);
    gl.compileShader(sh);
    this._glShaderCache.set(cacheKey, sh);
    return sh;
  }

  _compileShaderStage(type, src) {
    const gl = this.gl;
    const sh = gl.createShader(type);
    gl.shaderSource(sh, src);
    gl.compileShader(sh);
    if (!gl.getShaderParameter(sh, gl.COMPILE_STATUS)) {
      this.stats.shaderErrors++;
      if (this.stats.shaderErrors <= 10) {
        console.warn('[WebGL2] Shader compile error:', gl.getShaderInfoLog(sh), '\n', src.slice(0, 800));
      }
      gl.deleteShader(sh);
      return null;
    }
    return sh;
  }

  _getProgram(dev, isRhw, bgraMask, shadowMask = 0) {
    const st = this._st;
    const vsPtr = dev.vsPtr;
    const psPtr = dev.psPtr;
    const rawAF = dev.renderStates[25] || 8;
    const alphaMode = (dev.renderStates[15] !== 0 && rawAF >= 1 && rawAF <= 7) ? rawAF : 0;
    // Ultra-fast 1-entry hit cache for programmable shaders (zero allocations!)
    if (vsPtr && psPtr && st.lastVsPtr === vsPtr && st.lastPsPtr === psPtr &&
        st.lastAlphaMode === alphaMode && st.lastBgraMask === bgraMask && st.lastShadowMask === shadowMask) {
      return st.lastRec;
    }
    const com = this.runtime.com;
    const vsObj = vsPtr ? com.get(vsPtr) : null;
    const psObj = psPtr ? com.get(psPtr) : null;
    let intKey = -1;
    let key = '';
    if (vsObj && psObj) {
      if (shadowMask === 0 && (bgraMask & ~4) === 0) {
        const bgraBit = (bgraMask & 4) ? 1 : 0;
        intKey = (vsObj.id << 16) | (psObj.id << 4) | (alphaMode << 1) | bgraBit;
        const cached = this.progIntCache.get(intKey);
        if (cached !== undefined) {
          st.lastVsPtr = vsPtr; st.lastPsPtr = psPtr; st.lastAlphaMode = alphaMode;
          st.lastBgraMask = bgraMask; st.lastShadowMask = shadowMask; st.lastRec = cached;
          return cached;
        }
      }
      key = `${vsObj.id}_${psObj.id}_${alphaMode}_${bgraMask}_${shadowMask}`;
    } else {
      const ffpCfg = psObj ? null : this._getFfpTssConfig(dev);
      key = `${vsObj ? vsObj.id : (isRhw ? 'ffpR' : 'ffp3')}_${psObj ? psObj.id : ('ffp_' + ffpCfg.key)}_${alphaMode}_${bgraMask}_${shadowMask}`;
      if (this.programs.has(key)) return this.programs.get(key);
      this._pendingFfpCfg = ffpCfg;
    }
    if (this.programs.has(key)) {
      const rec = this.programs.get(key);
      if (intKey >= 0) this.progIntCache.set(intKey, rec);
      if (vsObj && psObj) {
        st.lastVsPtr = vsPtr; st.lastPsPtr = psPtr; st.lastAlphaMode = alphaMode;
        st.lastBgraMask = bgraMask; st.lastShadowMask = shadowMask; st.lastRec = rec;
      }
      return rec;
    }
    const ffpCfg = psObj ? null : (this._pendingFfpCfg || this._getFfpTssConfig(dev));

    const gl = this.gl;
    let vsSrc, psSrc, samplers = [];
    let vcCount = 0, pcCount = 0;

    if (vsObj) {
      let info = this.compiledShaders.get('v' + vsObj.id);
      if (!info) { info = compileDx9ShaderToGlsl(vsObj.tokens); this.compiledShaders.set('v' + vsObj.id, info); }
      vsSrc = info ? info.glsl : this._getFfpVsSource(isRhw, bgraMask);
      vcCount = info ? (info.constCount || 0) : 0;
      if (bgraMask !== 0 && info) {
        // Swizzle ANY D3DCOLOR attribute location (COLOR0, COLOR1, packed NORMAL/TANGENT, etc.) from BGRA -> RGBA!
        vsSrc = vsSrc.replace(/v_in_(\d+)/g, (m, n) => {
          const entry = info.inputs.find(([rn]) => rn === Number(n));
          return (entry && (bgraMask & (1 << entry[1].loc))) ? `${m}.bgra` : m;
        });
        // Restore layout declaration name
        vsSrc = vsSrc.replace(/in vec4 (v_in_\d+)\.bgra;/g, 'in vec4 $1;');
      }
    } else {
      vsSrc = this._getFfpVsSource(isRhw, bgraMask);
    }

    if (psObj) {
      const psKey = shadowMask ? `p${psObj.id}_s${shadowMask}` : `p${psObj.id}`;
      let info = this.compiledShaders.get(psKey);
      if (!info) { info = compileDx9ShaderToGlsl(psObj.tokens, shadowMask); this.compiledShaders.set(psKey, info); }
      if (info) {
        psSrc = info.glsl;
        samplers = info.samplers;
        pcCount = info.constCount || 0;
        if (alphaMode > 0) {
          const aDisc = alphaDiscardGlsl(alphaMode);
          psSrc = psSrc
            .replace('out vec4 fragColor;', 'uniform float u_alphaRef;\nout vec4 fragColor;')
            .replace(/fragColor = (oC0|r0);/, `fragColor = $1;\n  ${aDisc}`);
        }
      } else {
        const fb = this._getFfpPsSource(this._getFfpTssConfig(dev), alphaMode);
        psSrc = fb.glsl; samplers = fb.samplers;
      }
    } else {
      const ffp = this._getFfpPsSource(ffpCfg, alphaMode);
      psSrc = ffp.glsl;
      samplers = ffp.samplers;
    }

    // Reuse cached / asynchronously precompiled WebGLShader objects (zero synchronous COMPILE_STATUS stall!)
    let vs = this._getOrCompileShaderAsync(gl.VERTEX_SHADER, vsSrc);
    let ps = this._getOrCompileShaderAsync(gl.FRAGMENT_SHADER, psSrc);

    let prog = gl.createProgram();
    gl.attachShader(prog, vs);
    gl.attachShader(prog, ps);
    gl.linkProgram(prog);
    if (!gl.getProgramParameter(prog, gl.LINK_STATUS)) {
      // Slow fallback path: check which stage failed and fall back to FFP cleanly
      if (!gl.getShaderParameter(vs, gl.COMPILE_STATUS)) {
        this.stats.shaderErrors++;
        if (this.stats.shaderErrors <= 10) console.warn('[WebGL2] VS compile error:', gl.getShaderInfoLog(vs));
        vs = this._compileShaderStage(gl.VERTEX_SHADER, this._getFfpVsSource(isRhw, bgraMask));
        vcCount = 0;
      }
      if (!gl.getShaderParameter(ps, gl.COMPILE_STATUS)) {
        this.stats.shaderErrors++;
        if (this.stats.shaderErrors <= 10) console.warn('[WebGL2] PS compile error:', gl.getShaderInfoLog(ps));
        const fb = this._getFfpPsSource(ffpCfg || this._getFfpTssConfig(dev), alphaMode);
        ps = this._compileShaderStage(gl.FRAGMENT_SHADER, fb.glsl);
        samplers = fb.samplers;
        pcCount = 0;
      }
      gl.deleteProgram(prog);
      prog = gl.createProgram();
      gl.attachShader(prog, vs);
      gl.attachShader(prog, ps);
      gl.linkProgram(prog);
      if (!gl.getProgramParameter(prog, gl.LINK_STATUS)) {
        console.warn('[WebGL2] Link error:', gl.getProgramInfoLog(prog));
        this.programs.set(key, null);
        return null;
      }
    }
    const boundSamplers = [];
    gl.useProgram(prog);
    this._st.prog = prog;
    for (const [sn, kind] of samplers) {
      const loc = gl.getUniformLocation(prog, `u_samp${sn}`);
      if (loc !== null) {
        // Bind sampler unit ONCE at link time (never per draw!)
        gl.uniform1i(loc, sn);
        boundSamplers.push({ sn, kind, isShadow: (shadowMask & (1 << sn)) !== 0 });
      }
    }
    const rec = {
      prog,
      vcCount,
      pcCount,
      uVc: vcCount > 0 ? gl.getUniformLocation(prog, 'u_vc') : null,
      uPc: pcCount > 0 ? gl.getUniformLocation(prog, 'u_pc') : null,
      uVbc: gl.getUniformLocation(prog, 'u_vbc'),
      uPbc: gl.getUniformLocation(prog, 'u_pbc'),
      uVic: gl.getUniformLocation(prog, 'u_vic'),
      uPic: gl.getUniformLocation(prog, 'u_pic'),
      uTfactor: gl.getUniformLocation(prog, 'u_tfactor'),
      uWvp: gl.getUniformLocation(prog, 'u_wvp'),
      uScreen: gl.getUniformLocation(prog, 'u_screenSize'),
      uAlphaRef: gl.getUniformLocation(prog, 'u_alphaRef'),
      uFlipY: gl.getUniformLocation(prog, 'u_flipY'),
      uFogColor: gl.getUniformLocation(prog, 'u_fogColor'),
      uRtParams: gl.getUniformLocation(prog, 'u_rtParams'),
      samplers: boundSamplers,
      lastVsConstVer: -1,
      lastPsConstVer: -1,
      lastVsConstBVer: -1,
      lastVsConstIVer: -1,
      lastPsConstIVer: -1,
      lastPsConstBVer: -1,
      lastTfactor: -1,
      lastAlphaRef: -1,
      lastFlipY: 0,
      lastFogKey: -1,
      lastScreenW: -1,
      lastScreenH: -1,
      lastRtW: -1,
      lastRtH: -1,
      lastRtFlip: -1,
    };
    this.programs.set(key, rec);
    if (intKey >= 0) this.progIntCache.set(intKey, rec);
    if (vsObj && psObj) {
      st.lastVsPtr = vsPtr; st.lastPsPtr = psPtr; st.lastAlphaMode = alphaMode;
      st.lastBgraMask = bgraMask; st.lastShadowMask = shadowMask; st.lastRec = rec;
    }
    this.stats.compiledPrograms++;
    return rec;
  }

  _applyStateAndProgram(dev, isRhw, bgraMask) {
    const gl = this.gl;
    const st = this._st;
    const dirty = dev.sharedU32[13];
    if (dirty !== 0) dev.sharedU32[13] = 0;

    let rt = st.curRt;
    let rtChanged = false;
    if ((dirty & 64) !== 0 || !rt) {
      rt = this._bindRenderTarget(dev);
      if (st.curRt !== rt) rtChanged = true;
      st.curRt = rt;
      const wantFrontFace = rt.isFlipped ? gl.CCW : gl.CW;
      if (st.frontFace !== wantFrontFace) {
        gl.frontFace(wantFrontFace);
        st.frontFace = wantFrontFace;
      }
      const vpU32 = dev.viewportU32;
      const vpF32 = dev.viewportF32;
      const vx = vpU32[0], vTop = vpU32[1], vw = vpU32[2], vh = vpU32[3];
      const vy = rt.isFlipped ? vTop : Math.max(0, rt.height - vTop - vh);
      if (st.vpX !== vx || st.vpY !== vy || st.vpW !== vw || st.vpH !== vh) {
        gl.viewport(vx, vy, vw, vh);
        st.vpX = vx; st.vpY = vy; st.vpW = vw; st.vpH = vh;
      }
      const dMin = vpF32[4], dMax = vpF32[5];
      if (st.depthMin !== dMin || st.depthMax !== dMax) {
        gl.depthRange(dMin, dMax);
        st.depthMin = dMin; st.depthMax = dMax;
      }
    }

    const rs = dev.renderStates;
    if ((dirty & 1) !== 0 || rtChanged) {
      // Depth
      const zEn = rs[7] !== 0 ? 1 : 0;
      if (st.depthTest !== zEn) {
        if (zEn) gl.enable(gl.DEPTH_TEST); else gl.disable(gl.DEPTH_TEST);
        st.depthTest = zEn;
      }
      if (zEn) {
        const df = d3dCmpToGL(gl, rs[23] || 4);
        if (st.depthFunc !== df) { gl.depthFunc(df); st.depthFunc = df; }
      }
      const zWrite = rs[14] !== 0 ? 1 : 0;
      if (st.depthMask !== zWrite) { gl.depthMask(zWrite !== 0); st.depthMask = zWrite; }

      // Depth bias (D3DRS_SLOPESCALEDEPTHBIAS=175, D3DRS_DEPTHBIAS=195) — prevents decal Z-fighting & shadow acne!
      const rawSlope = rs[175] >>> 0;
      const rawBias = rs[195] >>> 0;
      const slopeF = (rawSlope === 0 || rawSlope === 0x80000000) ? 0 : u32ToF32(rawSlope);
      const biasF = (rawBias === 0 || rawBias === 0x80000000) ? 0 : u32ToF32(rawBias);
      const poEn = (slopeF !== 0 || biasF !== 0) ? 1 : 0;
      if (st.polyOffset !== poEn) {
        if (poEn) gl.enable(gl.POLYGON_OFFSET_FILL); else gl.disable(gl.POLYGON_OFFSET_FILL);
        st.polyOffset = poEn;
      }
      if (poEn) {
        const units = biasF * 16777215.0;
        if (st.polyFactor !== slopeF || st.polyUnits !== units) {
          gl.polygonOffset(slopeF, units);
          st.polyFactor = slopeF; st.polyUnits = units;
        }
      }

      // Cull
      const cull = rs[22] || 3;
      if (cull === 1) {
        if (st.cullEnabled !== 0) { gl.disable(gl.CULL_FACE); st.cullEnabled = 0; }
      } else {
        if (st.cullEnabled !== 1) { gl.enable(gl.CULL_FACE); st.cullEnabled = 1; }
        const cf = cull === 2 ? gl.FRONT : gl.BACK;
        if (st.cullFace !== cf) { gl.cullFace(cf); st.cullFace = cf; }
      }

      // Alpha blend (including BLENDOP, SEPARATEALPHABLENDENABLE, BLENDFACTOR, BOTHSRCALPHA)
      const blEn = rs[27] !== 0 ? 1 : 0;
      if (st.blendEnabled !== blEn) {
        if (blEn) gl.enable(gl.BLEND); else gl.disable(gl.BLEND);
        st.blendEnabled = blEn;
      }
      if (blEn) {
        const rSrc = rs[19] || 2;
        const rDst = rs[20] || 1;
        let sb, db;
        if (rSrc === 12) { sb = gl.SRC_ALPHA; db = gl.ONE_MINUS_SRC_ALPHA; }
        else if (rSrc === 13) { sb = gl.ONE_MINUS_SRC_ALPHA; db = gl.SRC_ALPHA; }
        else { sb = d3dBlendToGL(gl, rSrc); db = d3dBlendToGL(gl, rDst); }
        const sepA = rs[206] !== 0;
        const sba = sepA ? d3dBlendToGL(gl, rs[207] || 2) : sb;
        const dba = sepA ? d3dBlendToGL(gl, rs[208] || 1) : db;
        if (st.srcBlend !== sb || st.dstBlend !== db || st.srcBlendAlpha !== sba || st.dstBlendAlpha !== dba) {
          gl.blendFuncSeparate(sb, db, sba, dba);
          st.srcBlend = sb; st.dstBlend = db; st.srcBlendAlpha = sba; st.dstBlendAlpha = dba;
        }
        const eqRgb = d3dBlendOpToGL(gl, rs[171] || 1);
        const eqAlpha = sepA ? d3dBlendOpToGL(gl, rs[209] || 1) : eqRgb;
        if (st.blendEqRgb !== eqRgb || st.blendEqAlpha !== eqAlpha) {
          gl.blendEquationSeparate(eqRgb, eqAlpha);
          st.blendEqRgb = eqRgb; st.blendEqAlpha = eqAlpha;
        }
        if (rSrc === 14 || rSrc === 15 || rDst === 14 || rDst === 15) {
          const bf = rs[193] >>> 0;
          if (st.blendFactor !== bf) {
            gl.blendColor(((bf >>> 16) & 0xFF) / 255, ((bf >>> 8) & 0xFF) / 255, (bf & 0xFF) / 255, ((bf >>> 24) & 0xFF) / 255);
            st.blendFactor = bf;
          }
        }
      }

      // Stencil test (D3DRS_STENCILENABLE=52..59)
      const stEn = rs[52] !== 0 ? 1 : 0;
      if (st.stencilEnabled !== stEn) {
        if (stEn) gl.enable(gl.STENCIL_TEST); else gl.disable(gl.STENCIL_TEST);
        st.stencilEnabled = stEn;
      }
      if (stEn) {
        const sFunc = d3dCmpToGL(gl, rs[56] || 8);
        const sRef = rs[57] & 0xFF;
        const sMask = rs[58] & 0xFF;
        if (st.stencilFunc !== sFunc || st.stencilRef !== sRef || st.stencilMask !== sMask) {
          gl.stencilFunc(sFunc, sRef, sMask);
          st.stencilFunc = sFunc; st.stencilRef = sRef; st.stencilMask = sMask;
        }
        const sFail = d3dStencilOpToGL(gl, rs[53] || 1);
        const sZFail = d3dStencilOpToGL(gl, rs[54] || 1);
        const sPass = d3dStencilOpToGL(gl, rs[55] || 1);
        if (st.stencilFail !== sFail || st.stencilZFail !== sZFail || st.stencilPass !== sPass) {
          gl.stencilOp(sFail, sZFail, sPass);
          st.stencilFail = sFail; st.stencilZFail = sZFail; st.stencilPass = sPass;
        }
        const sWMask = rs[59] & 0xFF;
        if (st.stencilWriteMask !== sWMask) {
          gl.stencilMask(sWMask);
          st.stencilWriteMask = sWMask;
        }
      }

      // Scissor (flipped Y for offscreen RTs!)
      const scEn = rs[174] !== 0 ? 1 : 0;
      if (st.scissorEnabled !== scEn) {
        if (scEn) gl.enable(gl.SCISSOR_TEST); else gl.disable(gl.SCISSOR_TEST);
        st.scissorEnabled = scEn;
      }
      if (scEn) {
        const sc = dev.scissorRect;
        const sx = sc.l;
        const sy = rt.isFlipped ? sc.t : Math.max(0, rt.height - sc.b);
        const sw = Math.max(0, sc.r - sc.l), sh = Math.max(0, sc.b - sc.t);
        if (st.scX !== sx || st.scY !== sy || st.scW !== sw || st.scH !== sh) {
          gl.scissor(sx, sy, sw, sh);
          st.scX = sx; st.scY = sy; st.scW = sw; st.scH = sh;
        }
      }

      // Color write mask
      const cw = rs[168] & 0xF;
      if (st.colorMask !== cw) {
        gl.colorMask((cw & 1) !== 0, (cw & 2) !== 0, (cw & 4) !== 0, (cw & 8) !== 0);
        st.colorMask = cw;
      }
    }

    // Check if any bound sampler holds a hardware depth-stencil shadow texture (D24S8 / D16)
    let shadowMask = st.lastShadowMask >= 0 ? st.lastShadowMask : 0;
    if ((dirty & 16) !== 0 || st.lastShadowMask < 0) {
      shadowMask = 0;
      const com = this.runtime.com;
      const devTex = dev.textures;
      for (let i = 0; i < 8; i++) {
        const tp = devTex[i];
        if (tp) {
          const to = com.get(tp);
          if (to && ((to.usage & 2) || isDepthFormat(to.format))) shadowMask |= (1 << i);
        }
      }
    }

    let rec = st.curRec;
    let progChanged = false;
    if ((dirty & 2) !== 0 || !rec || st.curRhw !== isRhw || st.curBgraMask !== bgraMask ||
        st.lastShadowMask !== shadowMask || (!dev.psPtr && (dirty & 16) !== 0)) {
      const prevProg = st.prog;
      rec = this._getProgram(dev, isRhw, bgraMask, shadowMask);
      if (!rec) { st.curRec = null; return null; }
      st.curRec = rec;
      st.curRhw = isRhw;
      st.curBgraMask = bgraMask;
      st.lastShadowMask = shadowMask;
      if (st.prog !== rec.prog) {
        gl.useProgram(rec.prog);
        st.prog = rec.prog;
      }
      if (prevProg !== rec.prog) {
        progChanged = true;
      }
    }

    // Offscreen RT Y-flip uniform (u_flipY = -1.0 for offscreen texture/cubemap FBOs, +1.0 for backFbo)
    if (rec.uFlipY) {
      const fy = rt.isFlipped ? -1.0 : 1.0;
      if (progChanged || rec.lastFlipY !== fy) {
        gl.uniform1f(rec.uFlipY, fy);
        rec.lastFlipY = fy;
      }
    }
    if (rec.uRtParams) {
      const rf = rt.isFlipped ? 1 : 0;
      if (progChanged || rec.lastRtW !== rt.width || rec.lastRtH !== rt.height || rec.lastRtFlip !== rf) {
        gl.uniform4f(rec.uRtParams, rt.width, rt.height, rf, 0.0);
        rec.lastRtW = rt.width; rec.lastRtH = rt.height; rec.lastRtFlip = rf;
      }
    }

    // Tightly-sized, dirty-gated & version-gated shader uniform uploads
    if (rec.uVc && (progChanged || (dirty & 4) !== 0)) {
      const v = dev.vsConstVer;
      if (rec.lastVsConstVer !== v) {
        gl.uniform4fv(rec.uVc, this._getVsConstView(dev, rec.vcCount));
        rec.lastVsConstVer = v;
      }
    }
    if (rec.uPc && (progChanged || (dirty & 8) !== 0)) {
      const v = dev.psConstVer;
      if (rec.lastPsConstVer !== v) {
        gl.uniform4fv(rec.uPc, this._getPsConstView(dev, rec.pcCount));
        rec.lastPsConstVer = v;
      }
    }
    if (progChanged || (dirty & 256) !== 0) {
      if (rec.uVbc && rec.lastVsConstBVer !== dev.vsConstBVer) {
        gl.uniform1iv(rec.uVbc, dev.vsConstB);
        rec.lastVsConstBVer = dev.vsConstBVer;
      }
      if (rec.uPbc && rec.lastPsConstBVer !== dev.psConstBVer) {
        gl.uniform1iv(rec.uPbc, dev.psConstB);
        rec.lastPsConstBVer = dev.psConstBVer;
      }
      if (rec.uVic && dev.vsConstI && rec.lastVsConstIVer !== dev.vsConstIVer) {
        gl.uniform4iv(rec.uVic, dev.vsConstI);
        rec.lastVsConstIVer = dev.vsConstIVer;
      }
      if (rec.uPic && dev.psConstI && rec.lastPsConstIVer !== dev.psConstIVer) {
        gl.uniform4iv(rec.uPic, dev.psConstI);
        rec.lastPsConstIVer = dev.psConstIVer;
      }
      if (rec.uWvp) {
        const mask = dev.transformSetMask;
        const w = (mask & 4) ? dev._matWorld : IDENTITY_MAT4;
        const v = (mask & 1) ? dev._matView : IDENTITY_MAT4;
        const p = (mask & 2) ? dev._matProj : IDENTITY_MAT4;
        gl.uniformMatrix4fv(rec.uWvp, false, mulMat4(mulMat4(w, v), p));
      }
    }
    if (progChanged || (dirty & 1) !== 0) {
      if (rec.uTfactor) {
        const tf = rs[60] >>> 0;
        if (rec.lastTfactor !== tf) {
          gl.uniform4f(rec.uTfactor, ((tf >>> 16) & 0xFF) / 255, ((tf >>> 8) & 0xFF) / 255, (tf & 0xFF) / 255, ((tf >>> 24) & 0xFF) / 255);
          rec.lastTfactor = tf;
        }
      }
      if (rec.uAlphaRef) {
        const ar = rs[24] & 0xFF;
        if (rec.lastAlphaRef !== ar) {
          gl.uniform1f(rec.uAlphaRef, ar / 255.0);
          rec.lastAlphaRef = ar;
        }
      }
      if (rec.uFogColor) {
        const fogEn = rs[28] !== 0 ? 1 : 0;
        const fc = rs[34] >>> 0;
        const fogKey = (fc & 0x00FFFFFF) | (fogEn << 24);
        if (rec.lastFogKey !== fogKey) {
          gl.uniform4f(rec.uFogColor, ((fc >>> 16) & 0xFF) / 255, ((fc >>> 8) & 0xFF) / 255, (fc & 0xFF) / 255, fogEn ? 1.0 : 0.0);
          rec.lastFogKey = fogKey;
        }
      }
    }
    if (rec.uScreen && (rec.lastScreenW !== rt.width || rec.lastScreenH !== rt.height)) {
      gl.uniform2f(rec.uScreen, rt.width, rt.height);
      rec.lastScreenW = rt.width; rec.lastScreenH = rt.height;
    }

    // Bind textures & per-sampler WebGLSampler objects (honoring POINT / LINEAR / ANISO / MIPFILTER / WRAP!)
    if (progChanged || (dirty & (16 | 32)) !== 0) {
      const com = this.runtime.com;
      const ss = dev.samplerStates;
      const devTex = dev.textures;
      const samplers = rec.samplers;
      for (let i = 0; i < samplers.length; i++) {
        const s = samplers[i];
        const sn = s.sn;
        const texPtr = devTex[sn];
        const texObj = texPtr ? com.get(texPtr) : null;
        const sb = sn << 4;
        if (s.kind === 'CUBE') {
          if (texObj && texObj._iface === 'IDirect3DCubeTexture9') {
            if (texObj.dirty || !texObj.glTex) this.uploadCubeTexture(texObj);
            this._bindTexCube(sn, texObj.glTex);
            const magF = ss[sb | 5] || 2;
            const minF = ss[sb | 6] || 2;
            const mipF = ss[sb | 7] || 2;
            this._bindSampler(sn, this._getSampler(3, 3, 3, magF, minF, mipF, !!texObj._hasMips, texObj._filterable !== false, 1));
          } else {
            this._bindTexCube(sn, this.whiteCube);
            this._bindSampler(sn, null);
          }
        } else {
          if (texObj && texObj._iface === 'IDirect3DTexture9') {
            if (texObj.dirty || !texObj.glTex) this.uploadTexture(texObj);
            if (texObj._needsAutogenMip && texObj.glTex) {
              this.generateMipmaps(texObj);
            }
            this._bindTex2D(sn, texObj.glTex);
            if (texObj._isDepthTex) {
              // Depth shadow map keeps COMPARE_REF_TO_TEXTURE on the texture itself
              this._bindSampler(sn, null);
            } else {
              const addrU = ss[sb | 1] || 1;
              const addrV = ss[sb | 2] || 1;
              const magF = ss[sb | 5] || 2;
              const minF = ss[sb | 6] || 2;
              const mipF = ss[sb | 7] || 2;
              const aniso = minF === 3 ? (ss[sb | 10] || this.maxAniso) : ((texObj.usage & 1) ? 1 : this.maxAniso);
              this._bindSampler(sn, this._getSampler(addrU, addrV, 1, magF, minF, mipF, !!texObj._hasMips, texObj._filterable !== false, aniso));
            }
          } else {
            this._bindTex2D(sn, this.whiteTex);
            this._bindSampler(sn, null);
          }
        }
      }
    }
    return rec;
  }

  _emitAttribPtr(gl, el, loc, stride, baseOff) {
    switch (el.type) {
      case 0: gl.vertexAttribPointer(loc, 1, gl.FLOAT, false, stride, baseOff); break;
      case 1: gl.vertexAttribPointer(loc, 2, gl.FLOAT, false, stride, baseOff); break;
      case 2: gl.vertexAttribPointer(loc, 3, gl.FLOAT, false, stride, baseOff); break;
      case 3: gl.vertexAttribPointer(loc, 4, gl.FLOAT, false, stride, baseOff); break;
      case 4: gl.vertexAttribPointer(loc, 4, gl.UNSIGNED_BYTE, true, stride, baseOff); break; // D3DCOLOR
      case 5: gl.vertexAttribPointer(loc, 4, gl.UNSIGNED_BYTE, false, stride, baseOff); break; // UBYTE4
      case 6: gl.vertexAttribPointer(loc, 2, gl.SHORT, false, stride, baseOff); break;
      case 7: gl.vertexAttribPointer(loc, 4, gl.SHORT, false, stride, baseOff); break;
      case 8: gl.vertexAttribPointer(loc, 4, gl.UNSIGNED_BYTE, true, stride, baseOff); break;
      case 9: gl.vertexAttribPointer(loc, 2, gl.SHORT, true, stride, baseOff); break;
      case 10: gl.vertexAttribPointer(loc, 4, gl.SHORT, true, stride, baseOff); break;
      case 11: gl.vertexAttribPointer(loc, 2, gl.UNSIGNED_SHORT, true, stride, baseOff); break;
      case 12: gl.vertexAttribPointer(loc, 4, gl.UNSIGNED_SHORT, true, stride, baseOff); break;
      case 13: gl.vertexAttribPointer(loc, 4, gl.UNSIGNED_INT_2_10_10_10_REV, false, stride, baseOff); break; // UDEC3
      case 14: gl.vertexAttribPointer(loc, 4, gl.INT_2_10_10_10_REV, true, stride, baseOff); break; // DEC3N
      case 15: gl.vertexAttribPointer(loc, 2, gl.HALF_FLOAT, false, stride, baseOff); break;
      case 16: gl.vertexAttribPointer(loc, 4, gl.HALF_FLOAT, false, stride, baseOff); break;
      default: gl.vertexAttribPointer(loc, 4, gl.FLOAT, false, stride, baseOff); break;
    }
  }

  _bindVertexLayout(dev, baseVertex = 0, upBuf = null, upStride = 0, ibObj = null) {
    const gl = this.gl;
    const com = this.runtime.com;
    const st = this._st;
    let elements = null;
    let fvfStride = 0;
    const vdeclPtr = dev.vdeclPtr;
    const fvf = dev.fvf;
    let isSingleStream0 = true;
    if (vdeclPtr) {
      let decl = st.lastVdeclPtr === vdeclPtr ? st.lastVdeclObj : null;
      if (!decl) {
        decl = com.get(vdeclPtr);
        if (decl) { st.lastVdeclPtr = vdeclPtr; st.lastVdeclObj = decl; }
      }
      if (decl) {
        elements = decl.elements;
        if (decl._singleStream0 === undefined) {
          decl._singleStream0 = elements.every((e) => e.stream === 0);
        }
        isSingleStream0 = decl._singleStream0;
      }
    } else if (fvf) {
      let parsed = this._fvfCache.get(fvf);
      if (!parsed) { parsed = parseFvfElements(fvf); this._fvfCache.set(fvf, parsed); }
      elements = parsed.elements;
      fvfStride = parsed.stride;
      isSingleStream0 = true;
    }
    if (!elements) { st.vlIsRhw = false; st.vlBgraMask = 0; return false; }

    const streamsU32 = dev.streamsU32;
    const memU32 = this.runtime.mem.u32;

    // Fast path: WebGL2 VAO cache for single-stream-0 buffer draws (eliminates ~98% of vertexAttribPointer + bindBuffer!)
    if (!upBuf && isSingleStream0) {
      const vb0Ptr = streamsU32[0];
      if (vb0Ptr) {
        let vb0 = st.lastVb0Ptr === vb0Ptr ? st.lastVb0Obj : null;
        if (!vb0) {
          vb0 = com.get(vb0Ptr);
          if (vb0) { st.lastVb0Ptr = vb0Ptr; st.lastVb0Obj = vb0; }
        }
        if (vb0) {
          if (vb0.dirty || !vb0.glBuf || memU32[(vb0Ptr + 16) >> 2] !== 0) this.uploadVertexBuffer(vb0);
          const off0 = streamsU32[1];
          const str0 = streamsU32[2] || fvfStride;
          const baseBytes = off0 + baseVertex * str0;
          const ibId = ibObj ? (ibObj.id || 0) : 0;
          if (baseBytes >= 0 && baseBytes < 0x4000000 && ibId < 0x100000) {
            const declKey = (vdeclPtr ? vdeclPtr : (fvf + 0x100000000)) * 512 + (str0 & 511);
            let subMap = vb0._lastDeclKey === declKey ? vb0._lastSubMap : null;
            if (!subMap) {
              let vaos = vb0._vaos;
              if (!vaos) { vaos = new Map(); vb0._vaos = vaos; }
              subMap = vaos.get(declKey);
              if (!subMap) { subMap = new Map(); vaos.set(declKey, subMap); }
              vb0._lastDeclKey = declKey;
              vb0._lastSubMap = subMap;
            }
            const offKey = baseBytes * 1048576 + ibId;
            let entry = subMap.get(offKey);
            if (entry) {
              this._bindVao(entry.vao);
              st.vlIsRhw = entry.isRhw;
              st.vlBgraMask = entry.bgraMask;
              return !!(ibObj && ibObj.glBuf); // IB already bound inside cached VAO!
            }
            // Evict oldest cached VAO if over cap
            if (this._allVaos.size >= this._vaoCap) {
              const oldest = this._allVaos.values().next().value;
              if (oldest) this._destroyVaoEntry(oldest);
            }
            const vao = gl.createVertexArray();
            this._bindVao(vao);
            this._bindArrayBuf(vb0.glBuf);
            if (ibObj && ibObj.glBuf) {
              gl.bindBuffer(gl.ELEMENT_ARRAY_BUFFER, ibObj.glBuf);
            }
            let isRhw = false;
            let bgraMask = 0;
            for (let i = 0; i < elements.length; i++) {
              const el = elements[i];
              const loc = usageToAttrLoc(el.usage, el.usageIndex);
              if (el.isRhw || el.usage === 9) isRhw = true;
              if (el.type === 4) bgraMask |= (1 << loc);
              gl.enableVertexAttribArray(loc);
              this._emitAttribPtr(gl, el, loc, str0, baseBytes + el.offset);
            }
            entry = { vao, isRhw, bgraMask, subMap, offKey, ibObj };
            subMap.set(offKey, entry);
            this._allVaos.add(entry);
            if (ibObj) {
              if (!ibObj._ibVaos) ibObj._ibVaos = new Set();
              ibObj._ibVaos.add(entry);
            }
            st.vlIsRhw = isRhw;
            st.vlBgraMask = bgraMask;
            return !!(ibObj && ibObj.glBuf);
          }
        }
      }
    }

    // Fallback scratch VAO path (multi-stream or DrawPrimitiveUP / DrawIndexedPrimitiveUP)
    this._bindVao(this.vao);
    st.vlValid = false;
    let isRhw = false;
    let bgraMask = 0;
    let enabledMask = 0;

    for (let i = 0; i < elements.length; i++) {
      const el = elements[i];
      const loc = usageToAttrLoc(el.usage, el.usageIndex);
      if (el.isRhw || el.usage === 9) isRhw = true;
      if (el.type === 4) bgraMask |= (1 << loc);

      let glBuf = null, stride = 0, baseOff = 0;
      if (upBuf) {
        glBuf = upBuf;
        stride = upStride || fvfStride;
        baseOff = el.offset;
      } else {
        const so = (el.stream & 15) * 3;
        const vbPtr = streamsU32[so];
        if (!vbPtr) continue;
        const vb = com.get(vbPtr);
        if (!vb) continue;
        if (vb.dirty || !vb.glBuf || memU32[(vbPtr + 16) >> 2] !== 0) this.uploadVertexBuffer(vb);
        glBuf = vb.glBuf;
        stride = streamsU32[so + 2] || fvfStride;
        baseOff = streamsU32[so + 1] + baseVertex * stride + el.offset;
      }

      this._bindArrayBuf(glBuf);
      const bit = 1 << loc;
      if ((st.enabledAttrMask & bit) === 0) {
        gl.enableVertexAttribArray(loc);
        st.enabledAttrMask |= bit;
      }
      enabledMask |= bit;
      this._emitAttribPtr(gl, el, loc, stride, baseOff);
    }

    // Disable only attributes that were previously enabled and are no longer needed
    const toDisable = st.enabledAttrMask & ~enabledMask;
    if (toDisable !== 0) {
      for (let i = 0; i < 16; i++) {
        if (toDisable & (1 << i)) gl.disableVertexAttribArray(i);
      }
      st.enabledAttrMask = enabledMask;
    }
    st.vlIsRhw = isRhw;
    st.vlBgraMask = bgraMask;
    return false;
  }

  _setPrim(primType, primCount) {
    const gl = this.gl;
    switch (primType) {
      case 1: this._primMode = gl.POINTS; this._primCount = primCount; break;
      case 2: this._primMode = gl.LINES; this._primCount = primCount * 2; break;
      case 3: this._primMode = gl.LINE_STRIP; this._primCount = primCount + 1; break;
      case 4: this._primMode = gl.TRIANGLES; this._primCount = primCount * 3; break;
      case 5: this._primMode = gl.TRIANGLE_STRIP; this._primCount = primCount + 2; break;
      case 6: this._primMode = gl.TRIANGLE_FAN; this._primCount = primCount + 2; break;
      default: this._primMode = gl.TRIANGLES; this._primCount = primCount * 3; break;
    }
  }

  drawPrimitive(dev, primType, startVertex, primCount) {
    if (primCount <= 0) return;
    this._bindVertexLayout(dev, 0);
    if (!this._applyStateAndProgram(dev, this._st.vlIsRhw, this._st.vlBgraMask)) return;
    this._setPrim(primType, primCount);
    this.gl.drawArrays(this._primMode, startVertex, this._primCount);
    this.stats.drawsThisFrame++;
  }

  drawIndexedPrimitive(dev, primType, baseVertex, minIdx, numVerts, startIdx, primCount) {
    const ibPtr = dev.ibPtr;
    if (primCount <= 0 || !ibPtr) return;
    const gl = this.gl;
    const st = this._st;
    let ib = st.lastIbPtr === ibPtr ? st.lastIbObj : null;
    if (!ib) {
      ib = this.runtime.com.get(ibPtr);
      if (!ib) return;
      st.lastIbPtr = ibPtr; st.lastIbObj = ib;
    }
    if (ib.dirty || !ib.glBuf) this.uploadIndexBuffer(ib);
    const vaoHasIb = this._bindVertexLayout(dev, baseVertex, null, 0, ib);
    if (!this._applyStateAndProgram(dev, this._st.vlIsRhw, this._st.vlBgraMask)) return;
    if (!vaoHasIb) this._bindElemBuf(ib.glBuf);
    const is32 = ib.format === 102; // D3DFMT_INDEX32
    this._setPrim(primType, primCount);
    gl.drawElements(this._primMode, this._primCount, is32 ? gl.UNSIGNED_INT : gl.UNSIGNED_SHORT, startIdx * (is32 ? 4 : 2));
    this.stats.drawsThisFrame++;
  }

  drawPrimitiveUP(dev, primType, primCount, dataPtr, stride) {
    if (primCount <= 0 || !dataPtr) return;
    const gl = this.gl;
    this._setPrim(primType, primCount);
    const byteLen = this._primCount * stride;
    this._bindVao(this.vao);
    this._bindArrayBuf(this.dynVb);
    gl.bufferData(gl.ARRAY_BUFFER, this.runtime.mem.u8.subarray(dataPtr, dataPtr + byteLen), gl.STREAM_DRAW);
    this._bindVertexLayout(dev, 0, this.dynVb, stride);
    if (!this._applyStateAndProgram(dev, this._st.vlIsRhw, this._st.vlBgraMask)) return;
    gl.drawArrays(this._primMode, 0, this._primCount);
    this.stats.drawsThisFrame++;
  }

  drawIndexedPrimitiveUP(dev, primType, minIdx, numVerts, primCount, idxPtr, idxFmt, vtxPtr, stride) {
    if (primCount <= 0 || !idxPtr || !vtxPtr) return;
    const gl = this.gl;
    this._setPrim(primType, primCount);
    const is32 = idxFmt === 102;
    this._bindVao(this.vao);
    this._bindArrayBuf(this.dynVb);
    gl.bufferData(gl.ARRAY_BUFFER, this.runtime.mem.u8.subarray(vtxPtr, vtxPtr + (minIdx + numVerts) * stride), gl.STREAM_DRAW);
    this._bindElemBuf(this.dynIb);
    gl.bufferData(gl.ELEMENT_ARRAY_BUFFER, this.runtime.mem.u8.subarray(idxPtr, idxPtr + this._primCount * (is32 ? 4 : 2)), gl.STREAM_DRAW);
    this._bindVertexLayout(dev, 0, this.dynVb, stride);
    if (!this._applyStateAndProgram(dev, this._st.vlIsRhw, this._st.vlBgraMask)) return;
    gl.drawElements(this._primMode, this._primCount, is32 ? gl.UNSIGNED_INT : gl.UNSIGNED_SHORT, 0);
    this.stats.drawsThisFrame++;
  }

  present(dev) {
    const gl = this.gl;
    const st = this._st;
    if (this.backFbo) {
      if (dev && (this.canvas.width !== dev.width || this.canvas.height !== dev.height)) {
        this.canvas.width = dev.width;
        this.canvas.height = dev.height;
        this.canvas.style.setProperty('--aspect', `${dev.width} / ${dev.height}`);
      }
      if (st.scissorEnabled !== 0) { gl.disable(gl.SCISSOR_TEST); st.scissorEnabled = 0; }
      if (st.colorMask !== 0xF) { gl.colorMask(true, true, true, true); st.colorMask = 0xF; }
      // Discard MSAA depth/stencil attachment on Apple Silicon TBDR before resolve (saves ~16MB/frame!)
      gl.bindFramebuffer(gl.FRAMEBUFFER, this.backFbo.fbo);
      gl.invalidateFramebuffer(gl.FRAMEBUFFER, this._invDepth);
      let readFbo = this.backFbo.fbo;
      if (this.backFbo.isMultisample) {
        const res = this._ensureResolveFbo(this.backFbo.width, this.backFbo.height);
        gl.bindFramebuffer(gl.READ_FRAMEBUFFER, this.backFbo.fbo);
        gl.bindFramebuffer(gl.DRAW_FRAMEBUFFER, res.fbo);
        gl.blitFramebuffer(
          0, 0, this.backFbo.width, this.backFbo.height,
          0, 0, res.width, res.height,
          gl.COLOR_BUFFER_BIT, gl.NEAREST,
        );
        readFbo = res.fbo;
      }
      gl.bindFramebuffer(gl.READ_FRAMEBUFFER, readFbo);
      gl.bindFramebuffer(gl.DRAW_FRAMEBUFFER, null);
      gl.blitFramebuffer(
        0, 0, this.backFbo.width, this.backFbo.height,
        0, 0, this.canvas.width, this.canvas.height,
        gl.COLOR_BUFFER_BIT, gl.NEAREST,
      );
      gl.bindFramebuffer(gl.FRAMEBUFFER, null);
      st.fbo = null;
      st.fboIsBack = false;
      st.curRt = null;
      // Kick Metal/ANGLE command buffer submission immediately (non-blocking) for lower GPU present latency
      gl.flush();
    }
    this.stats.drawsThisFrame = 0;
  }
}
