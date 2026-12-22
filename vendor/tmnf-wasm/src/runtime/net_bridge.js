// Network transport bridge for WinSock2 (TCP/UDP/DNS) & WinINet (HTTP/HTTPS).
// - BrowserNetBridge: connects to local server.mjs over WebSocket (/api/net-ws) + /api/dns + /api/local-ip
// - Supports pluggable Node bridge (passed via runtime.options.netBridge) for headless Node tests!

export const BIN_UDP_SEND = 1;
export const BIN_UDP_DATA = 2;
export const BIN_TCP_SEND = 3;
export const BIN_TCP_DATA = 4;

export function u32ToIpv4(u) {
  return `${(u >>> 24) & 0xFF}.${(u >>> 16) & 0xFF}.${(u >>> 8) & 0xFF}.${u & 0xFF}`;
}

export function ipv4ToU32(ip) {
  if (!ip) return 0;
  const clean = ip.startsWith('::ffff:') ? ip.slice(7) : ip;
  const p = clean.split('.');
  if (p.length !== 4) return 0;
  const a = Number(p[0]), b = Number(p[1]), c = Number(p[2]), d = Number(p[3]);
  if ([a, b, c, d].some((n) => !Number.isInteger(n) || n < 0 || n > 255)) return 0;
  return (((a & 0xFF) << 24) | ((b & 0xFF) << 16) | ((c & 0xFF) << 8) | (d & 0xFF)) >>> 0;
}

function bytesToBase64(u8) {
  if (!u8 || u8.length === 0) return '';
  if (typeof Buffer !== 'undefined') return Buffer.from(u8.buffer, u8.byteOffset, u8.byteLength).toString('base64');
  let s = '';
  const chunk = 0x8000;
  for (let i = 0; i < u8.length; i += chunk) {
    s += String.fromCharCode.apply(null, u8.subarray(i, i + chunk));
  }
  return btoa(s);
}

function base64ToBytes(b64) {
  if (!b64) return new Uint8Array(0);
  if (typeof Buffer !== 'undefined') {
    const b = Buffer.from(b64, 'base64');
    return new Uint8Array(b.buffer, b.byteOffset, b.byteLength);
  }
  const bin = atob(b64);
  const out = new Uint8Array(bin.length);
  for (let i = 0; i < bin.length; i++) out[i] = bin.charCodeAt(i);
  return out;
}

export class BrowserNetBridge {
  constructor(log = () => {}, relayBaseUrl = '') {
    this.log = log;
    this.httpBase = relayBaseUrl ? relayBaseUrl.replace(/\/+$/, '') : '';
    this.ws = null;
    this.wsReady = false;
    this.pendingOut = [];
    this.dnsCache = new Map();
    this.localInfo = null;

    this.udpHandlers = new Map();  // id -> { onBound, onData }
    this.tcpHandlers = new Map();  // id -> { onConnected, onData, onEof, onError, onClosed, onAccept, onListen }
    this.httpHandlers = new Map(); // id -> onRes

    if (typeof window !== 'undefined' && typeof WebSocket !== 'undefined') {
      this._connectWs();
    }
  }

  _apiUrl(path) {
    return this.httpBase ? `${this.httpBase}${path}` : path;
  }

  _connectWs() {
    let url;
    if (this.httpBase) {
      const u = new URL(this.httpBase);
      const wsProto = u.protocol === 'https:' ? 'wss:' : 'ws:';
      url = `${wsProto}//${u.host}${u.pathname.replace(/\/+$/, '')}/api/net-ws`;
    } else {
      const proto = window.location.protocol === 'https:' ? 'wss:' : 'ws:';
      url = `${proto}//${window.location.host}/api/net-ws`;
    }
    try {
      const ws = new WebSocket(url);
      ws.binaryType = 'arraybuffer';
      this.ws = ws;
      ws.onopen = () => {
        this.wsReady = true;
        this.log('[Net] Connected to native TCP/UDP/HTTP bridge');
        for (const msg of this.pendingOut) {
          try { ws.send(msg); } catch {}
        }
        this.pendingOut.length = 0;
      };
      ws.onmessage = (ev) => {
        if (typeof ev.data === 'string') {
          let msg;
          try { msg = JSON.parse(ev.data); } catch { return; }
          this._onControl(msg);
        } else if (ev.data instanceof ArrayBuffer) {
          this._onBinary(new Uint8Array(ev.data));
        }
      };
      ws.onclose = () => {
        this.wsReady = false;
        setTimeout(() => {
          if (this.ws === ws) this._connectWs();
        }, 1500);
      };
      ws.onerror = () => {};
    } catch {}
  }

  _sendJson(obj) {
    const str = JSON.stringify(obj);
    if (this.ws && this.wsReady && this.ws.readyState === 1) {
      this.ws.send(str);
    } else if (this.pendingOut.length < 256) {
      this.pendingOut.push(str);
    }
  }

  _sendBin(op, id, ipU32, port, payload) {
    const buf = new Uint8Array(11 + payload.length);
    const dv = new DataView(buf.buffer);
    buf[0] = op;
    dv.setUint32(1, id >>> 0, false);
    dv.setUint32(5, ipU32 >>> 0, false);
    dv.setUint16(9, port & 0xFFFF, false);
    if (payload.length > 0) buf.set(payload, 11);
    if (this.ws && this.wsReady && this.ws.readyState === 1) {
      this.ws.send(buf);
    } else if (this.pendingOut.length < 256) {
      this.pendingOut.push(buf);
    }
  }

  _onControl(msg) {
    const id = msg.id >>> 0;
    if (msg.op === 'udp_bound') {
      this.udpHandlers.get(id)?.onBound?.(msg.ok, msg.port || 0, msg.errno || 0);
    } else if (msg.op === 'tcp_connected') {
      this.tcpHandlers.get(id)?.onConnected?.(ipv4ToU32(msg.localIp), msg.localPort || 0);
    } else if (msg.op === 'tcp_eof') {
      this.tcpHandlers.get(id)?.onEof?.();
    } else if (msg.op === 'tcp_error') {
      this.tcpHandlers.get(id)?.onError?.(msg.errno || 10054, !!msg.duringConnect);
    } else if (msg.op === 'tcp_closed') {
      this.tcpHandlers.get(id)?.onClosed?.();
    } else if (msg.op === 'tcp_accept') {
      this.tcpHandlers.get(id)?.onAccept?.(msg.newId >>> 0, ipv4ToU32(msg.remoteIp), msg.remotePort || 0);
    } else if (msg.op === 'tcp_listen_res') {
      this.tcpHandlers.get(id)?.onListen?.(msg.ok, msg.port || 0, msg.errno || 0);
    } else if (msg.op === 'http_res') {
      const cb = this.httpHandlers.get(id);
      if (cb) {
        this.httpHandlers.delete(id);
        cb({
          ok: !!msg.ok,
          status: msg.status || 0,
          statusText: msg.statusText || '',
          finalUrl: msg.finalUrl || '',
          headers: msg.headers || {},
          body: base64ToBytes(msg.bodyBase64 || ''),
          error: msg.error || 0,
          errorMsg: msg.errorMsg || '',
        });
      }
    }
  }

  _onBinary(buf) {
    if (buf.length < 11) return;
    const dv = new DataView(buf.buffer, buf.byteOffset, buf.byteLength);
    const op = buf[0];
    const id = dv.getUint32(1, false);
    const ipU32 = dv.getUint32(5, false);
    const port = dv.getUint16(9, false);
    const payload = buf.slice(11);
    if (op === BIN_UDP_DATA) {
      this.udpHandlers.get(id)?.onData?.(ipU32, port, payload);
    } else if (op === BIN_TCP_DATA) {
      this.tcpHandlers.get(id)?.onData?.(payload);
    }
  }

  getLocalInfo() {
    if (this.localInfo) return this.localInfo;
    if (typeof XMLHttpRequest !== 'undefined') {
      try {
        const xhr = new XMLHttpRequest();
        xhr.open('GET', this._apiUrl('/api/local-ip'), false);
        xhr.send(null);
        if (xhr.status === 200) {
          this.localInfo = JSON.parse(xhr.responseText);
          return this.localInfo;
        }
      } catch {}
    }
    this.localInfo = { hostname: 'tmnf-wasm', ip: '127.0.0.1', ipU32: 0x7F000001 };
    return this.localInfo;
  }

  resolveHostSync(host) {
    const key = String(host || '').trim().toLowerCase();
    if (!key) return null;
    if (/^\d{1,3}(\.\d{1,3}){3}$/.test(key)) {
      return { ip: key, ipU32: ipv4ToU32(key) };
    }
    if (key === 'localhost') {
      return { ip: '127.0.0.1', ipU32: 0x7F000001 };
    }
    const local = this.getLocalInfo();
    if (key === local.hostname.toLowerCase() || key === 'wasm-pc') {
      return { ip: local.ip, ipU32: local.ipU32 };
    }
    const cached = this.dnsCache.get(key);
    if (cached !== undefined) return cached;
    if (typeof XMLHttpRequest !== 'undefined') {
      try {
        const xhr = new XMLHttpRequest();
        xhr.open('GET', this._apiUrl(`/api/dns?host=${encodeURIComponent(key)}`), false);
        xhr.send(null);
        if (xhr.status === 200) {
          const r = JSON.parse(xhr.responseText);
          if (r.ok) {
            const val = { ip: r.ip, ipU32: r.ipU32 >>> 0 };
            this.dnsCache.set(key, val);
            return val;
          }
        }
      } catch {}
    }
    return null;
  }

  httpRequest(id, opts, onRes) {
    const bodyBase64 = opts.body && opts.body.length > 0 ? bytesToBase64(opts.body) : '';
    if (this.ws && this.wsReady && this.ws.readyState === 1) {
      this.httpHandlers.set(id >>> 0, onRes);
      this._sendJson({
        op: 'http_req',
        id: id >>> 0,
        method: opts.method || 'GET',
        url: opts.url,
        headers: opts.headers || {},
        body: bodyBase64,
        noAutoRedirect: !!opts.noAutoRedirect,
      });
      return;
    }
    // Fallback over fetch('/api/http-proxy') if WebSocket is still connecting
    if (typeof fetch !== 'undefined') {
      fetch(this._apiUrl('/api/http-proxy'), {
        method: 'POST',
        headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify({
          method: opts.method || 'GET',
          url: opts.url,
          headers: opts.headers || {},
          body: bodyBase64,
          noAutoRedirect: !!opts.noAutoRedirect,
        }),
      })
        .then((r) => r.json())
        .then((msg) => onRes({
          ok: !!msg.ok,
          status: msg.status || 0,
          statusText: msg.statusText || '',
          finalUrl: msg.finalUrl || opts.url,
          headers: msg.headers || {},
          body: base64ToBytes(msg.bodyBase64 || ''),
          error: msg.error || 0,
          errorMsg: msg.errorMsg || '',
        }))
        .catch((e) => onRes({ ok: false, error: 12029, errorMsg: String(e), headers: {}, body: new Uint8Array(0) }));
    } else {
      onRes({ ok: false, error: 12029, errorMsg: 'no transport', headers: {}, body: new Uint8Array(0) });
    }
  }

  udpBind(id, port, handlers) {
    this.udpHandlers.set(id >>> 0, handlers);
    this._sendJson({ op: 'udp_bind', id: id >>> 0, port: port & 0xFFFF });
  }

  udpSend(id, ipU32, port, payload) {
    this._sendBin(BIN_UDP_SEND, id >>> 0, ipU32 >>> 0, port & 0xFFFF, payload);
  }

  udpClose(id) {
    this.udpHandlers.delete(id >>> 0);
    this._sendJson({ op: 'udp_close', id: id >>> 0 });
  }

  tcpConnect(id, ipU32, port, handlers) {
    this.tcpHandlers.set(id >>> 0, handlers);
    this._sendJson({ op: 'tcp_connect', id: id >>> 0, ip: u32ToIpv4(ipU32 >>> 0), ipU32: ipU32 >>> 0, port: port & 0xFFFF });
  }

  tcpListen(id, port, handlers) {
    this.tcpHandlers.set(id >>> 0, handlers);
    this._sendJson({ op: 'tcp_listen', id: id >>> 0, port: port & 0xFFFF });
  }

  tcpAttachAccepted(id, handlers) {
    this.tcpHandlers.set(id >>> 0, handlers);
  }

  tcpSend(id, payload) {
    this._sendBin(BIN_TCP_SEND, id >>> 0, 0, 0, payload);
  }

  tcpShutdown(id, how) {
    this._sendJson({ op: 'tcp_shutdown', id: id >>> 0, how });
  }

  tcpClose(id) {
    this.tcpHandlers.delete(id >>> 0);
    this._sendJson({ op: 'tcp_close', id: id >>> 0 });
  }

  closeAll() {
    if (this.ws) {
      try { this.ws.close(); } catch {}
      this.ws = null;
    }
  }
}
