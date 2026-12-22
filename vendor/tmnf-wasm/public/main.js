import { VirtualFS } from './src/runtime/vfs.js';
import { BrowserDiskBackend } from './src/runtime/browser_vfs.js';
import { TmWasmRuntime } from './src/runtime/engine.js';
import { WebGL2D3D9Renderer } from './src/runtime/webgl2_renderer.js';
import { attachInputBridge } from './src/runtime/input_bridge.js';
import {
  loadInstalledGameMeta,
  loadChecksumCacheXml,
  readGameBinary,
  openAllOpfsGameFiles,
  loadAllUserDataFiles,
  saveUserDataFile,
  removeUserDataFile,
  clearInstalledGameData,
} from './src/runtime/opfs_store.js';

const stage = document.getElementById('stage');
const canvas = document.getElementById('glCanvas');
const overlay = document.getElementById('overlay');
const loadStatus = document.getElementById('loadStatus');
const loadBar = document.getElementById('loadBar');
const progressWrap = document.getElementById('progressWrap');
const errorMsg = document.getElementById('errorMsg');
const btnStart = document.getElementById('btnStart');
const btnStats = document.getElementById('btnStats');
const statsOverlay = document.getElementById('statsOverlay');
const btnAudio = document.getElementById('btnAudio');
const btnFullscreen = document.getElementById('btnFullscreen');
const btnImmersive = document.getElementById('btnImmersive');
const btnImmersiveMenu = document.getElementById('btnImmersiveMenu');
const btnPause = document.getElementById('btnPause');
const btnMobilePause = document.getElementById('btnMobilePause');
const btnMenu = document.getElementById('btnMenu');
const controlsDrawer = document.getElementById('controlsDrawer');
const menuBackdrop = document.getElementById('menuBackdrop');
const selRes = document.getElementById('selRes');
const optAutoRes = document.getElementById('optAutoRes');
const optCustomGroup = document.getElementById('optCustomGroup');
const optCustomAction = document.getElementById('optCustomAction');
const customResPopover = document.getElementById('customResPopover');
const inputCustomW = document.getElementById('inputCustomW');
const inputCustomH = document.getElementById('inputCustomH');
const customResErr = document.getElementById('customResErr');
const btnApplyCustomRes = document.getElementById('btnApplyCustomRes');
const btnCancelCustomRes = document.getElementById('btnCancelCustomRes');
const selQuality = document.getElementById('selQuality');
const selAA = document.getElementById('selAA');
const selTouch = document.getElementById('selTouch');
const touchControls = document.getElementById('touchControls');
const touchJoystick = document.getElementById('touchJoystick');
const touchJoystickKnob = document.getElementById('touchJoystickKnob');
const joyDirLeft = document.getElementById('joyDirLeft');
const joyDirRight = document.getElementById('joyDirRight');
const btnTouchCam = document.getElementById('btnTouchCam');

const dropzone = document.getElementById('dropzone');
const installedCard = document.getElementById('installedCard');
const installedInfo = document.getElementById('installedInfo');
const btnPickExe = document.getElementById('btnPickExe');
const btnReimport = document.getElementById('btnReimport');
const inputExe = document.getElementById('inputExe');
const btnSetupOnline = document.getElementById('btnSetupOnline');
const onlinePanel = document.getElementById('onlinePanel');
const onlineStatusPill = document.getElementById('onlineStatusPill');
const linkRelayDownload = document.getElementById('linkRelayDownload');
const inputRelay = document.getElementById('inputRelay');
const btnVerifyRelay = document.getElementById('btnVerifyRelay');
const btnClearRelay = document.getElementById('btnClearRelay');
const relayMsg = document.getElementById('relayMsg');

const stFps = document.getElementById('stFps');
const stAdvFps = document.getElementById('stAdvFps');
const stMips = document.getElementById('stMips');
const stDraws = document.getElementById('stDraws');
const stLat = document.getElementById('stLat');
const stJit = document.getElementById('stJit');
const stShaders = document.getElementById('stShaders');
const stTex = document.getElementById('stTex');
const stInsn = document.getElementById('stInsn');

function isMobileDevice() {
  const ua = navigator.userAgent || '';
  const isIos = /iPhone|iPad|iPod/i.test(ua) || (navigator.platform === 'MacIntel' && navigator.maxTouchPoints > 1);
  const isAndroid = /Android|Mobile/i.test(ua);
  const coarse = window.matchMedia?.('(pointer: coarse)')?.matches || false;
  const shortSide = Math.min(window.screen?.width || 1920, window.screen?.height || 1080);
  return isIos || isAndroid || (coarse && shortSide <= 900);
}

function isPhoneDevice() {
  if (!isMobileDevice()) return false;
  const shortSide = Math.min(window.screen?.width || 1920, window.screen?.height || 1080);
  return shortSide <= 540 || /iPhone|iPod/i.test(navigator.userAgent || '');
}

const params = new URLSearchParams(window.location.search);
const savedRes = (params.get('res') || localStorage.getItem('tmnf_res') || '').trim().toLowerCase();
const savedQuality = params.get('quality') || localStorage.getItem('tmnf_quality') || (isPhoneDevice() ? 'pc1' : 'pc2');
const savedAA = params.get('aa') || localStorage.getItem('tmnf_aa') || 'auto';
const savedTouch = (params.get('touch') || localStorage.getItem('tmnf_touch') || 'auto').trim().toLowerCase();
const savedRelay = (params.get('relay') ?? localStorage.getItem('tmnf_relay') ?? '').trim();

function parseWxH(str) {
  const m = String(str || '').trim().match(/^(\d{3,4})\s*[x×]\s*(\d{3,4})$/i);
  if (!m) return null;
  // Direct3D 9 / TmForever.exe requires even dimensions (odd heights cause mode fallback!)
  const width = parseInt(m[1], 10) & ~1;
  const height = parseInt(m[2], 10) & ~1;
  if (width < 320 || width > 7680 || height < 240 || height > 4320) return null;
  return { width, height };
}

// Detect exact fullscreen Retina resolution on desktop, and crisp landscape resolution on iPhone/mobile
function resolveAutoResolution() {
  const sw = Math.round(window.screen?.width || 1920);
  const sh = Math.round(window.screen?.height || 1080);
  const dpr = Math.max(1, Math.min(3, window.devicePixelRatio || 1));

  // Mobile / iPhone: iOS always reports portrait screen.width x screen.height even in landscape,
  // and TmForever.exe requires a landscape aspect ratio. Pick a crisp landscape resolution
  // matching the phone's screen aspect (clamped to 16:10..21:9) within mobile GPU/RAM budgets!
  if (isMobileDevice()) {
    const longSide = Math.max(sw, sh);
    const shortSide = Math.max(1, Math.min(sw, sh));
    const aspect = Math.max(16 / 10, Math.min(21 / 9, longSide / shortSide));
    const maxW = isPhoneDevice() ? 1280 : 1600;
    const targetW = Math.max(640, Math.min(maxW, Math.round(longSide * Math.min(2, dpr)) & ~1));
    const w = Math.max(960, targetW) & ~1;
    const h = Math.max(480, Math.round(w / aspect) & ~1);
    return { width: w, height: h, retina: false, mobile: true };
  }

  const logical = `${sw}x${sh}`;
  // Apple Silicon notched displays: hardware fullscreen below camera notch is exact 16:10 Retina
  if (dpr >= 1.5) {
    if (logical === '1512x982' || logical === '1800x1169' || logical === '1352x878' || logical === '1147x745' || logical === '1512x945' || logical === '1800x1125') {
      return { width: 3024, height: 1890, retina: true };
    }
    if (logical === '1728x1117' || logical === '2056x1329' || logical === '1496x967' || logical === '1312x848' || logical === '1728x1080') {
      return { width: 3456, height: 2160, retina: true };
    }
    if (logical === '1440x932' || logical === '1710x1107' || logical === '1280x828' || logical === '1440x900') {
      return { width: 2880, height: 1800, retina: true };
    }
    if (logical === '1470x956' || logical === '1280x832' || logical === '1024x666') {
      return { width: 2560, height: 1600, retina: true };
    }
  }
  let w = Math.round(sw * dpr) & ~1;
  let h = Math.round(sh * dpr) & ~1;
  // Cap auto resolution to 4K UHD bounds while preserving exact aspect ratio
  if (w > 3840 || h > 2160) {
    const scale = Math.min(3840 / w, 2160 / h);
    w = Math.round(w * scale) & ~1;
    h = Math.round(h * scale) & ~1;
  }
  w = Math.max(640, w);
  h = Math.max(480, h);
  return { width: w, height: h, retina: dpr >= 1.5 };
}

function updateAutoResLabel() {
  if (!optAutoRes) return;
  const a = resolveAutoResolution();
  const tag = a.mobile ? ' Mobile' : (a.retina ? ' Retina' : '');
  optAutoRes.textContent = `Auto (${a.width}×${a.height}${tag})`;
}
updateAutoResLabel();

// Migrate legacy notched / More Space saved presets cleanly to Retina 16:10 presets
const LEGACY_RES_MAP = {
  '1800x1169': '3024x1890',
  '1512x982': '3024x1890',
  '1512x945': '3024x1890',
  '1728x1117': '3456x2160',
  '1792x1120': '3456x2160',
  '1710x1107': '2880x1800',
  '1440x932': '2880x1800',
  '1470x956': '2560x1600',
};
const migratedSavedRes = LEGACY_RES_MAP[savedRes] || savedRes;

function ensureCustomOption(w, h) {
  if (!optCustomGroup || !optCustomAction) return null;
  const val = `${w}x${h}`;
  let opt = document.getElementById('optCustomActive');
  if (!opt) {
    opt = document.createElement('option');
    opt.id = 'optCustomActive';
    optCustomGroup.insertBefore(opt, optCustomAction);
  }
  opt.value = val;
  opt.textContent = `Custom (${w}×${h})`;
  return opt;
}

if (selRes) {
  if (!migratedSavedRes || migratedSavedRes === 'auto') {
    selRes.value = 'auto';
  } else if (Array.from(selRes.options).some((o) => o.value === migratedSavedRes && o.value !== 'custom')) {
    selRes.value = migratedSavedRes;
  } else {
    const parsed = parseWxH(migratedSavedRes);
    if (parsed) {
      ensureCustomOption(parsed.width, parsed.height);
      selRes.value = `${parsed.width}x${parsed.height}`;
    } else {
      selRes.value = 'auto';
    }
  }
}
let lastConfirmedRes = selRes?.value || 'auto';
if (selQuality && Array.from(selQuality.options).some((o) => o.value === savedQuality)) selQuality.value = savedQuality;
if (selAA && Array.from(selAA.options).some((o) => o.value === savedAA)) selAA.value = savedAA;
if (selTouch && Array.from(selTouch.options).some((o) => o.value === savedTouch)) selTouch.value = savedTouch;
if (inputRelay) inputRelay.value = savedRelay;

// Universal Actually Portable Executable (Cosmopolitan APE) runs on Windows, macOS & Linux
if (linkRelayDownload) {
  linkRelayDownload.href = 'https://github.com/rstreefland/tmnf-wasm/releases/latest/download/tmnf-relay.com';
}

function updateOnlineStatusUI(urlStr, verified = false) {
  if (!onlineStatusPill) return;
  const clean = (urlStr || '').trim();
  if (clean) {
    onlineStatusPill.textContent = verified ? 'Online Ready' : 'Online (Saved)';
    onlineStatusPill.classList.add('connected');
  } else {
    onlineStatusPill.textContent = 'Offline';
    onlineStatusPill.classList.remove('connected');
  }
}
updateOnlineStatusUI(savedRelay, false);

btnSetupOnline?.addEventListener('click', () => {
  if (!onlinePanel) return;
  const open = onlinePanel.classList.toggle('hidden') === false;
  btnSetupOnline.classList.toggle('active', open);
});

async function verifyAndSaveRelay() {
  const raw = (inputRelay?.value || '').trim().replace(/\/+$/, '');
  if (!raw) {
    localStorage.removeItem('tmnf_relay');
    updateOnlineStatusUI('', false);
    if (relayMsg) { relayMsg.textContent = 'Switched to offline play.'; relayMsg.className = 'relay-msg'; }
    return;
  }
  let parsed;
  try {
    parsed = new URL(raw);
  } catch {
    if (relayMsg) { relayMsg.textContent = 'Please paste the address shown by the helper (e.g. http://127.0.0.1:8090).'; relayMsg.className = 'relay-msg err'; }
    return;
  }
  const clean = `${parsed.protocol}//${parsed.host}${parsed.pathname.replace(/\/+$/, '')}`;
  if (inputRelay) inputRelay.value = clean;
  if (relayMsg) { relayMsg.textContent = 'Connecting...'; relayMsg.className = 'relay-msg'; }
  try {
    const resp = await fetch(`${clean}/health`, { cache: 'no-store' });
    const data = await resp.json();
    if (resp.ok && data && data.ok) {
      localStorage.setItem('tmnf_relay', clean);
      updateOnlineStatusUI(clean, true);
      if (relayMsg) { relayMsg.textContent = 'Connected! Online multiplayer is ready.'; relayMsg.className = 'relay-msg ok'; }
      appendLog(`[Net] Verified online relay at ${clean}`);
      return;
    }
    throw new Error(`HTTP ${resp.status}`);
  } catch {
    localStorage.setItem('tmnf_relay', clean);
    updateOnlineStatusUI(clean, false);
    if (relayMsg) {
      relayMsg.textContent = `Couldn't reach the helper at ${clean}. Make sure it's running and try again.`;
      relayMsg.className = 'relay-msg err';
    }
  }
}

btnVerifyRelay?.addEventListener('click', verifyAndSaveRelay);
inputRelay?.addEventListener('keydown', (e) => {
  if (e.key === 'Enter') verifyAndSaveRelay();
});
btnClearRelay?.addEventListener('click', () => {
  if (inputRelay) inputRelay.value = '';
  localStorage.removeItem('tmnf_relay');
  updateOnlineStatusUI('', false);
  if (relayMsg) { relayMsg.textContent = 'Switched to offline play.'; relayMsg.className = 'relay-msg'; }
});

function getSelectedConfig() {
  const rawVal = selRes?.value || 'auto';
  const resVal = rawVal === 'custom' ? lastConfirmedRes : rawVal;
  const parsed = resVal === 'auto' ? resolveAutoResolution() : (parseWxH(resVal) || resolveAutoResolution());
  const width = parsed.width;
  const height = parsed.height;
  const quality = selQuality?.value || 'pc2';
  const aa = selAA?.value || 'auto';
  const relayUrl = (inputRelay?.value || '').trim().replace(/\/+$/, '');
  return { resVal, width, height, quality, aa, relayUrl };
}

function updateFullscreenFit() {
  const isFs = !!document.fullscreenElement;
  const isImm = document.body.classList.contains('immersive');
  if (!isFs && !isImm) {
    canvas.classList.remove('fs-fill');
    return;
  }
  const cw = canvas.width || 16;
  const ch = canvas.height || 10;
  const vw = window.innerWidth || 16;
  const vh = window.innerHeight || 10;
  const cAspect = cw / ch;
  const vAspect = vw / vh;
  // Eliminate tiny black bars caused by notch/safe-area differences (<= 4.5% desktop, <= 7% mobile immersive)
  const relDiff = Math.abs(vAspect - cAspect) / vAspect;
  canvas.classList.toggle('fs-fill', relDiff <= (isImm ? 0.07 : 0.045));
}

function applyCanvasSize(w, h) {
  canvas.width = w;
  canvas.height = h;
  canvas.style.setProperty('--aspect', `${w} / ${h}`);
  updateFullscreenFit();
}
document.addEventListener('fullscreenchange', updateFullscreenFit);
window.addEventListener('resize', () => {
  updateAutoResLabel();
  updateImmersiveMode();
  updateFullscreenFit();
  updateTouchControlsVisibility();
});
{
  const cfg = getSelectedConfig();
  applyCanvasSize(cfg.width, cfg.height);
}

function commitSettingsChange() {
  const cfg = getSelectedConfig();
  lastConfirmedRes = cfg.resVal;
  localStorage.setItem('tmnf_res', cfg.resVal);
  localStorage.setItem('tmnf_quality', cfg.quality);
  localStorage.setItem('tmnf_aa', cfg.aa);
  applyCanvasSize(cfg.width, cfg.height);
  if (runtime) {
    const url = new URL(window.location.href);
    url.searchParams.set('res', cfg.resVal);
    url.searchParams.set('quality', cfg.quality);
    url.searchParams.set('aa', cfg.aa);
    if (cfg.relayUrl) url.searchParams.set('relay', cfg.relayUrl);
    else url.searchParams.delete('relay');
    window.location.href = url.toString();
  }
}

function openCustomResPopover() {
  if (!customResPopover) return;
  const cfg = getSelectedConfig();
  if (inputCustomW) inputCustomW.value = String(cfg.width);
  if (inputCustomH) inputCustomH.value = String(cfg.height);
  if (customResErr) customResErr.textContent = '';
  customResPopover.classList.remove('hidden');
  inputCustomW?.focus();
  inputCustomW?.select();
}

function closeCustomResPopover(restoreSelection = true) {
  if (!customResPopover || customResPopover.classList.contains('hidden')) return;
  customResPopover.classList.add('hidden');
  if (restoreSelection && selRes && selRes.value === 'custom') {
    selRes.value = lastConfirmedRes;
  }
}

function applyCustomResolution() {
  const rawW = parseInt(inputCustomW?.value || '', 10);
  const rawH = parseInt(inputCustomH?.value || '', 10);
  if (!Number.isFinite(rawW) || !Number.isFinite(rawH) || rawW < 320 || rawW > 7680 || rawH < 240 || rawH > 4320) {
    if (customResErr) customResErr.textContent = 'Enter a width (320–7680) and height (240–4320).';
    return;
  }
  const w = rawW & ~1;
  const h = rawH & ~1;
  const val = `${w}x${h}`;
  // If it matches an existing preset option, select that preset; otherwise use Custom (WxH)
  const existingPreset = selRes && Array.from(selRes.options).find(
    (o) => o.value === val && o.id !== 'optCustomActive' && o.value !== 'custom'
  );
  if (existingPreset) {
    selRes.value = val;
  } else {
    ensureCustomOption(w, h);
    if (selRes) selRes.value = val;
  }
  closeCustomResPopover(false);
  commitSettingsChange();
}

selRes?.addEventListener('change', () => {
  if (selRes.value === 'custom') {
    openCustomResPopover();
    return;
  }
  closeCustomResPopover(false);
  commitSettingsChange();
});

btnApplyCustomRes?.addEventListener('click', applyCustomResolution);
btnCancelCustomRes?.addEventListener('click', () => closeCustomResPopover(true));
for (const inp of [inputCustomW, inputCustomH]) {
  inp?.addEventListener('keydown', (e) => {
    if (e.key === 'Enter') { e.preventDefault(); applyCustomResolution(); }
    else if (e.key === 'Escape') { e.preventDefault(); closeCustomResPopover(true); }
  });
}
document.addEventListener('mousedown', (e) => {
  if (!customResPopover || customResPopover.classList.contains('hidden')) return;
  const field = document.getElementById('resField');
  if (field && !field.contains(e.target)) closeCustomResPopover(true);
});

for (const el of [selQuality, selAA]) {
  el?.addEventListener('change', commitSettingsChange);
}

function setMenuOpen(open) {
  if (!controlsDrawer) return;
  const isOpen = !!open;
  controlsDrawer.classList.toggle('open', isOpen);
  menuBackdrop?.classList.toggle('open', isOpen);
  btnMenu?.classList.toggle('open', isOpen);
  btnMenu?.setAttribute('aria-expanded', isOpen ? 'true' : 'false');
  btnImmersiveMenu?.classList.toggle('open', isOpen);
  btnImmersiveMenu?.setAttribute('aria-expanded', isOpen ? 'true' : 'false');
  if (!isOpen) closeCustomResPopover(true);
}

btnMenu?.addEventListener('click', () => {
  setMenuOpen(!controlsDrawer?.classList.contains('open'));
});
btnImmersiveMenu?.addEventListener('click', () => {
  setMenuOpen(!controlsDrawer?.classList.contains('open'));
});
menuBackdrop?.addEventListener('click', () => setMenuOpen(false));
window.addEventListener('keydown', (e) => {
  if (e.key === 'Escape' && controlsDrawer?.classList.contains('open')) {
    setMenuOpen(false);
  }
});

let runtime = null;
let inputBridge = null;
let gameStarted = false;
let paused = false;
let muted = false;
let installedMeta = null;
let importing = false;
// 'auto' auto-hides the top header bar while playing in mobile landscape; user can toggle 'on'/'off' anytime
let immersivePref = localStorage.getItem('tmnf_immersive') || 'auto';

function updateImmersiveMode() {
  const mobileNow = isMobileDevice() || window.innerWidth <= 960;
  const isLandscape = window.innerWidth > window.innerHeight;
  let active = false;
  if (gameStarted && mobileNow) {
    if (immersivePref === 'on') active = true;
    else if (immersivePref === 'off') active = false;
    else active = isLandscape;
  }
  document.body.classList.toggle('immersive', active);
  if (btnImmersive) {
    btnImmersive.textContent = active ? 'Show Top Bar' : 'Hide Top Bar';
    btnImmersive.classList.toggle('active', active);
  }
  updateFullscreenFit();
}

btnImmersive?.addEventListener('click', () => {
  const cur = document.body.classList.contains('immersive');
  immersivePref = cur ? 'off' : 'on';
  localStorage.setItem('tmnf_immersive', immersivePref);
  updateImmersiveMode();
  setMenuOpen(false);
});

function updateTouchControlsVisibility() {
  if (!touchControls) return;
  const mode = selTouch?.value || 'auto';
  const show = gameStarted && (mode === 'on' || (mode === 'auto' && isMobileDevice()));
  touchControls.classList.toggle('hidden', !show);
}

selTouch?.addEventListener('change', () => {
  localStorage.setItem('tmnf_touch', selTouch.value);
  updateTouchControlsVisibility();
});

// Hide Fullscreen button on browsers that don't support Fullscreen API (e.g. iOS Safari on iPhone)
if (btnFullscreen && !(stage?.requestFullscreen || stage?.webkitRequestFullscreen)) {
  btnFullscreen.style.display = 'none';
}

function syncPauseButtons() {
  const label = paused ? 'Resume' : 'Pause';
  if (btnPause) btnPause.textContent = label;
  if (btnMobilePause) btnMobilePause.textContent = label;
}

// ---- Steering Joystick (bottom-right, horizontal steer only) + Brake/Gas Pedals (bottom-left) + Quick Actions ----
function initMobileTouchControls() {
  if (touchJoystick && touchJoystickKnob) {
    let activePtr = null;
    const joyState = { ArrowLeft: false, ArrowRight: false };

    const applySteer = (left, right, ts) => {
      if (joyState.ArrowLeft !== left) { joyState.ArrowLeft = left; inputBridge?.setVirtualKey('ArrowLeft', left, ts); }
      if (joyState.ArrowRight !== right) { joyState.ArrowRight = right; inputBridge?.setVirtualKey('ArrowRight', right, ts); }
      joyDirLeft?.classList.toggle('on', left);
      joyDirRight?.classList.toggle('on', right);
    };

    const updateStick = (clientX, ts) => {
      const rect = touchJoystick.getBoundingClientRect();
      const cx = rect.left + rect.width * 0.5;
      const knobW = touchJoystickKnob.offsetWidth || 56;
      const maxX = Math.max(24, (rect.width - knobW) * 0.5 - 8);
      const dx = Math.max(-maxX, Math.min(maxX, clientX - cx));
      touchJoystickKnob.style.transform = `translate3d(${dx.toFixed(1)}px, 0px, 0)`;
      const nx = dx / maxX;
      // Clean horizontal steering deadzone — vertical thumb drift never affects steering or gas/brake!
      const left = nx <= -0.14;
      const right = nx >= 0.14;
      applySteer(left, right, ts);
    };

    const resetStick = (ts = performance.now()) => {
      activePtr = null;
      touchJoystick.classList.remove('active');
      touchJoystickKnob.style.transform = 'translate3d(0px, 0px, 0px)';
      applySteer(false, false, ts);
    };

    touchJoystick.addEventListener('pointerdown', (e) => {
      if (activePtr !== null) return;
      e.preventDefault();
      e.stopPropagation();
      activePtr = e.pointerId;
      try { touchJoystick.setPointerCapture(e.pointerId); } catch {}
      touchJoystick.classList.add('active');
      updateStick(e.clientX, e.timeStamp);
    });
    touchJoystick.addEventListener('pointermove', (e) => {
      if (e.pointerId !== activePtr) return;
      e.preventDefault();
      updateStick(e.clientX, e.timeStamp);
    });
    const endStick = (e) => {
      if (e.pointerId !== activePtr) return;
      e.preventDefault();
      resetStick(e.timeStamp);
    };
    touchJoystick.addEventListener('pointerup', endStick);
    touchJoystick.addEventListener('pointercancel', endStick);
    touchJoystick.addEventListener('lostpointercapture', () => {
      if (activePtr !== null) resetStick();
    });
    window.addEventListener('blur', () => resetStick());
    document.addEventListener('visibilitychange', () => {
      if (document.hidden) resetStick();
    });
  }

  // Pedals (Gas / Brake) + Quick Track Actions (Respawn / Restart / Menu) — each supports independent multi-touch!
  for (const btn of document.querySelectorAll('#touchControls [data-key]')) {
    const code = btn.getAttribute('data-key');
    let ptrId = null;
    const release = (ts) => {
      if (ptrId === null) return;
      ptrId = null;
      btn.classList.remove('pressed');
      inputBridge?.setVirtualKey(code, false, ts);
    };
    btn.addEventListener('pointerdown', (e) => {
      if (ptrId !== null) return;
      e.preventDefault();
      e.stopPropagation();
      ptrId = e.pointerId;
      try { btn.setPointerCapture(e.pointerId); } catch {}
      btn.classList.add('pressed');
      inputBridge?.setVirtualKey(code, true, e.timeStamp);
    });
    btn.addEventListener('pointerup', (e) => { if (e.pointerId === ptrId) { e.preventDefault(); release(e.timeStamp); } });
    btn.addEventListener('pointercancel', (e) => { if (e.pointerId === ptrId) release(e.timeStamp); });
    btn.addEventListener('lostpointercapture', () => release(performance.now()));
    window.addEventListener('blur', () => release(performance.now()));
    document.addEventListener('visibilitychange', () => { if (document.hidden) release(performance.now()); });
  }

  // Camera cycler button (Cam 1 -> Cam 2 -> Cam 3)
  if (btnTouchCam) {
    let camIdx = 1;
    btnTouchCam.addEventListener('pointerdown', (e) => {
      e.preventDefault();
      e.stopPropagation();
      camIdx = (camIdx % 3) + 1;
      btnTouchCam.textContent = `Cam ${camIdx}`;
      btnTouchCam.classList.add('pressed');
      inputBridge?.tapVirtualKey(`Digit${camIdx}`, 90);
      setTimeout(() => btnTouchCam.classList.remove('pressed'), 120);
    });
  }
}
initMobileTouchControls();

function appendLog(msg) {
  console.log(msg);
}

function showError(msg) {
  if (!errorMsg) return;
  if (msg) {
    errorMsg.textContent = msg;
    errorMsg.classList.remove('hidden');
  } else {
    errorMsg.textContent = '';
    errorMsg.classList.add('hidden');
  }
}

function setProgress(pct, text, visible = true) {
  if (progressWrap) progressWrap.classList.toggle('hidden', !visible);
  loadBar.style.width = `${Math.max(0, Math.min(100, pct))}%`;
  if (text && loadStatus) loadStatus.textContent = text;
}

btnStats?.addEventListener('click', () => {
  if (!statsOverlay) return;
  const open = statsOverlay.classList.toggle('hidden') === false;
  btnStats.classList.toggle('active', open);
  setMenuOpen(false);
});

btnAudio.addEventListener('click', () => {
  muted = !muted;
  btnAudio.textContent = muted ? 'Sound: Off' : 'Sound: On';
  if (runtime?.openal) runtime.openal.setMuted(muted);
});

btnFullscreen.addEventListener('click', () => {
  const target = stage || canvas;
  setMenuOpen(false);
  if (!document.fullscreenElement) (target.requestFullscreen || target.webkitRequestFullscreen)?.call(target);
  else (document.exitFullscreen || document.webkitExitFullscreen)?.call(document);
});

const togglePause = () => {
  paused = !paused;
  syncPauseButtons();
};
btnPause.addEventListener('click', () => { togglePause(); setMenuOpen(false); });
btnMobilePause?.addEventListener('click', togglePause);

// ---- Optional Service Worker Registration (best-effort; primary VFS reads use direct OPFS Blob URLs) ----
async function ensureServiceWorkerReady() {
  if (!('serviceWorker' in navigator)) return;
  try {
    const swUrl = new URL('./sw.js', window.location.href).href;
    const reg = await navigator.serviceWorker.register(swUrl);
    await navigator.serviceWorker.ready;
    if (reg.active) reg.active.postMessage({ type: 'clear-cache' });
  } catch {}
}

function showInstalledState(meta) {
  installedMeta = meta;
  const mb = ((meta.totalBytes || 0) / 1048576).toFixed(0);
  installedInfo.textContent = `Saved on this device · ${mb} MB`;
  dropzone.classList.add('hidden');
  installedCard.classList.remove('hidden');
  btnStart.disabled = false;
  btnStart.textContent = 'Play TrackMania';
  showError('');
  setProgress(0, '', false);
}

function showImportState() {
  installedMeta = null;
  dropzone.classList.remove('hidden');
  installedCard.classList.add('hidden');
  btnStart.disabled = true;
  btnStart.textContent = 'Play TrackMania';
  setProgress(0, '', false);
}

async function runImportWorker(payload) {
  if (importing) return;
  importing = true;
  btnStart.disabled = true;
  btnPickExe.disabled = true;
  showError('');
  setProgress(2, 'Preparing game files...', true);
  appendLog(`[Import] Starting ${payload.file.name}...`);

  const workerUrl = new URL('./src/runtime/import_worker.js', window.location.href);
  const worker = new Worker(workerUrl, { type: 'module' });

  return new Promise((resolve) => {
    worker.onmessage = (ev) => {
      const m = ev.data || {};
      if (m.type === 'progress') {
        setProgress(m.pct, m.text, true);
      } else if (m.type === 'done') {
        worker.terminate();
        importing = false;
        btnPickExe.disabled = false;
        appendLog(`[Import] Extracted ${m.meta.fileCount} files (${(m.meta.totalBytes / 1048576).toFixed(0)} MB) in ${m.secs}s!`);
        if (navigator.serviceWorker?.controller) {
          navigator.serviceWorker.controller.postMessage({ type: 'clear-cache' });
        }
        showInstalledState(m.meta);
        resolve(true);
      } else if (m.type === 'error') {
        worker.terminate();
        importing = false;
        btnPickExe.disabled = false;
        appendLog(`[Import ERROR] ${m.message}`);
        setProgress(0, '', false);
        showError('Could not import game files: ' + m.message);
        resolve(false);
      }
    };
    worker.onerror = (err) => {
      worker.terminate();
      importing = false;
      btnPickExe.disabled = false;
      const msg = err?.message || 'Unexpected error';
      appendLog(`[Import ERROR] ${msg}`);
      setProgress(0, '', false);
      showError('Could not import game files: ' + msg);
      resolve(false);
    };
    worker.postMessage(payload);
  });
}

function importExeFile(file) {
  if (!file) return;
  const lzmaWasmUrl = new URL('./wasm/lzma_dec.wasm', window.location.href).href;
  runImportWorker({ type: 'import-exe', file, lzmaWasmUrl });
}

btnPickExe.addEventListener('click', () => inputExe.click());
inputExe.addEventListener('change', () => {
  if (inputExe.files?.[0]) importExeFile(inputExe.files[0]);
  inputExe.value = '';
});

dropzone.addEventListener('dragover', (e) => {
  e.preventDefault();
  dropzone.classList.add('dragover');
});
dropzone.addEventListener('dragleave', () => dropzone.classList.remove('dragover'));
dropzone.addEventListener('drop', (e) => {
  e.preventDefault();
  dropzone.classList.remove('dragover');
  const f = e.dataTransfer?.files?.[0];
  if (f) importExeFile(f);
});

btnReimport.addEventListener('click', async () => {
  if (importing) return;
  await clearInstalledGameData(false);
  if (navigator.serviceWorker?.controller) {
    navigator.serviceWorker.controller.postMessage({ type: 'clear-cache' });
  }
  appendLog('[OPFS] Cleared cached game assets (your saved profiles & medals were kept).');
  showImportState();
});

// ---- Initial startup probe ----
async function initApp() {
  try {
    if (!navigator.storage || typeof navigator.storage.getDirectory !== 'function') {
      showError('Your browser does not support local file storage. Please use a recent version of Chrome, Edge, Firefox, or Safari.');
      return;
    }
    await ensureServiceWorkerReady();
    const meta = await loadInstalledGameMeta();
    if (meta) {
      showInstalledState(meta);
    } else {
      showImportState();
    }
  } catch (err) {
    appendLog('[Init ERROR] ' + (err?.message || err));
    showError('Could not check saved game files: ' + (err?.message || err));
  }
}

async function launch() {
  if (!installedMeta || importing) return;
  btnStart.disabled = true;
  btnStart.textContent = 'Starting...';
  btnReimport.disabled = true;
  showError('');

  // Unlock WebAudio inside user click gesture
  let preAudioCtx = null;
  try {
    const Ctx = window.AudioContext || window.webkitAudioContext;
    if (Ctx) {
      preAudioCtx = new Ctx();
      if (preAudioCtx.state === 'suspended') preAudioCtx.resume().catch(() => {});
    }
  } catch {}

  try {
    await ensureServiceWorkerReady();
    setProgress(8, 'Loading game files...', true);

    const coreUrl = new URL('./wasm/x86_core.wasm', window.location.href).href;
    const [coreResp, exeBytes, d3dx9Bytes, mapBytes, checksumXml, savedUserFiles, opfsFiles] = await Promise.all([
      fetch(coreUrl, { cache: 'no-store' }),
      readGameBinary('TmForever.exe'),
      readGameBinary('d3dx9_30.dll'),
      readGameBinary('TmForever.map'),
      loadChecksumCacheXml(),
      loadAllUserDataFiles(),
      openAllOpfsGameFiles(),
    ]);
    if (!coreResp.ok) throw new Error(`Failed to load runtime (HTTP ${coreResp.status})`);
    if (!exeBytes) throw new Error('Saved game files appear incomplete. Click "Change / Remove" to re-import.');
    const coreBytes = await coreResp.arrayBuffer();
    const mapText = mapBytes ? new TextDecoder('latin1').decode(mapBytes) : null;
    appendLog(`[WASM] Loaded clean-room x86_core.wasm (${(coreBytes.byteLength / 1024).toFixed(1)} KB) + user TmForever.exe (${(exeBytes.length / 1048576).toFixed(1)} MB)`);

    // Include all campaign .Challenge.Gbx tracks in boot preload (even for older cached manifests!)
    const bootSet = new Set((installedMeta.bootFiles || []).map((p) => p.toLowerCase()));
    const bootFiles = [...(installedMeta.bootFiles || [])];
    for (const [k, f] of Object.entries(installedMeta.files || {})) {
      if (k.startsWith('gamedata/tracks/campaigns/') && k.endsWith('.challenge.gbx') && !bootSet.has(k)) {
        bootSet.add(k);
        bootFiles.push(f.path);
      }
    }
    setProgress(18, 'Preparing tracks & assets...', true);
    const gamedataBase = new URL('./__opfs__/gamedata/', window.location.href).href;
    const disk = new BrowserDiskBackend(installedMeta, { baseUrl: gamedataBase, opfsFiles });
    await disk.preloadFiles(bootFiles, (done, total) => {
      const pct = Math.round((done / Math.max(1, total)) * 100);
      setProgress(18 + (done / Math.max(1, total)) * 47, `Preparing game files (${pct}%)...`, true);
    });
    appendLog(`[VFS] Preloaded ${bootFiles.length} assets into RAM (${opfsFiles.size} OPFS disk handles ready for on-demand streaming).`);

    // Build background warm list (Stadium.pak, Game.pak, Stadium textures/moods, StadiumCar)
    // Started gently after menu renders so boot stays instant and tracks load from RAM!
    const bgWarmFiles = [
      'Packs/Stadium.pak',
      'Packs/Game.pak',
      'GameData/Skins/Vehicles/StadiumCar/Other.zip',
      'GameData/Stadium/Media/Texture/Image/LoadScreen.dds',
      'GameData/Stadium/Media/Moods/Sunset/SkyColor.tga',
      'GameData/Stadium/Media/Moods/Sunset/EnvCubic.dds',
      'GameData/Stadium/Media/Moods/Sunset/EnvCubicSpecA.dds',
      'GameData/Stadium/Media/Audio/Sound/Wav/AmbStadium.ogg',
      'GameData/Interface/Media/Texture/Image/EditorBackground.dds',
      'GameData/Vehicles/Media/Audio/Sound/WavData/SportCarEngineIdle.wav',
    ];
    const bgWarmSet = new Set(bgWarmFiles.map((p) => p.toLowerCase()));
    for (const [k, f] of Object.entries(installedMeta.files || {})) {
      if (bgWarmSet.has(k) || bootSet.has(k)) continue;
      if (k.startsWith('gamedata/stadium/media/moods/') ||
          k.startsWith('gamedata/stadium/media/texture/') ||
          k.startsWith('gamedata/vehicles/media/')) {
        bgWarmSet.add(k);
        bgWarmFiles.push(f.path);
      }
    }
    let bgWarmStarted = false;

    const cfg = getSelectedConfig();
    applyCanvasSize(cfg.width, cfg.height);
    setProgress(70, 'Starting TrackMania...', true);

    const vfs = new VirtualFS(disk);
    if (checksumXml) {
      vfs.writeMemFile('C:\\Users\\Player\\Documents\\TmForever\\Config\\checksum.txt', checksumXml);
      appendLog(`[VFS] Seeded Config\\checksum.txt (${(checksumXml.length / 1024).toFixed(1)} KB) for instant skin scan.`);
    }

    // Restore persisted user profiles, medals, replays, and settings from OPFS.
    // Regenerate Config/Default.SystemConfig.Gbx whenever resolution, quality, or AA changes
    // so TmForever.exe always boots at the exact selected display mode & shader tier!
    const sysCfgSig = `${cfg.width}x${cfg.height}:${cfg.quality}:${cfg.aa}`;
    const prevSysCfgSig = localStorage.getItem('tmnf_syscfg_sig') || '';
    const resetSysCfg = prevSysCfgSig !== sysCfgSig;
    if (resetSysCfg) {
      localStorage.setItem('tmnf_syscfg_sig', sysCfgSig);
      removeUserDataFile('Config/Default.SystemConfig.Gbx').catch(() => {});
    }
    if (savedUserFiles.length > 0) {
      let restored = 0;
      for (const f of savedUserFiles) {
        if (resetSysCfg && f.path.toLowerCase() === 'config/default.systemconfig.gbx') continue;
        vfs.writeMemFile('C:\\Users\\Player\\Documents\\TmForever\\' + f.path.replace(/\//g, '\\'), f.bytes);
        restored++;
      }
      appendLog(`[OPFS] Restored ${restored} saved profile/medal files${resetSysCfg ? ' (regenerating SystemConfig for new display/quality settings)' : ''}.`);
    }
    const USER_PREFIX = 'c:\\users\\player\\documents\\tmforever\\';
    const toUserRel = (winPath) => {
      const lower = winPath.toLowerCase();
      if (!lower.startsWith(USER_PREFIX)) return null;
      const rel = winPath.slice(USER_PREFIX.length).replace(/\\/g, '/');
      if (!rel || rel.toLowerCase() === 'config/checksum.txt') return null;
      return rel;
    };
    vfs.onFileWrite = (winPath, data) => {
      const rel = toUserRel(winPath);
      if (!rel || data.length > 16 * 1024 * 1024) return;
      saveUserDataFile(rel, data.slice()).catch(() => {});
    };
    vfs.onFileDelete = (winPath) => {
      const rel = toUserRel(winPath);
      if (!rel) return;
      removeUserDataFile(rel).catch(() => {});
    };

    const wantOnline = cfg.relayUrl.length > 0;
    runtime = new TmWasmRuntime({
      vfs,
      width: cfg.width,
      height: cfg.height,
      quality: cfg.quality,
      aa: cfg.aa,
      online: wantOnline,
      relayUrl: cfg.relayUrl,
      requireRelay: true,
      log: (m) => {
        console.log(m);
        appendLog(m);
      },
    });

    const renderer = new WebGL2D3D9Renderer(canvas, runtime);
    appendLog(`[WebGL2] Backbuffer ${cfg.width}×${cfg.height}, ${renderer.msaaSamples}× MSAA, ${renderer.maxAniso}× AF, Quality=${cfg.quality.toUpperCase()}`);
    runtime.renderer = renderer;
    window.__tm = runtime;

    await runtime.init(coreBytes, exeBytes, { d3dx9Bytes, mapText });
    runtime.d3d9.backend = renderer;
    runtime.openal.unlock(preAudioCtx);
    inputBridge = attachInputBridge(canvas, runtime);

    setProgress(80, 'Starting TrackMania...', true);
    let lastTs = performance.now();
    let lastRafNow = lastTs;
    let vsyncMs = 16.67;
    let lastInsns = 0;
    let lastFrames = 0;
    let booting = true;

    function tick(now) {
      requestAnimationFrame(tick);
      const rafDelta = now - lastRafNow;
      lastRafNow = now;
      if (rafDelta >= 4 && rafDelta <= 40) {
        vsyncMs = vsyncMs * 0.92 + rafDelta * 0.08;
      }

      if (!paused && runtime && !runtime.win32.exited) {
        try {
          const tickStart = performance.now();
          let res;
          do {
            const drawsBefore = runtime.d3d9.drawCalls;
            const framesBefore = runtime.d3d9.frames;
            const texBefore = runtime.d3d9.texturesCreated;
            const vsBefore = runtime.d3d9.shadersCreated.vs;
            const psBefore = runtime.d3d9.shadersCreated.ps;
            const budget = 25000000;
            res = runtime.stepFrame(budget);
            if (res.status === 'error') {
              appendLog(`[ERROR] Runtime stopped at EIP=0x${res.eip?.toString(16)}`);
              paused = true;
              break;
            }
            const frameDraws = runtime.d3d9.drawCalls - drawsBefore;
            const presented = runtime.d3d9.frames > framesBefore;
            const loadingAssets = (runtime.d3d9.texturesCreated > texBefore) ||
              (runtime.d3d9.shadersCreated.vs > vsBefore) ||
              (runtime.d3d9.shadersCreated.ps > psBefore);
            if (booting) {
              // During boot, burst up to 50ms per rAF for fast startup while keeping progress bar smooth
              if (runtime.d3d9.frames >= 2 || performance.now() - tickStart >= 50) break;
              continue;
            }
            if (runtime.win32.msgQueue.length > 0) break;
            // Non-presenting CPU bursts (track decompression/build) or low-draw asset-streaming frames:
            // keep bursting up to 60ms per rAF so track loads finish near-instantly without stuttering live 3D MP races!
            if (!presented || (loadingAssets && frameDraws <= 100)) continue;
            // Interactive menu/3D race frame: yield after presenting for smooth 60 FPS + low input latency
            if (frameDraws > 22) break;
          } while (performance.now() - tickStart < 60 && !runtime.win32.exited);

          if (booting) {
            const prog = Math.min(99, 80 + (runtime.mem.insnCount / 1450000000) * 19);
            setProgress(prog, 'Almost ready...', true);
            if (runtime.d3d9.frames >= 2) {
              booting = false;
              gameStarted = true;
              overlay.classList.add('hidden');
              updateImmersiveMode();
              updateTouchControlsVisibility();
            }
          } else if (!bgWarmStarted && runtime.d3d9.frames >= 8) {
            bgWarmStarted = true;
            const bgLimit = isMobileDevice() ? 64 * 1024 * 1024 : 240 * 1024 * 1024;
            disk.preloadFiles(bgWarmFiles, null, { background: true, maxBytes: bgLimit }).catch(() => {});
          }
        } catch (err) {
          console.error('[tick error]', err);
          appendLog('[TICK ERROR] ' + (err?.stack || err));
          paused = true;
        }
      }

      if (now - lastTs >= 500) {
        const dt = (now - lastTs) / 1000;
        const insns = runtime.mem.insnCount;
        const frames = runtime.d3d9.frames;
        const fpsStr = ((frames - lastFrames) / dt).toFixed(1);
        stFps.textContent = fpsStr;
        if (stAdvFps) stAdvFps.textContent = fpsStr;
        stMips.textContent = (((insns - lastInsns) / 1e6) / dt).toFixed(1);
        stDraws.textContent = String(runtime.d3d9.drawCalls);
        if (stLat) {
          const lat = runtime.inputLatency;
          stLat.textContent = lat.samples > 0 ? `${lat.avgTotalMs.toFixed(1)}ms` : '-';
          stLat.title = `HW→JS: ${lat.hwToJsMs.toFixed(1)}ms | JS→Game: ${lat.jsToGameMs.toFixed(1)}ms | Game→Present: ${lat.gameToPresentMs.toFixed(1)}ms | rAF: ${vsyncMs.toFixed(1)}ms`;
        }
        if (stJit && runtime.jit) {
          stJit.textContent = String(runtime.jit.totalFunctions);
          stJit.title = `${runtime.jit.totalFunctions} hot x86 functions compiled to WASM across ${runtime.jit.totalModules} modules (${runtime.jit.totalCompileMs.toFixed(0)}ms)`;
        }
        stShaders.textContent = `${runtime.d3d9.shadersCreated.vs}/${runtime.d3d9.shadersCreated.ps}`;
        stTex.textContent = String(runtime.d3d9.texturesCreated);
        if (stInsn) stInsn.textContent = `${(insns / 1e6).toFixed(1)}M`;
        lastTs = now;
        lastInsns = insns;
        lastFrames = frames;
      }
    }

    requestAnimationFrame(tick);
  } catch (err) {
    console.error(err);
    setProgress(0, '', false);
    showError('Could not start game: ' + err.message);
    btnStart.disabled = false;
    btnReimport.disabled = false;
    btnStart.textContent = 'Try Again';
  }
}

btnStart.addEventListener('click', launch);
initApp();
