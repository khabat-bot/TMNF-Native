// OpenAL32.dll HLE (cdecl) -> Browser WebAudio API (with silent fallback in Node.js)
export function registerOpenAL(runtime) {
  const { mem, thunks, log } = runtime;
  const al = runtime.openal = {
    nextId: 1,
    buffers: new Map(),
    sources: new Map(),
    audioCtx: null,
    masterGain: null,
    muted: false,
    strCache: new Map(),
    unlock(preCreatedCtx = null) {
      if (typeof globalThis.AudioContext === 'undefined' && typeof globalThis.webkitAudioContext === 'undefined') return;
      if (!al.audioCtx) {
        const Ctx = globalThis.AudioContext || globalThis.webkitAudioContext;
        al.audioCtx = preCreatedCtx || new Ctx();
        al.masterGain = al.audioCtx.createGain();
        al.masterGain.gain.value = al.muted ? 0 : 0.7;
        al.masterGain.connect(al.audioCtx.destination);
      }
      if (al.audioCtx.state === 'suspended') {
        al.audioCtx.resume().catch(() => {});
      }
    },
    setMuted(m) {
      al.muted = m;
      if (al.masterGain) al.masterGain.gain.value = m ? 0 : 0.7;
    },
  };

  function decodeAlBuffer(buf) {
    if (!al.audioCtx || !buf || !buf.data || buf.data.length === 0) return null;
    if (buf.audioBuffer) return buf.audioBuffer;
    // AL_FORMAT_MONO8=0x1100, MONO16=0x1101, STEREO8=0x1102, STEREO16=0x1103
    const channels = (buf.format === 0x1102 || buf.format === 0x1103) ? 2 : 1;
    const is16 = (buf.format === 0x1101 || buf.format === 0x1103);
    const bytesPerFrame = channels * (is16 ? 2 : 1);
    const frames = Math.floor(buf.data.length / bytesPerFrame);
    if (frames <= 0 || buf.freq < 4000 || buf.freq > 192000) return null;
    try {
      const ab = al.audioCtx.createBuffer(channels, frames, buf.freq);
      const dv = new DataView(buf.data.buffer, buf.data.byteOffset, buf.data.byteLength);
      for (let ch = 0; ch < channels; ch++) {
        const out = ab.getChannelData(ch);
        if (is16) {
          for (let i = 0; i < frames; i++) {
            out[i] = dv.getInt16((i * channels + ch) * 2, true) / 32768;
          }
        } else {
          for (let i = 0; i < frames; i++) {
            out[i] = (buf.data[i * channels + ch] - 128) / 128;
          }
        }
      }
      buf.audioBuffer = ab;
      return ab;
    } catch {
      return null;
    }
  }

  const cstr = (s) => {
    if (!al.strCache.has(s)) al.strCache.set(s, mem.allocCString(s));
    return al.strCache.get(s);
  };

  const reg = (name, fn) => {
    thunks.register('OpenAL32.dll', name, () => {
      const ret = fn();
      mem.retStdcall(ret === undefined ? 0 : ret, 0); // OpenAL32 is __cdecl
    }, 0);
  };

  reg('alcOpenDevice', () => { log('[OpenAL] alcOpenDevice'); return 0x50001; });
  reg('alcCloseDevice', () => 1);
  reg('alcCreateContext', () => 0x50002);
  reg('alcMakeContextCurrent', () => 1);
  reg('alcDestroyContext', () => 0);
  reg('alcProcessContext', () => 0);
  reg('alcGetError', () => 0);
  reg('alcIsExtensionPresent', () => 0);
  reg('alcGetString', () => {
    const param = mem.arg(1);
    if (param === 0x1004 || param === 0x1005) return cstr('WebAudio OpenAL\0');
    return cstr('');
  });
  reg('alcGetIntegerv', () => {
    const param = mem.arg(1), out = mem.arg(3);
    if (out) mem.w32(out, (param === 0x1000 || param === 0x1001) ? 1 : 0);
    return 0;
  });
  reg('alcCaptureOpenDevice', () => 0);
  reg('alcCaptureCloseDevice', () => 1);
  reg('alcCaptureStart', () => 0);
  reg('alcCaptureStop', () => 0);
  reg('alcCaptureSamples', () => 0);

  reg('alGetError', () => 0);
  reg('alGetString', () => {
    const p = mem.arg(0);
    if (p === 0xB001) return cstr('WebAudio');
    if (p === 0xB002) return cstr('1.1');
    if (p === 0xB003) return cstr('WebAudio OpenAL');
    return cstr('');
  });
  reg('alGetInteger', () => 0);
  reg('alIsExtensionPresent', () => 0);
  reg('alGetProcAddress', () => 0);
  reg('alGetEnumValue', () => 0);
  reg('alDopplerFactor', () => 0);
  reg('alDistanceModel', () => 0);

  reg('alGenBuffers', () => {
    const n = mem.arg(0), ptr = mem.arg(1);
    for (let i = 0; i < n; i++) {
      const id = al.nextId++;
      al.buffers.set(id, { data: null, format: 0, freq: 44100, audioBuffer: null });
      mem.w32(ptr + i * 4, id);
    }
    return 0;
  });
  reg('alDeleteBuffers', () => {
    const n = mem.arg(0), ptr = mem.arg(1);
    for (let i = 0; i < n; i++) al.buffers.delete(mem.r32(ptr + i * 4));
    return 0;
  });
  reg('alBufferData', () => {
    const id = mem.arg(0), fmt = mem.arg(1), dataPtr = mem.arg(2), size = mem.arg(3), freq = mem.arg(4);
    const b = al.buffers.get(id);
    if (b && size > 0 && size < 32 * 1024 * 1024) {
      b.format = fmt; b.freq = freq; b.audioBuffer = null;
      b.data = mem.u8.slice(dataPtr, dataPtr + size);
    }
    return 0;
  });

  reg('alGenSources', () => {
    const n = mem.arg(0), ptr = mem.arg(1);
    for (let i = 0; i < n; i++) {
      const id = al.nextId++;
      al.sources.set(id, {
        buffer: 0, state: 0x1011, gain: 1, pitch: 1, looping: false,
        queue: [], processed: 0, activeNodes: [], nextStartTime: 0, gainNode: null,
        silentEndTimes: [], silentNextMs: 0,
      });
      mem.w32(ptr + i * 4, id);
    }
    return 0;
  });
  reg('alDeleteSources', () => {
    const n = mem.arg(0), ptr = mem.arg(1);
    for (let i = 0; i < n; i++) {
      const id = mem.r32(ptr + i * 4);
      const s = al.sources.get(id);
      if (s?.activeNodes) for (const nd of s.activeNodes) { try { nd.stop(); } catch {} }
      al.sources.delete(id);
    }
    return 0;
  });
  function flushSilentQueue(s) {
    if (!s || !s.silentEndTimes || s.silentEndTimes.length === 0) return;
    const now = performance.now();
    while (s.silentEndTimes.length > 0 && s.silentEndTimes[0] <= now) {
      s.silentEndTimes.shift();
      s.processed++;
    }
  }

  reg('alSourcei', () => {
    const s = al.sources.get(mem.arg(0));
    if (s) {
      const p = mem.arg(1), v = mem.arg(2);
      if (p === 0x1009) { s.buffer = v; s.queue = []; s.processed = 0; s.silentEndTimes = []; s.silentNextMs = 0; }
      else if (p === 0x1007) { s.looping = !!v; for (const nd of s.activeNodes) nd.loop = s.looping; }
    }
    return 0;
  });
  reg('alSource3i', () => 0);
  reg('alSourcef', () => {
    const s = al.sources.get(mem.arg(0));
    if (s) {
      const p = mem.arg(1), v = mem.argF32(2);
      if (Number.isFinite(v)) {
        if (p === 0x100A) { s.gain = Math.max(0, Math.min(2, v)); if (s.gainNode) s.gainNode.gain.value = s.gain; }
        else if (p === 0x1003) { s.pitch = Math.max(0.1, Math.min(4, v)); for (const nd of s.activeNodes) nd.playbackRate.value = s.pitch; }
      }
    }
    return 0;
  });
  reg('alSource3f', () => 0);
  reg('alGetSourcei', () => {
    const s = al.sources.get(mem.arg(0)), p = mem.arg(1), out = mem.arg(2);
    if (!out) return 0;
    flushSilentQueue(s);
    if (p === 0x1010) mem.w32(out, s ? s.state : 0x1014); // AL_SOURCE_STATE
    else if (p === 0x1015) mem.w32(out, s ? s.queue.length : 0); // AL_BUFFERS_QUEUED
    else if (p === 0x1016) mem.w32(out, s ? Math.min(s.processed, s.queue.length) : 0); // AL_BUFFERS_PROCESSED
    else mem.w32(out, 0);
    return 0;
  });

  function getBufferDurationMs(buf, pitch) {
    if (!buf || !buf.data || buf.data.length === 0 || !buf.freq) return 50;
    const channels = (buf.format === 0x1102 || buf.format === 0x1103) ? 2 : 1;
    const is16 = (buf.format === 0x1101 || buf.format === 0x1103);
    const bytesPerSec = channels * (is16 ? 2 : 1) * buf.freq;
    if (bytesPerSec <= 0) return 50;
    return (buf.data.length / bytesPerSec) * 1000 / Math.max(0.1, pitch || 1);
  }

  function scheduleBufferOnSource(s, bufId, isQueued) {
    if (!al.audioCtx || al.audioCtx.state !== 'running') {
      if (isQueued) {
        const now = performance.now();
        const startMs = Math.max(now, s.silentNextMs || 0);
        const endMs = startMs + getBufferDurationMs(al.buffers.get(bufId), s.pitch);
        s.silentNextMs = endMs;
        s.silentEndTimes.push(endMs);
      }
      return;
    }
    const ab = decodeAlBuffer(al.buffers.get(bufId));
    if (!ab) {
      if (isQueued) s.processed++;
      return;
    }
    if (!s.gainNode) {
      s.gainNode = al.audioCtx.createGain();
      s.gainNode.gain.value = s.gain;
      s.gainNode.connect(al.masterGain);
    }
    const node = al.audioCtx.createBufferSource();
    node.buffer = ab;
    node.loop = !isQueued && s.looping;
    node.playbackRate.value = s.pitch;
    node.connect(s.gainNode);
    const now = al.audioCtx.currentTime;
    const startAt = isQueued ? Math.max(now, s.nextStartTime) : now;
    if (isQueued) s.nextStartTime = startAt + ab.duration / Math.max(0.1, s.pitch);
    s.activeNodes.push(node);
    node.onended = () => {
      const idx = s.activeNodes.indexOf(node);
      if (idx !== -1) s.activeNodes.splice(idx, 1);
      if (isQueued) s.processed++;
      if (s.activeNodes.length === 0 && !s.looping) s.state = 0x1014;
    };
    try { node.start(startAt); } catch { if (isQueued) s.processed++; }
  }

  reg('alSourcePlay', () => {
    const s = al.sources.get(mem.arg(0));
    if (!s) return 0;
    s.state = 0x1012;
    if (s.queue.length > 0) {
      if (s.activeNodes.length === 0 && s.silentEndTimes.length === 0) {
        s.nextStartTime = al.audioCtx ? al.audioCtx.currentTime : 0;
        s.silentNextMs = performance.now();
        for (let i = s.processed; i < s.queue.length; i++) {
          scheduleBufferOnSource(s, s.queue[i], true);
        }
      }
    } else if (s.buffer) {
      for (const nd of s.activeNodes) { try { nd.stop(); } catch {} }
      s.activeNodes = [];
      scheduleBufferOnSource(s, s.buffer, false);
    }
    return 0;
  });
  reg('alSourceStop', () => {
    const s = al.sources.get(mem.arg(0));
    if (s) {
      s.state = 0x1014;
      for (const nd of s.activeNodes) { try { nd.stop(); } catch {} }
      s.activeNodes = [];
      s.silentEndTimes = [];
      s.silentNextMs = 0;
      s.processed = s.queue.length;
    }
    return 0;
  });
  reg('alSourceQueueBuffers', () => {
    const s = al.sources.get(mem.arg(0)), n = mem.arg(1), ptr = mem.arg(2);
    if (s) {
      for (let i = 0; i < n; i++) {
        const bid = mem.r32(ptr + i * 4);
        s.queue.push(bid);
        if (s.state === 0x1012) scheduleBufferOnSource(s, bid, true);
      }
    }
    return 0;
  });
  reg('alSourceUnqueueBuffers', () => {
    const s = al.sources.get(mem.arg(0)), n = mem.arg(1), ptr = mem.arg(2);
    if (s) {
      for (let i = 0; i < n; i++) {
        mem.w32(ptr + i * 4, s.queue.shift() || 0);
        if (s.processed > 0) s.processed--;
      }
    }
    return 0;
  });
}
