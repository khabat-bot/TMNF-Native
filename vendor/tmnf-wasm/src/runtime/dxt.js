// Fast DXT1/DXT3/DXT5 & D3D9 pixel format -> RGBA8888 decoder + bilinear resampler
// Used by both D3DXLoadSurfaceFromMemory HLE and WebGL2 texture upload.

export function decodeRGB565(c) {
  const r = ((c >> 11) & 31) * 255 / 31;
  const g = ((c >> 5) & 63) * 255 / 63;
  const b = (c & 31) * 255 / 31;
  return [r | 0, g | 0, b | 0];
}

export function decodeDXT1(src, srcOff, width, height) {
  const out = new Uint8Array(width * height * 4);
  const bw = Math.max(1, (width + 3) >> 2);
  const bh = Math.max(1, (height + 3) >> 2);
  let p = srcOff;
  const colors = new Uint8Array(16);

  for (let by = 0; by < bh; by++) {
    for (let bx = 0; bx < bw; bx++) {
      const c0 = src[p] | (src[p + 1] << 8);
      const c1 = src[p + 2] | (src[p + 3] << 8);
      const bits = (src[p + 4] | (src[p + 5] << 8) | (src[p + 6] << 16) | (src[p + 7] << 24)) >>> 0;
      p += 8;

      const r0 = ((c0 >> 11) & 31) * 255 / 31;
      const g0 = ((c0 >> 5) & 63) * 255 / 63;
      const b0 = (c0 & 31) * 255 / 31;
      const r1 = ((c1 >> 11) & 31) * 255 / 31;
      const g1 = ((c1 >> 5) & 63) * 255 / 63;
      const b1 = (c1 & 31) * 255 / 31;

      colors[0] = r0; colors[1] = g0; colors[2] = b0; colors[3] = 255;
      colors[4] = r1; colors[5] = g1; colors[6] = b1; colors[7] = 255;
      if (c0 > c1) {
        colors[8]  = (2 * r0 + r1) / 3; colors[9]  = (2 * g0 + g1) / 3; colors[10] = (2 * b0 + b1) / 3; colors[11] = 255;
        colors[12] = (r0 + 2 * r1) / 3; colors[13] = (g0 + 2 * g1) / 3; colors[14] = (b0 + 2 * b1) / 3; colors[15] = 255;
      } else {
        colors[8]  = (r0 + r1) / 2; colors[9]  = (g0 + g1) / 2; colors[10] = (b0 + b1) / 2; colors[11] = 255;
        colors[12] = 0; colors[13] = 0; colors[14] = 0; colors[15] = 0;
      }

      for (let py = 0; py < 4; py++) {
        const y = by * 4 + py;
        if (y >= height) continue;
        for (let px = 0; px < 4; px++) {
          const x = bx * 4 + px;
          if (x >= width) continue;
          const idx = ((bits >>> ((py * 4 + px) * 2)) & 3) * 4;
          const di = (y * width + x) * 4;
          out[di] = colors[idx];
          out[di + 1] = colors[idx + 1];
          out[di + 2] = colors[idx + 2];
          out[di + 3] = colors[idx + 3];
        }
      }
    }
  }
  return out;
}

export function decodeDXT3(src, srcOff, width, height) {
  const out = new Uint8Array(width * height * 4);
  const bw = Math.max(1, (width + 3) >> 2);
  const bh = Math.max(1, (height + 3) >> 2);
  let p = srcOff;
  const colors = new Uint8Array(16);

  for (let by = 0; by < bh; by++) {
    for (let bx = 0; bx < bw; bx++) {
      const aOff = p;
      p += 8;
      const c0 = src[p] | (src[p + 1] << 8);
      const c1 = src[p + 2] | (src[p + 3] << 8);
      const bits = (src[p + 4] | (src[p + 5] << 8) | (src[p + 6] << 16) | (src[p + 7] << 24)) >>> 0;
      p += 8;

      const r0 = ((c0 >> 11) & 31) * 255 / 31;
      const g0 = ((c0 >> 5) & 63) * 255 / 63;
      const b0 = (c0 & 31) * 255 / 31;
      const r1 = ((c1 >> 11) & 31) * 255 / 31;
      const g1 = ((c1 >> 5) & 63) * 255 / 63;
      const b1 = (c1 & 31) * 255 / 31;

      colors[0] = r0; colors[1] = g0; colors[2] = b0;
      colors[4] = r1; colors[5] = g1; colors[6] = b1;
      colors[8]  = (2 * r0 + r1) / 3; colors[9]  = (2 * g0 + g1) / 3; colors[10] = (2 * b0 + b1) / 3;
      colors[12] = (r0 + 2 * r1) / 3; colors[13] = (g0 + 2 * g1) / 3; colors[14] = (b0 + 2 * b1) / 3;

      for (let py = 0; py < 4; py++) {
        const y = by * 4 + py;
        if (y >= height) continue;
        const aRow = src[aOff + py * 2] | (src[aOff + py * 2 + 1] << 8);
        for (let px = 0; px < 4; px++) {
          const x = bx * 4 + px;
          if (x >= width) continue;
          const idx = ((bits >>> ((py * 4 + px) * 2)) & 3) * 4;
          const a4 = (aRow >>> (px * 4)) & 0xF;
          const di = (y * width + x) * 4;
          out[di] = colors[idx];
          out[di + 1] = colors[idx + 1];
          out[di + 2] = colors[idx + 2];
          out[di + 3] = (a4 << 4) | a4;
        }
      }
    }
  }
  return out;
}

export function decodeDXT5(src, srcOff, width, height) {
  const out = new Uint8Array(width * height * 4);
  const bw = Math.max(1, (width + 3) >> 2);
  const bh = Math.max(1, (height + 3) >> 2);
  let p = srcOff;
  const colors = new Uint8Array(16);
  const alphas = new Uint8Array(8);

  for (let by = 0; by < bh; by++) {
    for (let bx = 0; bx < bw; bx++) {
      const a0 = src[p], a1 = src[p + 1];
      alphas[0] = a0; alphas[1] = a1;
      if (a0 > a1) {
        for (let i = 1; i <= 6; i++) alphas[i + 1] = ((7 - i) * a0 + i * a1) / 7;
      } else {
        for (let i = 1; i <= 4; i++) alphas[i + 1] = ((5 - i) * a0 + i * a1) / 5;
        alphas[6] = 0; alphas[7] = 255;
      }
      const aLo = (src[p + 2] | (src[p + 3] << 8) | (src[p + 4] << 16)) >>> 0;
      const aHi = (src[p + 5] | (src[p + 6] << 8) | (src[p + 7] << 16)) >>> 0;
      p += 8;

      const c0 = src[p] | (src[p + 1] << 8);
      const c1 = src[p + 2] | (src[p + 3] << 8);
      const bits = (src[p + 4] | (src[p + 5] << 8) | (src[p + 6] << 16) | (src[p + 7] << 24)) >>> 0;
      p += 8;

      const r0 = ((c0 >> 11) & 31) * 255 / 31;
      const g0 = ((c0 >> 5) & 63) * 255 / 63;
      const b0 = (c0 & 31) * 255 / 31;
      const r1 = ((c1 >> 11) & 31) * 255 / 31;
      const g1 = ((c1 >> 5) & 63) * 255 / 63;
      const b1 = (c1 & 31) * 255 / 31;

      colors[0] = r0; colors[1] = g0; colors[2] = b0;
      colors[4] = r1; colors[5] = g1; colors[6] = b1;
      colors[8]  = (2 * r0 + r1) / 3; colors[9]  = (2 * g0 + g1) / 3; colors[10] = (2 * b0 + b1) / 3;
      colors[12] = (r0 + 2 * r1) / 3; colors[13] = (g0 + 2 * g1) / 3; colors[14] = (b0 + 2 * b1) / 3;

      for (let py = 0; py < 4; py++) {
        const y = by * 4 + py;
        if (y >= height) continue;
        for (let px = 0; px < 4; px++) {
          const x = bx * 4 + px;
          if (x >= width) continue;
          const k = py * 4 + px;
          const aIdx = k < 8 ? ((aLo >>> (k * 3)) & 7) : ((aHi >>> ((k - 8) * 3)) & 7);
          const cIdx = ((bits >>> (k * 2)) & 3) * 4;
          const di = (y * width + x) * 4;
          out[di] = colors[cIdx];
          out[di + 1] = colors[cIdx + 1];
          out[di + 2] = colors[cIdx + 2];
          out[di + 3] = alphas[aIdx];
        }
      }
    }
  }
  return out;
}

export function decodeATI2(src, srcOff, width, height) {
  // BC5 / ATI2N: two 8-byte DXT5-alpha blocks per 4x4 texel block (X = block0, Y = block1, Z reconstructed)
  const out = new Uint8Array(width * height * 4);
  const bw = Math.max(1, (width + 3) >> 2);
  const bh = Math.max(1, (height + 3) >> 2);
  let p = srcOff;
  const rx = new Uint8Array(8);
  const ry = new Uint8Array(8);
  const decodeChan = (arr, off) => {
    const a0 = src[off], a1 = src[off + 1];
    arr[0] = a0; arr[1] = a1;
    if (a0 > a1) {
      for (let i = 1; i <= 6; i++) arr[i + 1] = ((7 - i) * a0 + i * a1) / 7;
    } else {
      for (let i = 1; i <= 4; i++) arr[i + 1] = ((5 - i) * a0 + i * a1) / 5;
      arr[6] = 0; arr[7] = 255;
    }
    return [
      (src[off + 2] | (src[off + 3] << 8) | (src[off + 4] << 16)) >>> 0,
      (src[off + 5] | (src[off + 6] << 8) | (src[off + 7] << 16)) >>> 0,
    ];
  };
  for (let by = 0; by < bh; by++) {
    for (let bx = 0; bx < bw; bx++) {
      const [xLo, xHi] = decodeChan(rx, p);
      const [yLo, yHi] = decodeChan(ry, p + 8);
      p += 16;
      for (let py = 0; py < 4; py++) {
        const y = by * 4 + py;
        if (y >= height) continue;
        for (let px = 0; px < 4; px++) {
          const x = bx * 4 + px;
          if (x >= width) continue;
          const k = py * 4 + px;
          const xi = k < 8 ? ((xLo >>> (k * 3)) & 7) : ((xHi >>> ((k - 8) * 3)) & 7);
          const yi = k < 8 ? ((yLo >>> (k * 3)) & 7) : ((yHi >>> ((k - 8) * 3)) & 7);
          const nx = rx[xi] / 127.5 - 1.0;
          const ny = ry[yi] / 127.5 - 1.0;
          const nz = Math.sqrt(Math.max(0.0, 1.0 - nx * nx - ny * ny));
          const di = (y * width + x) * 4;
          out[di] = rx[xi];
          out[di + 1] = ry[yi];
          out[di + 2] = Math.round((nz * 0.5 + 0.5) * 255);
          out[di + 3] = 255;
        }
      }
    }
  }
  return out;
}

// Decode signed D3D9 bump/normal formats (V8U8=60, Q8W8V8U8=63, CxV8U8=117) into Int8Array for gl.RGBA8_SNORM
export function decodeSignedBumpToSNorm(srcU8, srcOff, width, height, pitch, format) {
  const out = new Int8Array(width * height * 4);
  for (let y = 0; y < height; y++) {
    const row = srcOff + y * pitch;
    for (let x = 0; x < width; x++) {
      const di = (y * width + x) * 4;
      if (format === 60 || format === 117) { // V8U8 / CxV8U8
        const si = row + x * 2;
        const u = (srcU8[si] << 24) >> 24;
        const v = (srcU8[si + 1] << 24) >> 24;
        out[di] = u;
        out[di + 1] = v;
        if (format === 117) {
          const fu = u / 127.0, fv = v / 127.0;
          out[di + 2] = Math.round(Math.sqrt(Math.max(0.0, 1.0 - fu * fu - fv * fv)) * 127.0);
        } else {
          out[di + 2] = 127;
        }
        out[di + 3] = 127;
      } else if (format === 63) { // Q8W8V8U8
        const si = row + x * 4;
        out[di] = (srcU8[si] << 24) >> 24;
        out[di + 1] = (srcU8[si + 1] << 24) >> 24;
        out[di + 2] = (srcU8[si + 2] << 24) >> 24;
        out[di + 3] = (srcU8[si + 3] << 24) >> 24;
      } else if (format === 64) { // V16U16
        const si = row + x * 4;
        const u16 = ((srcU8[si] | (srcU8[si + 1] << 8)) << 16) >> 16;
        const v16 = ((srcU8[si + 2] | (srcU8[si + 3] << 8)) << 16) >> 16;
        out[di] = Math.max(-127, Math.min(127, u16 >> 8));
        out[di + 1] = Math.max(-127, Math.min(127, v16 >> 8));
        out[di + 2] = 127;
        out[di + 3] = 127;
      }
    }
  }
  return out;
}

// Decode D3DFMT_G16R16 (34) into Float32Array (RG) preserving full 16-bit normalized precision for gl.RG16F
export function decodeG16R16ToFloat32(srcU8, srcOff, width, height, pitch) {
  const out = new Float32Array(width * height * 2);
  for (let y = 0; y < height; y++) {
    const row = srcOff + y * pitch;
    for (let x = 0; x < width; x++) {
      const si = row + x * 4;
      const di = (y * width + x) * 2;
      const r16 = srcU8[si] | (srcU8[si + 1] << 8);
      const g16 = srcU8[si + 2] | (srcU8[si + 3] << 8);
      out[di] = r16 / 65535.0;
      out[di + 1] = g16 / 65535.0;
    }
  }
  return out;
}

export function decodeSurfaceToRGBA(srcU8, srcOff, width, height, pitch, format) {
  if (format === 0x31545844) return decodeDXT1(srcU8, srcOff, width, height);
  if (format === 0x33545844) return decodeDXT3(srcU8, srcOff, width, height);
  if (format === 0x35545844) return decodeDXT5(srcU8, srcOff, width, height);
  if (format === 0x32495441) return decodeATI2(srcU8, srcOff, width, height);

  const out = new Uint8Array(width * height * 4);
  for (let y = 0; y < height; y++) {
    const row = srcOff + y * pitch;
    for (let x = 0; x < width; x++) {
      const di = (y * width + x) * 4;
      if (format === 21 || format === 22) { // A8R8G8B8 / X8R8G8B8 (BGRA in LE)
        const si = row + x * 4;
        out[di] = srcU8[si + 2]; out[di + 1] = srcU8[si + 1]; out[di + 2] = srcU8[si];
        out[di + 3] = format === 21 ? srcU8[si + 3] : 255;
      } else if (format === 32 || format === 33) { // A8B8G8R8 / X8B8G8R8
        const si = row + x * 4;
        out[di] = srcU8[si]; out[di + 1] = srcU8[si + 1]; out[di + 2] = srcU8[si + 2];
        out[di + 3] = format === 32 ? srcU8[si + 3] : 255;
      } else if (format === 31 || format === 35) { // A2B10G10R10 (31) / A2R10G10B10 (35)
        const si = row + x * 4;
        const v = (srcU8[si] | (srcU8[si + 1] << 8) | (srcU8[si + 2] << 16) | (srcU8[si + 3] << 24)) >>> 0;
        const c0 = ((v & 0x3FF) * 255 / 1023) | 0;
        const c1 = (((v >>> 10) & 0x3FF) * 255 / 1023) | 0;
        const c2 = (((v >>> 20) & 0x3FF) * 255 / 1023) | 0;
        const a = (((v >>> 30) & 3) * 85) | 0;
        if (format === 31) { out[di] = c0; out[di + 1] = c1; out[di + 2] = c2; out[di + 3] = a; }
        else { out[di] = c2; out[di + 1] = c1; out[di + 2] = c0; out[di + 3] = a; }
      } else if (format === 20) { // R8G8B8 (BGR)
        const si = row + x * 3;
        out[di] = srcU8[si + 2]; out[di + 1] = srcU8[si + 1]; out[di + 2] = srcU8[si]; out[di + 3] = 255;
      } else if (format === 23) { // R5G6B5
        const si = row + x * 2;
        const v = srcU8[si] | (srcU8[si + 1] << 8);
        out[di] = ((v >> 11) & 31) * 255 / 31;
        out[di + 1] = ((v >> 5) & 63) * 255 / 63;
        out[di + 2] = (v & 31) * 255 / 31;
        out[di + 3] = 255;
      } else if (format === 25) { // A1R5G5B5
        const si = row + x * 2;
        const v = srcU8[si] | (srcU8[si + 1] << 8);
        out[di] = ((v >> 10) & 31) * 255 / 31;
        out[di + 1] = ((v >> 5) & 31) * 255 / 31;
        out[di + 2] = (v & 31) * 255 / 31;
        out[di + 3] = (v & 0x8000) ? 255 : 0;
      } else if (format === 26) { // A4R4G4B4
        const si = row + x * 2;
        const v = srcU8[si] | (srcU8[si + 1] << 8);
        out[di] = ((v >> 8) & 15) * 17;
        out[di + 1] = ((v >> 4) & 15) * 17;
        out[di + 2] = (v & 15) * 17;
        out[di + 3] = ((v >> 12) & 15) * 17;
      } else if (format === 28) { // A8
        out[di] = 255; out[di + 1] = 255; out[di + 2] = 255; out[di + 3] = srcU8[row + x];
      } else if (format === 34) { // D3DFMT_G16R16
        const si = row + x * 4;
        const r16 = srcU8[si] | (srcU8[si + 1] << 8);
        const g16 = srcU8[si + 2] | (srcU8[si + 3] << 8);
        out[di] = r16 >> 8; out[di + 1] = g16 >> 8; out[di + 2] = 0; out[di + 3] = 255;
      } else if (format === 50) { // L8
        const l = srcU8[row + x];
        out[di] = l; out[di + 1] = l; out[di + 2] = l; out[di + 3] = 255;
      } else if (format === 51) { // A8L8
        const si = row + x * 2;
        const l = srcU8[si];
        out[di] = l; out[di + 1] = l; out[di + 2] = l; out[di + 3] = srcU8[si + 1];
      } else if (format === 81) { // L16
        const si = row + x * 2;
        const l = srcU8[si + 1];
        out[di] = l; out[di + 1] = l; out[di + 2] = l; out[di + 3] = 255;
      } else if (format === 60 || format === 117) { // V8U8 / CxV8U8 fallback RGBA
        const si = row + x * 2;
        const u = ((srcU8[si] << 24) >> 24) + 128;
        const v = ((srcU8[si + 1] << 24) >> 24) + 128;
        out[di] = u; out[di + 1] = v; out[di + 2] = 255; out[di + 3] = 255;
      } else if (format === 62) { // X8L8V8U8
        const si = row + x * 4;
        out[di] = ((srcU8[si] << 24) >> 24) + 128;
        out[di + 1] = ((srcU8[si + 1] << 24) >> 24) + 128;
        out[di + 2] = srcU8[si + 2];
        out[di + 3] = 255;
      } else if (format === 63) { // Q8W8V8U8 fallback RGBA
        const si = row + x * 4;
        out[di] = ((srcU8[si] << 24) >> 24) + 128;
        out[di + 1] = ((srcU8[si + 1] << 24) >> 24) + 128;
        out[di + 2] = ((srcU8[si + 2] << 24) >> 24) + 128;
        out[di + 3] = ((srcU8[si + 3] << 24) >> 24) + 128;
      } else {
        out[di] = 255; out[di + 1] = 255; out[di + 2] = 255; out[di + 3] = 255;
      }
    }
  }
  return out;
}

// High-quality 2x2 box-filter (for exact 2:1 mipmap halving) + bilinear resampler (zero nearest-neighbor shimmer!)
export function resampleRGBA(src, sw, sh, dw, dh) {
  if (sw === dw && sh === dh) return src;
  const out = new Uint8Array(dw * dh * 4);
  if (sw === dw * 2 && sh === dh * 2) {
    for (let y = 0; y < dh; y++) {
      const sy = y * 2;
      const r0 = sy * sw;
      const r1 = (sy + 1) * sw;
      for (let x = 0; x < dw; x++) {
        const sx = x * 2;
        const i00 = (r0 + sx) * 4;
        const i10 = (r0 + sx + 1) * 4;
        const i01 = (r1 + sx) * 4;
        const i11 = (r1 + sx + 1) * 4;
        const di = (y * dw + x) * 4;
        out[di]     = (src[i00]     + src[i10]     + src[i01]     + src[i11]     + 2) >> 2;
        out[di + 1] = (src[i00 + 1] + src[i10 + 1] + src[i01 + 1] + src[i11 + 1] + 2) >> 2;
        out[di + 2] = (src[i00 + 2] + src[i10 + 2] + src[i01 + 2] + src[i11 + 2] + 2) >> 2;
        out[di + 3] = (src[i00 + 3] + src[i10 + 3] + src[i01 + 3] + src[i11 + 3] + 2) >> 2;
      }
    }
    return out;
  }
  const scaleX = sw / dw;
  const scaleY = sh / dh;
  for (let y = 0; y < dh; y++) {
    const fy = (y + 0.5) * scaleY - 0.5;
    const y0 = Math.max(0, Math.min(sh - 1, Math.floor(fy)));
    const y1 = Math.min(sh - 1, y0 + 1);
    const ty = Math.max(0, Math.min(1, fy - y0));
    const ity = 1.0 - ty;
    for (let x = 0; x < dw; x++) {
      const fx = (x + 0.5) * scaleX - 0.5;
      const x0 = Math.max(0, Math.min(sw - 1, Math.floor(fx)));
      const x1 = Math.min(sw - 1, x0 + 1);
      const tx = Math.max(0, Math.min(1, fx - x0));
      const itx = 1.0 - tx;
      const w00 = itx * ity, w10 = tx * ity, w01 = itx * ty, w11 = tx * ty;
      const i00 = (y0 * sw + x0) * 4;
      const i10 = (y0 * sw + x1) * 4;
      const i01 = (y1 * sw + x0) * 4;
      const i11 = (y1 * sw + x1) * 4;
      const di = (y * dw + x) * 4;
      out[di]     = (src[i00]     * w00 + src[i10]     * w10 + src[i01]     * w01 + src[i11]     * w11 + 0.5) | 0;
      out[di + 1] = (src[i00 + 1] * w00 + src[i10 + 1] * w10 + src[i01 + 1] * w01 + src[i11 + 1] * w11 + 0.5) | 0;
      out[di + 2] = (src[i00 + 2] * w00 + src[i10 + 2] * w10 + src[i01 + 2] * w01 + src[i11 + 2] * w11 + 0.5) | 0;
      out[di + 3] = (src[i00 + 3] * w00 + src[i10 + 3] * w10 + src[i01 + 3] * w01 + src[i11 + 3] * w11 + 0.5) | 0;
    }
  }
  return out;
}
