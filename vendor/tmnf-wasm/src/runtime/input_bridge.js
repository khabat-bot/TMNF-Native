// Maps Browser KeyboardEvent & MouseEvent -> Win32 USER32 messages + DirectInput 8 scan codes

// Browser KeyboardEvent.code -> DirectInput DIK_* scan code
const CODE_TO_DIK = {
  Escape: 0x01, Digit1: 0x02, Digit2: 0x03, Digit3: 0x04, Digit4: 0x05, Digit5: 0x06,
  Digit6: 0x07, Digit7: 0x08, Digit8: 0x09, Digit9: 0x0A, Digit0: 0x0B, Minus: 0x0C,
  Equal: 0x0D, Backspace: 0x0E, Tab: 0x0F,
  KeyQ: 0x10, KeyW: 0x11, KeyE: 0x12, KeyR: 0x13, KeyT: 0x14, KeyY: 0x15, KeyU: 0x16, KeyI: 0x17, KeyO: 0x18, KeyP: 0x19,
  BracketLeft: 0x1A, BracketRight: 0x1B, Enter: 0x1C, ControlLeft: 0x1D,
  KeyA: 0x1E, KeyS: 0x1F, KeyD: 0x20, KeyF: 0x21, KeyG: 0x22, KeyH: 0x23, KeyJ: 0x24, KeyK: 0x25, KeyL: 0x26,
  Semicolon: 0x27, Quote: 0x28, Backquote: 0x29, ShiftLeft: 0x2A, Backslash: 0x2B,
  KeyZ: 0x2C, KeyX: 0x2D, KeyC: 0x2E, KeyV: 0x2F, KeyB: 0x30, KeyN: 0x31, KeyM: 0x32,
  Comma: 0x33, Period: 0x34, Slash: 0x35, ShiftRight: 0x36, NumpadMultiply: 0x37,
  AltLeft: 0x38, Space: 0x39, CapsLock: 0x3A,
  F1: 0x3B, F2: 0x3C, F3: 0x3D, F4: 0x3E, F5: 0x3F, F6: 0x40, F7: 0x41, F8: 0x42, F9: 0x43, F10: 0x44,
  F11: 0x57, F12: 0x58,
  NumpadEnter: 0x9C, ControlRight: 0x9D, AltRight: 0xB8,
  Home: 0xC7, ArrowUp: 0xC8, PageUp: 0xC9, ArrowLeft: 0xCB, ArrowRight: 0xCD,
  End: 0xCF, ArrowDown: 0xD0, PageDown: 0xD1, Insert: 0xD2, Delete: 0xD3,
};

// Browser KeyboardEvent.code -> Win32 VK_* code
const CODE_TO_VK = {
  Escape: 0x1B, Enter: 0x0D, NumpadEnter: 0x0D, Space: 0x20, Backspace: 0x08, Tab: 0x09, Delete: 0x2E,
  ArrowLeft: 0x25, ArrowUp: 0x26, ArrowRight: 0x27, ArrowDown: 0x28,
  ShiftLeft: 0x10, ShiftRight: 0x10, ControlLeft: 0x11, ControlRight: 0x11, AltLeft: 0x12, AltRight: 0x12,
  F1: 0x70, F2: 0x71, F3: 0x72, F4: 0x73, F5: 0x74, F6: 0x75, F7: 0x76, F8: 0x77, F9: 0x78, F10: 0x79, F11: 0x7A, F12: 0x7B,
};

function getVk(e) {
  if (CODE_TO_VK[e.code]) return CODE_TO_VK[e.code];
  if (e.code.startsWith('Key')) return e.code.charCodeAt(3);
  if (e.code.startsWith('Digit')) return e.code.charCodeAt(5);
  return e.keyCode & 0xFF;
}

export function attachInputBridge(canvas, runtime) {
  const pushMsg = (msg, wParam, lParam) => {
    if (!runtime.win32) return;
    runtime.win32.msgQueue.push({ hwnd: runtime.win32.mainHwnd, msg, wParam, lParam });
    if (runtime.win32.msgQueue.length > 256) runtime.win32.msgQueue.shift();
  };

  const toCanvasCoords = (e) => {
    const rect = canvas.getBoundingClientRect();
    const x = Math.max(0, Math.min(canvas.width - 1, Math.round((e.clientX - rect.left) * (canvas.width / Math.max(1, rect.width)))));
    const y = Math.max(0, Math.min(canvas.height - 1, Math.round((e.clientY - rect.top) * (canvas.height / Math.max(1, rect.height)))));
    return { x, y, lParam: ((y & 0xFFFF) << 16) | (x & 0xFFFF) };
  };

  let lastX = canvas.width / 2, lastY = canvas.height / 2;

  canvas.addEventListener('mousemove', (e) => {
    const { x, y, lParam } = toCanvasCoords(e);
    if (runtime.win32) { runtime.win32.cursorX = x; runtime.win32.cursorY = y; }
    if (runtime.dinput) {
      if (lastX !== null) {
        runtime.dinput.pushMouseAxis(0, x - lastX);
        runtime.dinput.pushMouseAxis(4, y - lastY);
      }
      lastX = x; lastY = y;
    }
    pushMsg(0x0200, e.buttons & 1 ? 1 : 0, lParam); // WM_MOUSEMOVE
  });

  canvas.addEventListener('mousedown', (e) => {
    if (runtime.openal) runtime.openal.unlock();
    const { lParam } = toCanvasCoords(e);
    if (runtime.dinput) runtime.dinput.pushMouseButton(e.button, true);
    if (runtime.win32) {
      if (e.button === 0) runtime.win32.keyState[0x01] = 1; // VK_LBUTTON
      if (e.button === 2) runtime.win32.keyState[0x02] = 1; // VK_RBUTTON
    }
    if (e.button === 0) pushMsg(0x0201, 1, lParam);      // WM_LBUTTONDOWN
    else if (e.button === 2) pushMsg(0x0204, 2, lParam); // WM_RBUTTONDOWN
    else if (e.button === 1) pushMsg(0x0207, 16, lParam); // WM_MBUTTONDOWN
  });

  window.addEventListener('mouseup', (e) => {
    const { lParam } = toCanvasCoords(e);
    if (runtime.dinput) runtime.dinput.pushMouseButton(e.button, false);
    if (runtime.win32) {
      if (e.button === 0) runtime.win32.keyState[0x01] = 0;
      if (e.button === 2) runtime.win32.keyState[0x02] = 0;
    }
    if (e.button === 0) pushMsg(0x0202, 0, lParam);      // WM_LBUTTONUP
    else if (e.button === 2) pushMsg(0x0205, 0, lParam); // WM_RBUTTONUP
    else if (e.button === 1) pushMsg(0x0208, 0, lParam); // WM_MBUTTONUP
  });

  canvas.addEventListener('wheel', (e) => {
    const delta = e.deltaY < 0 ? 120 : -120;
    if (runtime.dinput) runtime.dinput.pushMouseAxis(8, delta);
    const { lParam } = toCanvasCoords(e);
    pushMsg(0x020A, ((delta & 0xFFFF) << 16), lParam); // WM_MOUSEWHEEL
    e.preventDefault();
  }, { passive: false });

  canvas.addEventListener('contextmenu', (e) => e.preventDefault());

  // Direct touch -> mouse mapping on canvas so tapping TrackMania menus works immediately on iPhone/iPad
  const toTouchCoords = (touch) => {
    const rect = canvas.getBoundingClientRect();
    const x = Math.max(0, Math.min(canvas.width - 1, Math.round((touch.clientX - rect.left) * (canvas.width / Math.max(1, rect.width)))));
    const y = Math.max(0, Math.min(canvas.height - 1, Math.round((touch.clientY - rect.top) * (canvas.height / Math.max(1, rect.height)))));
    return { x, y, lParam: ((y & 0xFFFF) << 16) | (x & 0xFFFF) };
  };
  let activeCanvasTouchId = null;

  canvas.addEventListener('touchstart', (e) => {
    if (runtime.openal) runtime.openal.unlock();
    if (activeCanvasTouchId !== null || e.changedTouches.length === 0) return;
    const t = e.changedTouches[0];
    activeCanvasTouchId = t.identifier;
    e.preventDefault();
    const { x, y, lParam } = toTouchCoords(t);
    if (runtime.win32) {
      runtime.win32.cursorX = x;
      runtime.win32.cursorY = y;
      runtime.win32.keyState[0x01] = 1; // VK_LBUTTON
    }
    if (runtime.dinput) {
      if (lastX !== null) {
        runtime.dinput.pushMouseAxis(0, x - lastX, e.timeStamp);
        runtime.dinput.pushMouseAxis(4, y - lastY, e.timeStamp);
      }
      lastX = x; lastY = y;
      runtime.dinput.pushMouseButton(0, true, e.timeStamp);
    }
    pushMsg(0x0200, 1, lParam); // WM_MOUSEMOVE
    pushMsg(0x0201, 1, lParam); // WM_LBUTTONDOWN
  }, { passive: false });

  canvas.addEventListener('touchmove', (e) => {
    if (activeCanvasTouchId === null) return;
    for (let i = 0; i < e.changedTouches.length; i++) {
      const t = e.changedTouches[i];
      if (t.identifier !== activeCanvasTouchId) continue;
      e.preventDefault();
      const { x, y, lParam } = toTouchCoords(t);
      if (runtime.win32) { runtime.win32.cursorX = x; runtime.win32.cursorY = y; }
      if (runtime.dinput) {
        if (lastX !== null) {
          runtime.dinput.pushMouseAxis(0, x - lastX, e.timeStamp);
          runtime.dinput.pushMouseAxis(4, y - lastY, e.timeStamp);
        }
        lastX = x; lastY = y;
      }
      pushMsg(0x0200, 1, lParam); // WM_MOUSEMOVE
      break;
    }
  }, { passive: false });

  const endCanvasTouch = (e) => {
    if (activeCanvasTouchId === null) return;
    for (let i = 0; i < e.changedTouches.length; i++) {
      const t = e.changedTouches[i];
      if (t.identifier !== activeCanvasTouchId) continue;
      activeCanvasTouchId = null;
      e.preventDefault();
      const { x, y, lParam } = toTouchCoords(t);
      if (runtime.win32) {
        runtime.win32.cursorX = x;
        runtime.win32.cursorY = y;
        runtime.win32.keyState[0x01] = 0;
      }
      if (runtime.dinput) runtime.dinput.pushMouseButton(0, false, e.timeStamp);
      pushMsg(0x0202, 0, lParam); // WM_LBUTTONUP
      break;
    }
  };
  canvas.addEventListener('touchend', endCanvasTouch, { passive: false });
  canvas.addEventListener('touchcancel', endCanvasTouch, { passive: false });

  // Virtual key emitter for mobile touch joystick & action buttons (shares exact DirectInput8 + Win32 path)
  const virtualDown = new Set();
  const codeToVk = (code) => {
    if (CODE_TO_VK[code]) return CODE_TO_VK[code];
    if (code.startsWith('Key')) return code.charCodeAt(3);
    if (code.startsWith('Digit')) return code.charCodeAt(5);
    return 0;
  };
  const setVirtualKey = (code, down, ts = performance.now()) => {
    const isDown = !!down;
    if (isDown) {
      if (virtualDown.has(code)) return;
      virtualDown.add(code);
      if (runtime.openal) runtime.openal.unlock();
    } else {
      if (!virtualDown.has(code)) return;
      virtualDown.delete(code);
    }
    const dik = CODE_TO_DIK[code];
    const vk = codeToVk(code);
    if (runtime.dinput && dik !== undefined) runtime.dinput.pushKey(dik, isDown, ts);
    if (runtime.win32 && vk) runtime.win32.keyState[vk] = isDown ? 1 : 0;
    if (isDown) pushMsg(0x0100, vk, 1 | ((dik || 0) << 16));
    else pushMsg(0x0101, vk, 0xC0000001 | ((dik || 0) << 16));
  };
  const tapVirtualKey = (code, holdMs = 80) => {
    setVirtualKey(code, true);
    setTimeout(() => setVirtualKey(code, false), holdMs);
  };

  const GAME_NO_REPEAT = new Set([
    'ArrowUp', 'ArrowDown', 'ArrowLeft', 'ArrowRight', 'Space',
    'ShiftLeft', 'ShiftRight', 'ControlLeft', 'ControlRight', 'AltLeft', 'AltRight',
    'Enter', 'NumpadEnter', 'Escape', 'KeyW', 'KeyA', 'KeyS', 'KeyD', 'KeyR', 'Delete',
  ]);

  window.addEventListener('keydown', (e) => {
    if (runtime.openal) runtime.openal.unlock();
    const dik = CODE_TO_DIK[e.code];
    const vk = getVk(e);
    if (['ArrowUp', 'ArrowDown', 'ArrowLeft', 'ArrowRight', 'Space', 'Tab', 'Backspace'].includes(e.code)) {
      e.preventDefault();
    }
    // Never feed OS key-repeat into DirectInput (causes queue lag while holding steering/gas!)
    if (!e.repeat) {
      if (runtime.dinput && dik !== undefined) runtime.dinput.pushKey(dik, true, e.timeStamp);
      if (runtime.win32 && vk) runtime.win32.keyState[vk] = 1;
      pushMsg(0x0100, vk, 1 | ((dik || 0) << 16)); // WM_KEYDOWN
    } else if (!GAME_NO_REPEAT.has(e.code)) {
      pushMsg(0x0100, vk, 0x40000001 | ((dik || 0) << 16)); // WM_KEYDOWN (repeat bit set)
    }
    if (e.key && e.key.length === 1 && !e.ctrlKey && !e.metaKey && (!e.repeat || !GAME_NO_REPEAT.has(e.code))) {
      pushMsg(0x0102, e.key.charCodeAt(0), 1); // WM_CHAR
    }
  }, { capture: true });

  window.addEventListener('keyup', (e) => {
    const dik = CODE_TO_DIK[e.code];
    const vk = getVk(e);
    if (runtime.dinput && dik !== undefined) runtime.dinput.pushKey(dik, false, e.timeStamp);
    if (runtime.win32 && vk) runtime.win32.keyState[vk] = 0;
    pushMsg(0x0101, vk, 0xC0000001 | ((dik || 0) << 16)); // WM_KEYUP
  }, { capture: true });

  // Prevent stuck keys on tab switch / focus loss
  const releaseAll = () => {
    virtualDown.clear();
    activeCanvasTouchId = null;
    runtime.dinput?.releaseAllKeys();
    if (runtime.win32?.keyState) runtime.win32.keyState.fill(0);
  };
  window.addEventListener('blur', releaseAll);
  document.addEventListener('visibilitychange', () => {
    if (document.hidden) releaseAll();
  });

  return { setVirtualKey, tapVirtualKey, releaseAll };
}
