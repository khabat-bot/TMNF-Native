// DirectInput 8 HLE (Keyboard + Mouse — both GetDeviceState AND buffered GetDeviceData!)
export function registerDInput8(runtime) {
  const { mem, thunks, com, log } = runtime;

  const input = runtime.dinput = {
    dikKeys: new Uint8Array(256), // DirectInput scan codes (0x80 = down)
    mouseDX: 0,
    mouseDY: 0,
    mouseDZ: 0,
    mouseButtons: new Uint8Array(8),
    kbQueue: [],    // { ofs, data, ts, seq }
    mouseQueue: [], // { ofs, data, ts, seq }
    seq: 1,
    lastTs: 0,
    _eventTs(domTimeStamp) {
      const nowMs = runtime.nowMs();
      let ts = nowMs;
      if (typeof domTimeStamp === 'number' && domTimeStamp > 0 && runtime._perfBase !== undefined) {
        const cand = Math.floor(domTimeStamp - runtime._perfBase);
        // Accept DOM hardware timestamp if within 250ms of current monotonic clock (handles both perf.now & epoch scales)
        if (cand >= 0 && Math.abs(nowMs - cand) <= 250) {
          ts = Math.min(nowMs, cand);
        }
      }
      if (ts < input.lastTs) ts = input.lastTs;
      input.lastTs = ts;
      return ts >>> 0;
    },
    pushKey(dik, down, domTimeStamp) {
      const k = dik & 0xFF;
      const val = down ? 0x80 : 0;
      // Real DirectInput 8 NEVER emits key-repeat duplicates into buffered GetDeviceData!
      if (input.dikKeys[k] === val) return false;
      input.dikKeys[k] = val;
      const now = (typeof performance !== 'undefined' ? performance.now() : Date.now());
      const ts = input._eventTs(domTimeStamp);
      input.kbQueue.push({ ofs: k, data: val, ts, seq: input.seq++ });
      if (input.kbQueue.length > 128) input.kbQueue.shift();
      // Record input-latency start timestamp for live profiling
      const lat = runtime.inputLatency;
      if (lat) {
        const hwTs = (typeof domTimeStamp === 'number' && domTimeStamp > 0 && Math.abs(now - domTimeStamp) <= 250) ? domTimeStamp : now;
        lat.pendingHwTs = hwTs;
        lat.pendingJsTs = now;
        lat.pendingGameTs = 0;
        lat.hwToJsMs = Math.max(0, now - hwTs);
      }
      return true;
    },
    releaseAllKeys() {
      const ts = input._eventTs();
      for (let k = 0; k < 256; k++) {
        if (input.dikKeys[k]) {
          input.dikKeys[k] = 0;
          input.kbQueue.push({ ofs: k, data: 0, ts, seq: input.seq++ });
        }
      }
      if (runtime.win32?.keyState) runtime.win32.keyState.fill(0);
    },
    pushMouseAxis(ofs, delta, domTimeStamp) {
      if (!delta) return;
      if (ofs === 0) input.mouseDX += delta;
      else if (ofs === 4) input.mouseDY += delta;
      else if (ofs === 8) input.mouseDZ += delta;
      input.mouseQueue.push({
        ofs,
        data: delta | 0,
        ts: input._eventTs(domTimeStamp),
        seq: input.seq++,
      });
      if (input.mouseQueue.length > 256) input.mouseQueue.shift();
    },
    pushMouseButton(btnIdx, down, domTimeStamp) {
      if (btnIdx < 0 || btnIdx >= 8) return;
      const val = down ? 0x80 : 0;
      if (input.mouseButtons[btnIdx] === val) return;
      input.mouseButtons[btnIdx] = val;
      input.mouseQueue.push({
        ofs: 12 + btnIdx, // DIMOFS_BUTTON0..7
        data: val,
        ts: input._eventTs(domTimeStamp),
        seq: input.seq++,
      });
      if (input.mouseQueue.length > 256) input.mouseQueue.shift();
    },
  };

  // IDirectInputDevice8W (32 vtable slots)
  const devMethods = new Array(32).fill(null).map((_, i) => ({
    name: `slot_${i}`, nArgs: 0, fn: () => 0,
  }));
  devMethods[0] = { name: 'QueryInterface', nArgs: 2, fn: (_, p) => { mem.w32(mem.arg(2), p); return 0; } };
  devMethods[1] = { name: 'AddRef', nArgs: 0, fn: (s) => ++s._refCount };
  devMethods[2] = { name: 'Release', nArgs: 0, fn: (s) => Math.max(0, --s._refCount) };
  devMethods[3] = { name: 'GetCapabilities', nArgs: 1, fn: (s) => {
    const p = mem.arg(1);
    mem.u8.fill(0, p, p + 44);
    mem.w32(p, 44);
    mem.w32(p + 4, 1); // DIDC_ATTACHED
    mem.w32(p + 8, s.isMouse ? 0x12 : 0x13);
    return 0;
  }};
  // Standard DirectInput keyboard keys to expose via EnumObjects so TrackMania binds driving/HUD keys
  const DIK_NAMES = [
    [0x01, 'Escape'], [0x02, '1'], [0x03, '2'], [0x04, '3'], [0x05, '4'], [0x06, '5'],
    [0x07, '6'], [0x08, '7'], [0x09, '8'], [0x0A, '9'], [0x0B, '0'], [0x0C, '-'],
    [0x0D, '='], [0x0E, 'Backspace'], [0x0F, 'Tab'],
    [0x10, 'Q'], [0x11, 'W'], [0x12, 'E'], [0x13, 'R'], [0x14, 'T'], [0x15, 'Y'],
    [0x16, 'U'], [0x17, 'I'], [0x18, 'O'], [0x19, 'P'], [0x1A, '['], [0x1B, ']'],
    [0x1C, 'Enter'], [0x1D, 'LControl'],
    [0x1E, 'A'], [0x1F, 'S'], [0x20, 'D'], [0x21, 'F'], [0x22, 'G'], [0x23, 'H'],
    [0x24, 'J'], [0x25, 'K'], [0x26, 'L'], [0x27, ';'], [0x28, "'"], [0x29, '`'],
    [0x2A, 'LShift'], [0x2B, '\\'],
    [0x2C, 'Z'], [0x2D, 'X'], [0x2E, 'C'], [0x2F, 'V'], [0x30, 'B'], [0x31, 'N'],
    [0x32, 'M'], [0x33, ','], [0x34, '.'], [0x35, '/'], [0x36, 'RShift'], [0x37, 'Num *'],
    [0x38, 'LAlt'], [0x39, 'Space'], [0x3A, 'CapsLock'],
    [0x3B, 'F1'], [0x3C, 'F2'], [0x3D, 'F3'], [0x3E, 'F4'], [0x3F, 'F5'], [0x40, 'F6'],
    [0x41, 'F7'], [0x42, 'F8'], [0x43, 'F9'], [0x44, 'F10'],
    [0x47, 'Num 7'], [0x48, 'Num 8'], [0x49, 'Num 9'], [0x4A, 'Num -'],
    [0x4B, 'Num 4'], [0x4C, 'Num 5'], [0x4D, 'Num 6'], [0x4E, 'Num +'],
    [0x4F, 'Num 1'], [0x50, 'Num 2'], [0x51, 'Num 3'], [0x52, 'Num 0'], [0x53, 'Num .'],
    [0x57, 'F11'], [0x58, 'F12'],
    [0x9C, 'Num Enter'], [0x9D, 'RControl'], [0xB8, 'RAlt'],
    [0xC7, 'Home'], [0xC8, 'Up'], [0xC9, 'PageUp'],
    [0xCB, 'Left'], [0xCD, 'Right'],
    [0xCF, 'End'], [0xD0, 'Down'], [0xD1, 'PageDown'], [0xD2, 'Insert'], [0xD3, 'Delete'],
  ];

  // Helper: write GUID into memory
  const writeGuid = (p, d1, d2, d3, d4) => {
    mem.w32(p, d1); mem.w16(p + 4, d2); mem.w16(p + 6, d3);
    for (let i = 0; i < 8; i++) mem.w8(p + 8 + i, d4[i]);
  };

  const DIK_MAP = new Map(DIK_NAMES);
  const GUID_Key = [0x55728220, 0xD33C, 0x11CF, [0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00]];
  const GUID_XAxis = [0xA36D02E0, 0xC9F3, 0x11CF, [0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00]];
  const GUID_YAxis = [0xA36D02E1, 0xC9F3, 0x11CF, [0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00]];
  const GUID_ZAxis = [0xA36D02E2, 0xC9F3, 0x11CF, [0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00]];
  const GUID_Button = [0xA36D02F0, 0xC9F3, 0x11CF, [0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00]];

  const fillDdoi = (ddoi, ofs, dwType, name, guid) => {
    const sz = mem.r32(ddoi) || 576;
    mem.u8.fill(0, ddoi, ddoi + Math.min(sz, 576));
    mem.w32(ddoi + 0, sz);
    writeGuid(ddoi + 4, guid[0], guid[1], guid[2], guid[3]);
    mem.w32(ddoi + 20, ofs);
    mem.w32(ddoi + 24, dwType >>> 0);
    mem.w32(ddoi + 28, 0);
    mem.writeWString(ddoi + 32, name, 260);
  };

  devMethods[4] = { name: 'EnumObjects', nArgs: 3, fn: (s) => {
    const cb = mem.arg(1), pvRef = mem.arg(2), flags = mem.arg(3);
    if (!cb) return 0;
    const ddoi = mem.heapAlloc(576, true); // sizeof(DIDEVICEOBJECTINSTANCEW) = 576
    mem.w32(ddoi, 576);
    const emit = (ofs, dwType, name, guid) => {
      fillDdoi(ddoi, ofs, dwType, name, guid);
      return runtime.callX86(cb, [ddoi, pvRef]);
    };
    if (s.isKeyboard) {
      if (flags === 0 || (flags & 0x0C)) { // DIDFT_ALL or DIDFT_BUTTON
        for (const [dik, name] of DIK_NAMES) {
          if (!emit(dik, 0x04 | (dik << 8), name, GUID_Key)) break;
        }
      }
    } else if (s.isMouse) {
      if (flags === 0 || (flags & 0x03)) { // axes
        if (emit(0, 0x01 | (0 << 8), 'X-axis', GUID_XAxis)) {
          if (emit(4, 0x01 | (1 << 8), 'Y-axis', GUID_YAxis)) {
            emit(8, 0x01 | (2 << 8), 'Wheel', GUID_ZAxis);
          }
        }
      }
      if (flags === 0 || (flags & 0x0C)) { // buttons
        for (let b = 0; b < 4; b++) {
          if (!emit(12 + b, 0x04 | (b << 8), `Button ${b}`, GUID_Button)) break;
        }
      }
    }
    mem.heapFree(ddoi);
    return 0;
  }};
  devMethods[5] = { name: 'GetProperty', nArgs: 2, fn: () => 0 };
  devMethods[6] = { name: 'SetProperty', nArgs: 2, fn: () => 0 };
  devMethods[7] = { name: 'Acquire', nArgs: 0, fn: () => 0 };
  devMethods[8] = { name: 'Unacquire', nArgs: 0, fn: () => 0 };
  devMethods[9] = { name: 'GetDeviceState', nArgs: 2, fn: (s) => {
    const cb = mem.arg(1), ptr = mem.arg(2);
    if (s.isKeyboard && cb >= 256) {
      mem.u8.set(input.dikKeys, ptr);
    } else if (s.isMouse && cb >= 16) {
      mem.w32(ptr + 0, input.mouseDX | 0);
      mem.w32(ptr + 4, input.mouseDY | 0);
      mem.w32(ptr + 8, input.mouseDZ | 0);
      for (let i = 0; i < Math.min(4, cb - 12); i++) mem.w8(ptr + 12 + i, input.mouseButtons[i]);
      input.mouseDX = 0; input.mouseDY = 0; input.mouseDZ = 0;
    } else {
      mem.u8.fill(0, ptr, ptr + cb);
    }
    return 0;
  }};
  devMethods[10] = { name: 'GetDeviceData', nArgs: 4, fn: (s) => {
    // (cbObjectData, rgdod, pdwInOut, dwFlags)
    const cbObj = mem.arg(1) || 16;
    const outPtr = mem.arg(2);
    const cntPtr = mem.arg(3);
    const flags = mem.arg(4); // DIGDD_PEEK = 1
    const q = s.isKeyboard ? input.kbQueue : (s.isMouse ? input.mouseQueue : []);
    const req = cntPtr ? mem.r32(cntPtr) : 0;
    const n = Math.min(req, q.length);
    for (let i = 0; i < n; i++) {
      const ev = (flags & 1) ? q[i] : q.shift();
      if (outPtr) {
        const b = outPtr + i * cbObj;
        mem.w32(b + 0, ev.ofs);
        mem.w32(b + 4, ev.data >>> 0);
        mem.w32(b + 8, ev.ts >>> 0);
        mem.w32(b + 12, ev.seq >>> 0);
        if (cbObj >= 20) mem.w32(b + 16, 0);
      }
    }
    if (cntPtr) mem.w32(cntPtr, n);
    if (s.isKeyboard && n > 0 && !(flags & 1)) {
      const lat = runtime.inputLatency;
      if (lat && lat.pendingJsTs > 0 && lat.pendingGameTs === 0) {
        const now = (typeof performance !== 'undefined' ? performance.now() : Date.now());
        lat.pendingGameTs = now;
        lat.jsToGameMs = Math.max(0, now - lat.pendingJsTs);
      }
    }
    return 0;
  }};
  devMethods[11] = { name: 'SetDataFormat', nArgs: 1, fn: () => 0 };
  devMethods[12] = { name: 'SetEventNotification', nArgs: 1, fn: () => 0 };
  devMethods[13] = { name: 'SetCooperativeLevel', nArgs: 2, fn: () => 0 };
  devMethods[14] = { name: 'GetObjectInfo', nArgs: 3, fn: (s) => {
    const pdidoi = mem.arg(1), dwObj = mem.arg(2), dwHow = mem.arg(3);
    if (!pdidoi) return 0x80070057;
    if (s.isKeyboard) {
      const dik = (dwHow === 2) ? ((dwObj >>> 8) & 0xFF) : (dwObj & 0xFF);
      const name = DIK_MAP.get(dik);
      if (!name) return 0x80070002; // DIERR_OBJECTNOTFOUND
      fillDdoi(pdidoi, dik, 0x04 | (dik << 8), name, GUID_Key);
      return 0;
    }
    if (s.isMouse) {
      if (dwObj === 0) { fillDdoi(pdidoi, 0, 0x01, 'X-axis', GUID_XAxis); return 0; }
      if (dwObj === 4) { fillDdoi(pdidoi, 4, 0x01 | (1 << 8), 'Y-axis', GUID_YAxis); return 0; }
      if (dwObj === 8) { fillDdoi(pdidoi, 8, 0x01 | (2 << 8), 'Wheel', GUID_ZAxis); return 0; }
      if (dwObj >= 12 && dwObj < 20) {
        const b = dwObj - 12;
        fillDdoi(pdidoi, dwObj, 0x04 | (b << 8), `Button ${b}`, GUID_Button);
        return 0;
      }
      return 0x80070002;
    }
    return 0x80070002;
  }};
  devMethods[15] = { name: 'GetDeviceInfo', nArgs: 1, fn: (s) => {
    const p = mem.arg(1);
    if (!p) return 0x80070057;
    const sz = mem.r32(p) || 1080;
    mem.u8.fill(0, p, p + sz);
    mem.w32(p + 0, sz);
    if (s.isKeyboard) {
      writeGuid(p + 4, 0x6F1D2B61, 0xD5A0, 0x11CF, [0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00]);
      writeGuid(p + 20, 0x6F1D2B61, 0xD5A0, 0x11CF, [0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00]);
      mem.w32(p + 36, 0x0413); // DI8DEVTYPE_KEYBOARD
      mem.writeWString(p + 40, 'Keyboard', 260);
      mem.writeWString(p + 560, 'Keyboard', 260);
    } else if (s.isMouse) {
      writeGuid(p + 4, 0x6F1D2B60, 0xD5A0, 0x11CF, [0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00]);
      writeGuid(p + 20, 0x6F1D2B60, 0xD5A0, 0x11CF, [0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00]);
      mem.w32(p + 36, 0x0212); // DI8DEVTYPE_MOUSE
      mem.writeWString(p + 40, 'Mouse', 260);
      mem.writeWString(p + 560, 'Mouse', 260);
    }
    return 0;
  }};
  devMethods[16] = { name: 'RunControlPanel', nArgs: 2, fn: () => 0 };
  devMethods[17] = { name: 'Initialize', nArgs: 3, fn: () => 0 };
  devMethods[18] = { name: 'CreateEffect', nArgs: 4, fn: () => 0x80004001 };
  devMethods[19] = { name: 'EnumEffects', nArgs: 3, fn: () => 0 };
  devMethods[20] = { name: 'GetEffectInfo', nArgs: 2, fn: () => 0x80004001 };
  devMethods[21] = { name: 'GetForceFeedbackState', nArgs: 1, fn: () => 0 };
  devMethods[22] = { name: 'SendForceFeedbackCommand', nArgs: 1, fn: () => 0 };
  devMethods[23] = { name: 'EnumCreatedEffectObjects', nArgs: 3, fn: () => 0 };
  devMethods[24] = { name: 'Escape', nArgs: 1, fn: () => 0x80004001 };
  devMethods[25] = { name: 'Poll', nArgs: 0, fn: () => 0 };
  devMethods[26] = { name: 'SendDeviceData', nArgs: 4, fn: () => 0 };
  devMethods[27] = { name: 'EnumEffectsInFile', nArgs: 4, fn: () => 0 };
  devMethods[28] = { name: 'WriteEffectToFile', nArgs: 4, fn: () => 0 };
  devMethods[29] = { name: 'BuildActionMap', nArgs: 3, fn: () => 0 };
  devMethods[30] = { name: 'SetActionMap', nArgs: 3, fn: () => 0 };
  devMethods[31] = { name: 'GetImageInfo', nArgs: 1, fn: () => 0x80004001 };
  com.defineInterface('IDirectInputDevice8', devMethods);

  // IDirectInput8W (11 vtable slots)
  const diMethods = [
    { name: 'QueryInterface', nArgs: 2, fn: (_, p) => { mem.w32(mem.arg(2), p); return 0; } },
    { name: 'AddRef', nArgs: 0, fn: (s) => ++s._refCount },
    { name: 'Release', nArgs: 0, fn: (s) => Math.max(0, --s._refCount) },
    { name: 'CreateDevice', nArgs: 3, fn: () => {
      const rguidPtr = mem.arg(1), outPtr = mem.arg(2);
      const d1 = mem.r32(rguidPtr);
      const isMouse = d1 === 0x6F1D2B60;
      const isKeyboard = d1 === 0x6F1D2B61;
      const dev = com.createObject('IDirectInputDevice8', { isMouse, isKeyboard });
      mem.w32(outPtr, dev);
      log(`[DInput8] CreateDevice(guid=0x${d1.toString(16)}, kb=${isKeyboard}, mouse=${isMouse}) -> 0x${dev.toString(16)}`);
      return 0;
    }},
    { name: 'EnumDevices', nArgs: 4, fn: () => 0 },
    { name: 'GetDeviceStatus', nArgs: 1, fn: () => 0 },
    { name: 'RunControlPanel', nArgs: 2, fn: () => 0 },
    { name: 'Initialize', nArgs: 2, fn: () => 0 },
    { name: 'FindDevice', nArgs: 3, fn: () => 0x80070057 },
    { name: 'EnumDevicesBySemantics', nArgs: 5, fn: () => 0 },
    { name: 'ConfigureDevices', nArgs: 4, fn: () => 0 },
  ];
  com.defineInterface('IDirectInput8', diMethods);

  thunks.register('DINPUT8.dll', 'DirectInput8Create', () => {
    const outPtr = mem.arg(3);
    const di = com.createObject('IDirectInput8', {});
    mem.w32(outPtr, di);
    log(`[DInput8] DirectInput8Create -> 0x${di.toString(16)}`);
    mem.retStdcall(0, 5);
  }, 5);
}
