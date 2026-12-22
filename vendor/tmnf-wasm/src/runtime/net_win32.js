// Real WinSock2 (WS2_32.dll), WinINet (WININET.dll), and IP Helper (IPHLPAPI.DLL) implementation
// backed by BrowserNetBridge (WebSocket -> server.mjs) or a pluggable NodeNetBridge.

import { BrowserNetBridge, ipv4ToU32, u32ToIpv4 } from './net_bridge.js';

const WSAEWOULDBLOCK = 10035;
const WSAEINPROGRESS = 10036;
const WSAEINVAL = 10022;
const WSAENOTSOCK = 10038;
const WSAENOTCONN = 10057;
const WSAECONNRESET = 10054;
const WSAHOST_NOT_FOUND = 11001;

const ERROR_IO_PENDING = 997;
const ERROR_INSUFFICIENT_BUFFER = 122;
const ERROR_HTTP_HEADER_NOT_FOUND = 12150;

const INTERNET_FLAG_ASYNC = 0x10000000;
const INTERNET_FLAG_SECURE = 0x00800000;
const INTERNET_FLAG_NO_AUTO_REDIRECT = 0x00200000;

const INTERNET_STATUS_HANDLE_CREATED = 60;
const INTERNET_STATUS_HANDLE_CLOSING = 70;
const INTERNET_STATUS_REQUEST_COMPLETE = 100;

function readSockAddr(mem, saPtr) {
  const family = mem.r16(saPtr);
  const port = ((mem.r8(saPtr + 2) << 8) | mem.r8(saPtr + 3)) & 0xFFFF;
  const ipU32 = (
    (mem.r8(saPtr + 4) << 24) |
    (mem.r8(saPtr + 5) << 16) |
    (mem.r8(saPtr + 6) << 8) |
    mem.r8(saPtr + 7)
  ) >>> 0;
  return { family, port, ipU32 };
}

function writeSockAddr(mem, saPtr, ipU32, port) {
  mem.u8.fill(0, saPtr, saPtr + 16);
  mem.w16(saPtr, 2); // AF_INET
  mem.w8(saPtr + 2, (port >>> 8) & 0xFF);
  mem.w8(saPtr + 3, port & 0xFF);
  mem.w8(saPtr + 4, (ipU32 >>> 24) & 0xFF);
  mem.w8(saPtr + 5, (ipU32 >>> 16) & 0xFF);
  mem.w8(saPtr + 6, (ipU32 >>> 8) & 0xFF);
  mem.w8(saPtr + 7, ipU32 & 0xFF);
}

function parseHeadersText(raw) {
  const out = {};
  if (!raw) return out;
  for (const line of raw.split(/\r?\n/)) {
    const idx = line.indexOf(':');
    if (idx > 0) {
      const k = line.slice(0, idx).trim();
      const v = line.slice(idx + 1).trim();
      if (k) out[k] = v;
    }
  }
  return out;
}

export function registerNetworking(runtime) {
  const mem = runtime.mem;
  const thunks = runtime.thunks;
  const log = runtime.log;
  const isOffline = runtime.options?.online === false;

  const offlineBridge = {
    getLocalInfo: () => ({ hostname: 'tmnf-wasm', ip: '127.0.0.1', ipU32: 0x7F000001 }),
    resolveHostSync: (host) => {
      const k = String(host || '').trim().toLowerCase();
      if (k === 'localhost' || k === 'tmnf-wasm' || k === '127.0.0.1') return { ip: '127.0.0.1', ipU32: 0x7F000001 };
      return null;
    },
    httpRequest: (_id, _opts, onRes) => {
      queueMicrotask(() => onRes({ ok: false, status: 0, error: 12029, errorMsg: 'Offline mode', headers: {}, body: new Uint8Array(0) }));
    },
    udpBind: () => {},
    udpSend: () => {},
    udpClose: () => {},
    tcpConnect: (_id, _ip, _port, h) => { queueMicrotask(() => h?.onError?.(10051, true)); },
    tcpListen: () => {},
    tcpAttachAccepted: () => {},
    tcpSend: () => {},
    tcpShutdown: () => {},
    tcpClose: () => {},
    closeAll: () => {},
  };

  const relayUrl = runtime.options?.relayUrl || '';
  const effectiveOffline = isOffline || (!runtime.options?.netBridge && !relayUrl && typeof window !== 'undefined' && runtime.options?.requireRelay !== false);
  const bridge = effectiveOffline ? offlineBridge : (runtime.options?.netBridge || new BrowserNetBridge(log, relayUrl));
  if (effectiveOffline) log('[Net] Offline mode active — Play Solo / Hotseat / Track Editor without a server.');
  else if (relayUrl) log(`[Net] Online mode active via relay: ${relayUrl}`);

  const reg = (dll, name, nArgs, fn) => {
    thunks.register(dll, name, () => {
      const res = fn();
      mem.retStdcall(res === undefined ? 0 : res, nArgs);
    }, nArgs);
  };

  // Shared state exposed on runtime.net
  const netState = {
    bridge,
    wsaLastError: 0,
    sockets: new Map(),      // sockId -> socket state
    nextSockId: 1000,
    nextEphemeralPort: 34000,
    inetHandles: new Map(),  // hInternet -> session/connect/request obj
    nextInetHandle: 0x300001,
    pendingCallbacks: [],    // queued WinINet async completion callbacks
    hostentBuf: 0,           // lazily allocated guest buffer for gethostbyname()
    asyncResBuf: 0,          // lazily allocated 8-byte INTERNET_ASYNC_RESULT buffer
    adapterBuf: 0,
    httpReqSeq: 1,
    stats: { httpSent: 0, httpOk: 0, httpErr: 0, tcpOpen: 0, udpOpen: 0 },

    pumpCallbacks() {
      if (this.pendingCallbacks.length === 0) return;
      if (runtime._inCallbackDepth > 0) return;
      if (!this.asyncResBuf) this.asyncResBuf = mem.heapAlloc(16, true);
      while (this.pendingCallbacks.length > 0) {
        const item = this.pendingCallbacks.shift();
        if (!item.cbAddr) continue;
        // Skip REQUEST_COMPLETE if the request handle was already closed
        if (item.status === INTERNET_STATUS_REQUEST_COMPLETE && item.req && item.req.closed) continue;
        if (item.status === INTERNET_STATUS_REQUEST_COMPLETE || item.status === INTERNET_STATUS_HANDLE_CREATED) {
          mem.w32(this.asyncResBuf + 0, item.dwResult >>> 0);
          mem.w32(this.asyncResBuf + 4, item.dwError >>> 0);
          runtime.callX86(item.cbAddr, [item.hInet, item.dwContext, item.status, this.asyncResBuf, 8]);
        } else {
          runtime.callX86(item.cbAddr, [item.hInet, item.dwContext, item.status, 0, 0]);
        }
      }
    },

    closeAll() {
      for (const [id, s] of this.sockets) {
        if (s.type === 2) bridge.udpClose(id);
        else bridge.tcpClose(id);
      }
      this.sockets.clear();
      bridge.closeAll?.();
    },
  };
  runtime.net = netState;

  const setLastErr = (e) => {
    if (runtime.win32) runtime.win32.lastError = e >>> 0;
  };

  // ===================== IPHLPAPI.DLL =====================
  reg('IPHLPAPI.DLL', 'GetAdaptersInfo', 2, () => {
    const pAdapterInfo = mem.arg(0);
    const pOutBufLen = mem.arg(1);
    const STRUCT_SIZE = 640; // sizeof(IP_ADAPTER_INFO) on x86-32
    if (!pOutBufLen) return 87; // ERROR_INVALID_PARAMETER
    const bufLen = mem.r32(pOutBufLen);
    if (!pAdapterInfo || bufLen < STRUCT_SIZE) {
      mem.w32(pOutBufLen, STRUCT_SIZE);
      return 111; // ERROR_BUFFER_OVERFLOW
    }
    const local = bridge.getLocalInfo();
    mem.u8.fill(0, pAdapterInfo, pAdapterInfo + STRUCT_SIZE);
    mem.w32(pAdapterInfo + 0, 0);    // Next = NULL
    mem.w32(pAdapterInfo + 4, 1);    // ComboIndex
    mem.writeCString(pAdapterInfo + 8, '{TMNF-WASM-ADAPTER-0001}', 260);
    mem.writeCString(pAdapterInfo + 268, 'WebAssembly Virtual Ethernet Adapter', 132);
    mem.w32(pAdapterInfo + 400, 6);  // AddressLength
    mem.u8.set([0x02, 0x54, 0x4D, 0x4E, 0x46, 0x01], pAdapterInfo + 404);
    mem.w32(pAdapterInfo + 412, 1);  // Index
    mem.w32(pAdapterInfo + 416, 6);  // MIB_IF_TYPE_ETHERNET
    mem.w32(pAdapterInfo + 420, 1);  // DhcpEnabled
    // IpAddressList starts at offset 428 (Next=0, IpAddress[16]=+4, IpMask[16]=+20, Context=+36)
    mem.writeCString(pAdapterInfo + 432, local.ip || '127.0.0.1', 16);
    mem.writeCString(pAdapterInfo + 448, '255.255.255.0', 16);
    // GatewayList starts at offset 468
    const parts = (local.ip || '192.168.1.10').split('.');
    const gw = parts.length === 4 ? `${parts[0]}.${parts[1]}.${parts[2]}.1` : '127.0.0.1';
    mem.writeCString(pAdapterInfo + 472, gw, 16);
    mem.writeCString(pAdapterInfo + 488, '255.255.255.0', 16);
    mem.w32(pOutBufLen, STRUCT_SIZE);
    return 0; // ERROR_SUCCESS
  });

  // ===================== WS2_32.dll =====================
  const WS = 'WS2_32.dll';

  // ord_115: WSAStartup
  reg(WS, 'ord_115', 2, () => {
    const reqVer = mem.arg(0) & 0xFFFF, lpData = mem.arg(1);
    if (lpData) {
      mem.u8.fill(0, lpData, lpData + 400);
      mem.w16(lpData + 0, reqVer || 0x0202);
      mem.w16(lpData + 2, 0x0202);
      mem.writeCString(lpData + 4, 'WinSock 2.0', 256);
      mem.writeCString(lpData + 261, 'Running', 128);
      mem.w16(lpData + 390, 32767); // iMaxSockets
      mem.w16(lpData + 392, 65467); // iMaxUdpDg
    }
    netState.wsaLastError = 0;
    return 0;
  });

  // ord_116: WSACleanup
  reg(WS, 'ord_116', 0, () => {
    netState.wsaLastError = 0;
    return 0;
  });

  // ord_111: WSAGetLastError
  reg(WS, 'ord_111', 0, () => netState.wsaLastError >>> 0);

  // ord_113: WSACancelBlockingCall (0 args!)
  reg(WS, 'ord_113', 0, () => {
    netState.wsaLastError = 0;
    return 0;
  });

  // ord_9: htons, ord_15: ntohs, ord_8: htonl, ord_14: ntohl
  reg(WS, 'ord_9', 1, () => { const v = mem.arg(0) & 0xFFFF; return ((v & 0xFF) << 8) | (v >> 8); });
  reg(WS, 'ord_15', 1, () => { const v = mem.arg(0) & 0xFFFF; return ((v & 0xFF) << 8) | (v >> 8); });
  reg(WS, 'ord_8', 1, () => { const v = mem.arg(0); return (((v & 0xFF) << 24) | ((v & 0xFF00) << 8) | ((v >> 8) & 0xFF00) | ((v >>> 24) & 0xFF)) >>> 0; });
  reg(WS, 'ord_14', 1, () => { const v = mem.arg(0); return (((v & 0xFF) << 24) | ((v & 0xFF00) << 8) | ((v >> 8) & 0xFF00) | ((v >>> 24) & 0xFF)) >>> 0; });

  // ord_11: inet_addr(cp) -> network-order in_addr or INADDR_NONE (0xFFFFFFFF)
  reg(WS, 'ord_11', 1, () => {
    const cp = mem.arg(0);
    if (!cp) return 0xFFFFFFFF;
    const s = mem.readCString(cp).trim();
    const parts = s.split('.');
    if (parts.length !== 4) return 0xFFFFFFFF;
    const nums = parts.map((p) => (/^\d+$/.test(p) ? Number(p) : -1));
    if (nums.some((n) => n < 0 || n > 255)) return 0xFFFFFFFF;
    // Little-endian u32 whose memory bytes are [a, b, c, d]
    return ((nums[3] << 24) | (nums[2] << 16) | (nums[1] << 8) | nums[0]) >>> 0;
  });

  // ord_57: gethostname(name, namelen)
  reg(WS, 'ord_57', 2, () => {
    const local = bridge.getLocalInfo();
    mem.writeCString(mem.arg(0), local.hostname || 'tmnf-wasm', mem.arg(1));
    netState.wsaLastError = 0;
    return 0;
  });

  // ord_52: gethostbyname(name)
  reg(WS, 'ord_52', 1, () => {
    const pName = mem.arg(0);
    const host = pName ? mem.readCString(pName).trim() : bridge.getLocalInfo().hostname;
    const resolved = bridge.resolveHostSync(host);
    if (!resolved) {
      netState.wsaLastError = WSAHOST_NOT_FOUND;
      log(`[WS2] gethostbyname("${host}") -> NOT FOUND`);
      return 0;
    }
    if (!netState.hostentBuf) netState.hostentBuf = mem.heapAlloc(384, true);
    const base = netState.hostentBuf;
    const namePtr = base + 32;      // up to 256 bytes
    const aliasesPtr = base + 296;  // [NULL]
    const addrDataPtr = base + 304; // 4 bytes IPv4 in network byte order
    const addrListPtr = base + 312; // [addrDataPtr, NULL]

    mem.writeCString(namePtr, host, 256);
    mem.w32(aliasesPtr, 0);
    const u = resolved.ipU32 >>> 0;
    mem.w8(addrDataPtr + 0, (u >>> 24) & 0xFF);
    mem.w8(addrDataPtr + 1, (u >>> 16) & 0xFF);
    mem.w8(addrDataPtr + 2, (u >>> 8) & 0xFF);
    mem.w8(addrDataPtr + 3, u & 0xFF);
    mem.w32(addrListPtr + 0, addrDataPtr);
    mem.w32(addrListPtr + 4, 0);

    // struct hostent: h_name(+0), h_aliases(+4), h_addrtype(+8: i16), h_length(+10: i16), h_addr_list(+12)
    mem.w32(base + 0, namePtr);
    mem.w32(base + 4, aliasesPtr);
    mem.w16(base + 8, 2);  // AF_INET
    mem.w16(base + 10, 4); // 4 bytes IPv4
    mem.w32(base + 12, addrListPtr);

    netState.wsaLastError = 0;
    log(`[WS2] gethostbyname("${host}") -> ${resolved.ip}`);
    return base;
  });

  // Helper: create a socket record
  const createSockObj = (id, type, proto) => {
    const s = {
      id,
      type, // 1 = SOCK_STREAM, 2 = SOCK_DGRAM
      proto,
      nonBlocking: false,
      bound: false,
      localIp: bridge.getLocalInfo().ipU32,
      localPort: 0,
      remoteIp: 0,
      remotePort: 0,
      state: 'new', // new | connecting | connected | listening | closed | error
      error: 0,
      eof: false,
      udpQueue: [],    // [{ ipU32, port, data: Uint8Array }]
      tcpChunks: [],   // [Uint8Array]
      tcpHeadOff: 0,
      tcpAvail: 0,
      acceptQueue: [], // [{ newId, remoteIp, remotePort }]
    };
    netState.sockets.set(id, s);
    return s;
  };

  // ord_23: socket(af, type, protocol)
  reg(WS, 'ord_23', 3, () => {
    const af = mem.arg(0), type = mem.arg(1), proto = mem.arg(2);
    if (af !== 2 || (type !== 1 && type !== 2)) {
      netState.wsaLastError = WSAEINVAL;
      return 0xFFFFFFFF;
    }
    const id = netState.nextSockId++;
    createSockObj(id, type, proto);
    if (type === 2) netState.stats.udpOpen++;
    else netState.stats.tcpOpen++;
    netState.wsaLastError = 0;
    return id;
  });

  // ord_3: closesocket(s)
  reg(WS, 'ord_3', 1, () => {
    const id = mem.arg(0);
    const s = netState.sockets.get(id);
    if (!s) { netState.wsaLastError = WSAENOTSOCK; return -1; }
    s.state = 'closed';
    if (s.type === 2) bridge.udpClose(id);
    else bridge.tcpClose(id);
    netState.sockets.delete(id);
    netState.wsaLastError = 0;
    return 0;
  });

  // ord_2: bind(s, name, namelen)
  reg(WS, 'ord_2', 3, () => {
    const id = mem.arg(0), saPtr = mem.arg(1);
    const s = netState.sockets.get(id);
    if (!s) { netState.wsaLastError = WSAENOTSOCK; return -1; }
    const { ipU32, port } = readSockAddr(mem, saPtr);
    s.localIp = ipU32 || bridge.getLocalInfo().ipU32;
    s.localPort = port || (netState.nextEphemeralPort++);
    s.bound = true;
    if (s.type === 2) {
      bridge.udpBind(id, port, {
        onBound: (ok, actualPort, errno) => {
          if (ok && actualPort) s.localPort = actualPort;
          if (!ok) { s.error = errno || 10048; }
        },
        onData: (fromIp, fromPort, payload) => {
          if (s.udpQueue.length < 512) {
            s.udpQueue.push({ ipU32: fromIp, port: fromPort, data: payload });
          }
        },
      });
    }
    netState.wsaLastError = 0;
    return 0;
  });

  // ord_6: getsockname(s, name, namelen)
  reg(WS, 'ord_6', 3, () => {
    const id = mem.arg(0), saPtr = mem.arg(1), lenPtr = mem.arg(2);
    const s = netState.sockets.get(id);
    if (!s) { netState.wsaLastError = WSAENOTSOCK; return -1; }
    if (saPtr) writeSockAddr(mem, saPtr, s.localIp, s.localPort);
    if (lenPtr) mem.w32(lenPtr, 16);
    netState.wsaLastError = 0;
    return 0;
  });

  // ord_10: ioctlsocket(s, cmd, argp)
  reg(WS, 'ord_10', 3, () => {
    const id = mem.arg(0), cmd = mem.arg(1) >>> 0, argp = mem.arg(2);
    const s = netState.sockets.get(id);
    if (!s) { netState.wsaLastError = WSAENOTSOCK; return -1; }
    if (cmd === 0x8004667E) { // FIONBIO
      s.nonBlocking = mem.r32(argp) !== 0;
    } else if (cmd === 0x4004667F) { // FIONREAD
      const avail = s.type === 2 ? (s.udpQueue.length > 0 ? s.udpQueue[0].data.length : 0) : s.tcpAvail;
      mem.w32(argp, avail >>> 0);
    }
    netState.wsaLastError = 0;
    return 0;
  });

  // ord_21: setsockopt(s, level, optname, optval, optlen)
  reg(WS, 'ord_21', 5, () => {
    const id = mem.arg(0);
    if (!netState.sockets.has(id)) { netState.wsaLastError = WSAENOTSOCK; return -1; }
    netState.wsaLastError = 0;
    return 0;
  });

  // ord_7: getsockopt(s, level, optname, optval, optlen)
  reg(WS, 'ord_7', 5, () => {
    const id = mem.arg(0), optname = mem.arg(2), optval = mem.arg(3), optlen = mem.arg(4);
    const s = netState.sockets.get(id);
    if (!s) { netState.wsaLastError = WSAENOTSOCK; return -1; }
    let val = 0;
    if (optname === 0x1007) { // SO_ERROR
      val = s.error >>> 0;
      s.error = 0;
    } else if (optname === 0x1008) { // SO_TYPE
      val = s.type;
    } else if (optname === 0x1001 || optname === 0x1002) { // SO_SNDBUF / SO_RCVBUF
      val = 65536;
    }
    if (optval) mem.w32(optval, val);
    if (optlen) mem.w32(optlen, 4);
    netState.wsaLastError = 0;
    return 0;
  });

  // ord_4: connect(s, name, namelen)
  reg(WS, 'ord_4', 3, () => {
    const id = mem.arg(0), saPtr = mem.arg(1);
    const s = netState.sockets.get(id);
    if (!s) { netState.wsaLastError = WSAENOTSOCK; return -1; }
    const { ipU32, port } = readSockAddr(mem, saPtr);
    s.remoteIp = ipU32;
    s.remotePort = port;
    if (s.type === 2) {
      s.state = 'connected';
      netState.wsaLastError = 0;
      return 0;
    }
    if (s.state === 'connecting') { netState.wsaLastError = 10037 /* WSAEALREADY */; return -1; }
    if (s.state === 'connected') { netState.wsaLastError = 10056 /* WSAEISCONN */; return -1; }
    s.state = 'connecting';
    s.error = 0;
    s.eof = false;
    log(`[WS2] TCP connect(${id}) -> ${u32ToIpv4(ipU32)}:${port}`);
    bridge.tcpConnect(id, ipU32, port, {
      onConnected: (localIp, localPort) => {
        if (s.state === 'closed') return;
        s.state = 'connected';
        if (localIp) s.localIp = localIp;
        if (localPort) s.localPort = localPort;
        log(`[WS2] TCP connected(${id}) ${u32ToIpv4(ipU32)}:${port}`);
      },
      onData: (chunk) => {
        if (s.state === 'closed' || chunk.length === 0) return;
        s.tcpChunks.push(chunk);
        s.tcpAvail += chunk.length;
      },
      onEof: () => {
        s.eof = true;
      },
      onError: (errno) => {
        s.error = errno || WSAECONNRESET;
        if (s.state === 'connecting') s.state = 'error';
        else s.eof = true;
        log(`[WS2] TCP error(${id}) errno=${s.error}`);
      },
      onClosed: () => {
        s.eof = true;
      },
    });
    if (s.nonBlocking) {
      netState.wsaLastError = WSAEWOULDBLOCK;
      return -1;
    }
    netState.wsaLastError = WSAEINPROGRESS;
    return -1;
  });

  // ord_13: listen(s, backlog)
  reg(WS, 'ord_13', 2, () => {
    const id = mem.arg(0);
    const s = netState.sockets.get(id);
    if (!s) { netState.wsaLastError = WSAENOTSOCK; return -1; }
    s.state = 'listening';
    bridge.tcpListen(id, s.localPort, {
      onListen: (ok, port, errno) => {
        if (ok && port) s.localPort = port;
        if (!ok) { s.state = 'error'; s.error = errno || 10048; }
      },
      onAccept: (newId, remoteIp, remotePort) => {
        s.acceptQueue.push({ newId, remoteIp, remotePort });
      },
    });
    netState.wsaLastError = 0;
    return 0;
  });

  // ord_1: accept(s, addr, addrlen)
  reg(WS, 'ord_1', 3, () => {
    const id = mem.arg(0), addrPtr = mem.arg(1), lenPtr = mem.arg(2);
    const s = netState.sockets.get(id);
    if (!s) { netState.wsaLastError = WSAENOTSOCK; return 0xFFFFFFFF; }
    if (s.acceptQueue.length === 0) {
      netState.wsaLastError = WSAEWOULDBLOCK;
      return 0xFFFFFFFF;
    }
    const acc = s.acceptQueue.shift();
    const cs = createSockObj(acc.newId, 1, 6);
    cs.state = 'connected';
    cs.nonBlocking = s.nonBlocking;
    cs.localPort = s.localPort;
    cs.remoteIp = acc.remoteIp;
    cs.remotePort = acc.remotePort;
    bridge.tcpAttachAccepted(acc.newId, {
      onData: (chunk) => {
        if (cs.state === 'closed' || chunk.length === 0) return;
        cs.tcpChunks.push(chunk);
        cs.tcpAvail += chunk.length;
      },
      onEof: () => { cs.eof = true; },
      onError: (errno) => { cs.error = errno || WSAECONNRESET; cs.eof = true; },
      onClosed: () => { cs.eof = true; },
    });
    if (addrPtr) writeSockAddr(mem, addrPtr, acc.remoteIp, acc.remotePort);
    if (lenPtr) mem.w32(lenPtr, 16);
    netState.wsaLastError = 0;
    return acc.newId;
  });

  // ord_18: select(nfds, readfds, writefds, exceptfds, timeout)
  reg(WS, 'ord_18', 5, () => {
    const readPtr = mem.arg(1), writePtr = mem.arg(2), exceptPtr = mem.arg(3);
    let total = 0;

    const filterSet = (setPtr, pred) => {
      if (!setPtr) return;
      const cnt = Math.min(64, mem.r32(setPtr));
      const ready = [];
      for (let i = 0; i < cnt; i++) {
        const fd = mem.r32(setPtr + 4 + i * 4);
        const s = netState.sockets.get(fd);
        if (s && pred(s)) ready.push(fd);
      }
      mem.w32(setPtr, ready.length);
      for (let i = 0; i < ready.length; i++) mem.w32(setPtr + 4 + i * 4, ready[i]);
      total += ready.length;
    };

    filterSet(readPtr, (s) => (
      (s.type === 2 && s.udpQueue.length > 0) ||
      (s.type === 1 && (s.tcpAvail > 0 || s.eof || s.acceptQueue.length > 0))
    ));
    filterSet(writePtr, (s) => s.type === 2 || s.state === 'connected');
    filterSet(exceptPtr, (s) => s.state === 'error');

    netState.wsaLastError = 0;
    return total;
  });

  // ord_151: __WSAFDIsSet(s, set)
  reg(WS, 'ord_151', 2, () => {
    const fd = mem.arg(0), setPtr = mem.arg(1);
    if (!setPtr) return 0;
    const cnt = Math.min(64, mem.r32(setPtr));
    for (let i = 0; i < cnt; i++) {
      if (mem.r32(setPtr + 4 + i * 4) === fd) return 1;
    }
    return 0;
  });

  // Helper: pull bytes from TCP receive queue
  const readTcpBuf = (s, dstPtr, maxLen, peek) => {
    if (s.tcpAvail === 0) {
      if (s.eof) return 0;
      if (s.state === 'error') { netState.wsaLastError = s.error || WSAECONNRESET; return -1; }
      netState.wsaLastError = WSAEWOULDBLOCK;
      return -1;
    }
    const want = Math.min(maxLen, s.tcpAvail);
    let copied = 0;
    let ci = 0;
    let off = s.tcpHeadOff;
    while (copied < want && ci < s.tcpChunks.length) {
      const ch = s.tcpChunks[ci];
      const n = Math.min(want - copied, ch.length - off);
      mem.u8.set(ch.subarray(off, off + n), dstPtr + copied);
      copied += n;
      off += n;
      if (off >= ch.length) {
        ci++;
        off = 0;
      }
    }
    if (!peek) {
      if (ci > 0) s.tcpChunks.splice(0, ci);
      s.tcpHeadOff = off;
      s.tcpAvail -= copied;
    }
    netState.wsaLastError = 0;
    return copied;
  };

  // ord_19: send(s, buf, len, flags)
  reg(WS, 'ord_19', 4, () => {
    const id = mem.arg(0), bufPtr = mem.arg(1), len = mem.arg(2) | 0;
    const s = netState.sockets.get(id);
    if (!s) { netState.wsaLastError = WSAENOTSOCK; return -1; }
    if (s.state === 'connecting') { netState.wsaLastError = WSAEWOULDBLOCK; return -1; }
    if (s.state === 'error' || s.state === 'closed') { netState.wsaLastError = s.error || WSAECONNRESET; return -1; }
    if (s.state !== 'connected') { netState.wsaLastError = WSAENOTCONN; return -1; }
    if (len <= 0) { netState.wsaLastError = 0; return 0; }
    const bytes = mem.u8.slice(bufPtr, bufPtr + len);
    if (s.type === 2) bridge.udpSend(id, s.remoteIp, s.remotePort, bytes);
    else bridge.tcpSend(id, bytes);
    netState.wsaLastError = 0;
    return len;
  });

  // ord_16: recv(s, buf, len, flags)
  reg(WS, 'ord_16', 4, () => {
    const id = mem.arg(0), bufPtr = mem.arg(1), len = mem.arg(2) | 0, flags = mem.arg(3);
    const s = netState.sockets.get(id);
    if (!s) { netState.wsaLastError = WSAENOTSOCK; return -1; }
    if (len <= 0) { netState.wsaLastError = 0; return 0; }
    if (s.type === 2) {
      if (s.udpQueue.length === 0) { netState.wsaLastError = WSAEWOULDBLOCK; return -1; }
      const pkt = (flags & 2) ? s.udpQueue[0] : s.udpQueue.shift();
      const n = Math.min(len, pkt.data.length);
      mem.u8.set(pkt.data.subarray(0, n), bufPtr);
      netState.wsaLastError = 0;
      return n;
    }
    return readTcpBuf(s, bufPtr, len, (flags & 2) !== 0);
  });

  // WSARecv(s, lpBuffers, dwBufferCount, lpNumberOfBytesRecvd, lpFlags, lpOverlapped, lpCompletionRoutine)
  reg(WS, 'WSARecv', 7, () => {
    const id = mem.arg(0), bufsPtr = mem.arg(1), bufCnt = mem.arg(2);
    const bytesRecvdPtr = mem.arg(3), flagsPtr = mem.arg(4);
    const s = netState.sockets.get(id);
    if (!s) { netState.wsaLastError = WSAENOTSOCK; return -1; }
    const flags = flagsPtr ? mem.r32(flagsPtr) : 0;
    if (s.type === 2) {
      if (s.udpQueue.length === 0) { netState.wsaLastError = WSAEWOULDBLOCK; return -1; }
      const pkt = (flags & 2) ? s.udpQueue[0] : s.udpQueue.shift();
      let off = 0;
      for (let i = 0; i < bufCnt && off < pkt.data.length; i++) {
        const bLen = mem.r32(bufsPtr + i * 8);
        const bPtr = mem.r32(bufsPtr + i * 8 + 4);
        const n = Math.min(bLen, pkt.data.length - off);
        if (n > 0) mem.u8.set(pkt.data.subarray(off, off + n), bPtr);
        off += n;
      }
      if (bytesRecvdPtr) mem.w32(bytesRecvdPtr, off >>> 0);
      netState.wsaLastError = 0;
      return 0;
    }
    let total = 0;
    for (let i = 0; i < bufCnt; i++) {
      const bLen = mem.r32(bufsPtr + i * 8);
      const bPtr = mem.r32(bufsPtr + i * 8 + 4);
      const r = readTcpBuf(s, bPtr, bLen, (flags & 2) !== 0);
      if (r < 0) {
        if (total > 0) break;
        return -1;
      }
      total += r;
      if (r < bLen) break;
    }
    if (bytesRecvdPtr) mem.w32(bytesRecvdPtr, total >>> 0);
    netState.wsaLastError = 0;
    return 0;
  });

  // ord_20: sendto(s, buf, len, flags, to, tolen)
  reg(WS, 'ord_20', 6, () => {
    const id = mem.arg(0), bufPtr = mem.arg(1), len = mem.arg(2) | 0, toPtr = mem.arg(4);
    const s = netState.sockets.get(id);
    if (!s) { netState.wsaLastError = WSAENOTSOCK; return -1; }
    const { ipU32, port } = toPtr ? readSockAddr(mem, toPtr) : { ipU32: s.remoteIp, port: s.remotePort };
    if (!s.bound && s.type === 2) {
      s.bound = true;
      s.localPort = netState.nextEphemeralPort++;
      bridge.udpBind(id, 0, {
        onBound: (ok, actualPort) => { if (ok && actualPort) s.localPort = actualPort; },
        onData: (fromIp, fromPort, payload) => {
          if (s.udpQueue.length < 512) s.udpQueue.push({ ipU32: fromIp, port: fromPort, data: payload });
        },
      });
    }
    const bytes = len > 0 ? mem.u8.slice(bufPtr, bufPtr + len) : new Uint8Array(0);
    bridge.udpSend(id, ipU32, port, bytes);
    netState.wsaLastError = 0;
    return len;
  });

  // ord_17: recvfrom(s, buf, len, flags, from, fromlen)
  reg(WS, 'ord_17', 6, () => {
    const id = mem.arg(0), bufPtr = mem.arg(1), len = mem.arg(2) | 0, flags = mem.arg(3);
    const fromPtr = mem.arg(4), fromLenPtr = mem.arg(5);
    const s = netState.sockets.get(id);
    if (!s) { netState.wsaLastError = WSAENOTSOCK; return -1; }
    if (s.udpQueue.length === 0) {
      netState.wsaLastError = WSAEWOULDBLOCK;
      return -1;
    }
    const pkt = (flags & 2) ? s.udpQueue[0] : s.udpQueue.shift();
    const n = Math.min(len, pkt.data.length);
    if (n > 0) mem.u8.set(pkt.data.subarray(0, n), bufPtr);
    if (fromPtr) writeSockAddr(mem, fromPtr, pkt.ipU32, pkt.port);
    if (fromLenPtr) mem.w32(fromLenPtr, 16);
    netState.wsaLastError = 0;
    return n;
  });

  // ord_22: shutdown(s, how)
  reg(WS, 'ord_22', 2, () => {
    const id = mem.arg(0), how = mem.arg(1);
    const s = netState.sockets.get(id);
    if (!s) { netState.wsaLastError = WSAENOTSOCK; return -1; }
    if (s.type === 1) bridge.tcpShutdown(id, how);
    netState.wsaLastError = 0;
    return 0;
  });

  // ===================== WININET.dll =====================
  const WI = 'WININET.dll';

  reg(WI, 'InternetAttemptConnect', 1, () => {
    if (isOffline) { setLastErr(12029); return 1; }
    setLastErr(0);
    return 0; // ERROR_SUCCESS!
  });

  reg(WI, 'InternetCheckConnectionA', 3, () => {
    if (isOffline) { setLastErr(12029); return 0; } // FALSE (offline)
    setLastErr(0);
    return 1; // TRUE (online)
  });

  reg(WI, 'InternetOpenA', 5, () => {
    const agent = mem.arg(0) ? mem.readCString(mem.arg(0)) : 'GameBox';
    const flags = mem.arg(4) >>> 0;
    const h = netState.nextInetHandle++;
    netState.inetHandles.set(h, { kind: 'session', h, agent, flags, callback: 0 });
    setLastErr(0);
    return h;
  });

  reg(WI, 'InternetSetStatusCallback', 2, () => {
    const h = mem.arg(0), cb = mem.arg(1) >>> 0;
    const obj = netState.inetHandles.get(h);
    if (!obj) return 0xFFFFFFFF; // INTERNET_INVALID_STATUS_CALLBACK
    const prev = obj.callback || 0;
    obj.callback = cb;
    setLastErr(0);
    return prev;
  });

  reg(WI, 'InternetConnectA', 8, () => {
    const hSession = mem.arg(0);
    const host = mem.arg(1) ? mem.readCString(mem.arg(1)) : '';
    const port = mem.arg(2) & 0xFFFF;
    const user = mem.arg(3) ? mem.readCString(mem.arg(3)) : '';
    const pass = mem.arg(4) ? mem.readCString(mem.arg(4)) : '';
    const flags = mem.arg(6) >>> 0;
    const context = mem.arg(7) >>> 0;
    const session = netState.inetHandles.get(hSession);
    if (!session) { setLastErr(6); return 0; }
    const h = netState.nextInetHandle++;
    netState.inetHandles.set(h, {
      kind: 'connect',
      h,
      session,
      host,
      port: port || 80,
      user,
      pass,
      flags,
      context,
      callback: session.callback || 0,
    });
    setLastErr(0);
    return h;
  });

  reg(WI, 'HttpOpenRequestA', 8, () => {
    const hConnect = mem.arg(0);
    const verb = mem.arg(1) ? mem.readCString(mem.arg(1)) : 'GET';
    const path = mem.arg(2) ? mem.readCString(mem.arg(2)) : '/';
    const flags = mem.arg(6) >>> 0;
    const context = mem.arg(7) >>> 0;
    const conn = netState.inetHandles.get(hConnect);
    if (!conn || conn.kind !== 'connect') { setLastErr(6); return 0; }
    const isHttps = ((flags & INTERNET_FLAG_SECURE) !== 0) || conn.port === 443;
    const defaultPort = isHttps ? 443 : 80;
    const portPart = conn.port && conn.port !== defaultPort ? `:${conn.port}` : '';
    const cleanPath = path.startsWith('/') ? path : `/${path}`;
    const url = `${isHttps ? 'https' : 'http'}://${conn.host}${portPart}${cleanPath}`;
    const h = netState.nextInetHandle++;
    const reqObj = {
      kind: 'request',
      h,
      conn,
      session: conn.session,
      verb: verb || 'GET',
      path: cleanPath,
      url,
      flags,
      context,
      callback: conn.callback || conn.session?.callback || 0,
      secFlags: 0,
      response: null,
      readPos: 0,
      closed: false,
    };
    netState.inetHandles.set(h, reqObj);
    // WinINet async mode fires INTERNET_STATUS_HANDLE_CREATED (0x3C = 60) -> triggers CNetHttpClient::Poll state 0 -> HttpSendRequestA!
    if (reqObj.callback && context) {
      netState.pendingCallbacks.push({
        cbAddr: reqObj.callback,
        hInet: h,
        dwContext: context,
        status: INTERNET_STATUS_HANDLE_CREATED,
        dwResult: h,
        dwError: 0,
        req: reqObj,
      });
    }
    setLastErr(0);
    return h;
  });

  reg(WI, 'HttpSendRequestA', 5, () => {
    const hReq = mem.arg(0);
    const hdrPtr = mem.arg(1), hdrLen = mem.arg(2) >>> 0;
    const optPtr = mem.arg(3), optLen = mem.arg(4) >>> 0;
    const req = netState.inetHandles.get(hReq);
    if (!req || req.kind !== 'request') { setLastErr(6); return 0; }

    let hdrStr = '';
    if (hdrPtr && hdrLen !== 0) {
      if (hdrLen === 0xFFFFFFFF) hdrStr = mem.readCString(hdrPtr);
      else hdrStr = mem.readCString(hdrPtr, hdrLen);
    }
    const headers = parseHeadersText(hdrStr);
    if (req.session?.agent && !headers['User-Agent']) headers['User-Agent'] = req.session.agent;
    const body = (optPtr && optLen > 0) ? mem.u8.slice(optPtr, optPtr + optLen) : null;
    const isAsync = ((req.session?.flags || 0) & INTERNET_FLAG_ASYNC) !== 0;
    const noAutoRedirect = (req.flags & INTERNET_FLAG_NO_AUTO_REDIRECT) !== 0;

    const reqId = netState.httpReqSeq++;
    netState.stats.httpSent++;
    log(`[HTTP] ${req.verb} ${req.url}${body ? ` (${body.length}B body)` : ''}`);

    bridge.httpRequest(reqId, {
      method: req.verb,
      url: req.url,
      headers,
      body,
      noAutoRedirect,
    }, (res) => {
      if (res.ok) netState.stats.httpOk++;
      else netState.stats.httpErr++;
      log(`[HTTP] <- ${res.ok ? `${res.status} (${res.body?.length || 0}B)` : `ERR ${res.error} (${res.errorMsg})`} ${req.url}`);
      req.response = res;
      req.readPos = 0;
      const cb = req.callback || req.session?.callback || 0;
      if (cb && req.context && !req.closed) {
        netState.pendingCallbacks.push({
          cbAddr: cb,
          hInet: hReq,
          dwContext: req.context,
          status: INTERNET_STATUS_REQUEST_COMPLETE,
          dwResult: res.ok ? 1 : 0,
          dwError: res.ok ? 0 : (res.error || 12029),
          req,
        });
      }
    });

    if (isAsync) {
      setLastErr(ERROR_IO_PENDING);
      return 0; // FALSE + ERROR_IO_PENDING -> CNetHttpClient::Poll waits for Callback(100)!
    }
    setLastErr(0);
    return 1;
  });

  reg(WI, 'HttpQueryInfoA', 5, () => {
    const hReq = mem.arg(0);
    const infoLevel = mem.arg(1) >>> 0;
    const bufPtr = mem.arg(2);
    const lenPtr = mem.arg(3);
    const req = netState.inetHandles.get(hReq);
    if (!req || !req.response || !lenPtr) {
      setLastErr(ERROR_HTTP_HEADER_NOT_FOUND);
      return 0;
    }
    const res = req.response;
    const baseLevel = infoLevel & 0xFFFF;
    const wantNumber = (infoLevel & 0x20000000) !== 0;

    let val = null;
    if (baseLevel === 19) val = String(res.status || 200); // HTTP_QUERY_STATUS_CODE
    else if (baseLevel === 20) val = res.statusText || 'OK'; // HTTP_QUERY_STATUS_TEXT
    else if (baseLevel === 1) val = res.headers['content-type'] ?? null; // HTTP_QUERY_CONTENT_TYPE
    else if (baseLevel === 29) val = res.headers['content-length'] ?? String(res.body ? res.body.length : 0); // HTTP_QUERY_CONTENT_LENGTH
    else if (baseLevel === 53) { // HTTP_QUERY_CONTENT_RANGE
      val = res.headers['content-range'] ?? null;
      if (val === null) {
        // CNetHttpClient::Poll treats ret=0 & GetLastError()==0 as "bytes 0-..." (restart from 0)
        setLastErr(0);
        return 0;
      }
    }
    else if (baseLevel === 9) val = res.headers['date'] ?? null;
    else if (baseLevel === 11) val = res.headers['last-modified'] ?? null;
    else if (baseLevel === 33) val = res.headers['location'] ?? null;
    else if (baseLevel === 22) { // HTTP_QUERY_RAW_HEADERS_CRLF
      const lines = [`HTTP/1.1 ${res.status || 200} ${res.statusText || 'OK'}`];
      for (const [k, v] of Object.entries(res.headers || {})) lines.push(`${k}: ${v}`);
      val = lines.join('\r\n') + '\r\n\r\n';
    }

    if (val === null || val === undefined) {
      setLastErr(ERROR_HTTP_HEADER_NOT_FOUND);
      return 0;
    }

    const cap = mem.r32(lenPtr);
    if (wantNumber) {
      if (cap < 4 || !bufPtr) { mem.w32(lenPtr, 4); setLastErr(ERROR_INSUFFICIENT_BUFFER); return 0; }
      mem.w32(bufPtr, parseInt(val, 10) || 0);
      mem.w32(lenPtr, 4);
      setLastErr(0);
      return 1;
    }

    const bytes = new TextEncoder().encode(val);
    if (!bufPtr || cap < bytes.length + 1) {
      mem.w32(lenPtr, bytes.length + 1);
      setLastErr(ERROR_INSUFFICIENT_BUFFER);
      return 0;
    }
    mem.u8.set(bytes, bufPtr);
    mem.w8(bufPtr + bytes.length, 0);
    mem.w32(lenPtr, bytes.length);
    setLastErr(0);
    return 1;
  });

  reg(WI, 'InternetQueryOptionA', 4, () => {
    const h = mem.arg(0), opt = mem.arg(1) >>> 0, bufPtr = mem.arg(2), lenPtr = mem.arg(3);
    const obj = netState.inetHandles.get(h);
    if (!obj || !lenPtr) { setLastErr(6); return 0; }
    const cap = mem.r32(lenPtr);
    if (opt === 31) { // INTERNET_OPTION_SECURITY_FLAGS
      if (!bufPtr || cap < 4) { mem.w32(lenPtr, 4); setLastErr(ERROR_INSUFFICIENT_BUFFER); return 0; }
      mem.w32(bufPtr, obj.secFlags || 0);
      mem.w32(lenPtr, 4);
      setLastErr(0);
      return 1;
    }
    if (opt === 34) { // INTERNET_OPTION_URL
      const url = obj.response?.finalUrl || obj.url || '';
      const bytes = new TextEncoder().encode(url);
      if (!bufPtr || cap < bytes.length + 1) {
        mem.w32(lenPtr, bytes.length + 1);
        setLastErr(ERROR_INSUFFICIENT_BUFFER);
        return 0;
      }
      mem.u8.set(bytes, bufPtr);
      mem.w8(bufPtr + bytes.length, 0);
      mem.w32(lenPtr, bytes.length);
      setLastErr(0);
      return 1;
    }
    setLastErr(0);
    return 1;
  });

  reg(WI, 'InternetSetOptionA', 4, () => {
    const h = mem.arg(0), opt = mem.arg(1) >>> 0, bufPtr = mem.arg(2);
    const obj = netState.inetHandles.get(h);
    if (obj && opt === 31 && bufPtr) obj.secFlags = mem.r32(bufPtr);
    setLastErr(0);
    return 1;
  });

  reg(WI, 'InternetReadFile', 4, () => {
    const hReq = mem.arg(0), bufPtr = mem.arg(1), want = mem.arg(2) >>> 0, outReadPtr = mem.arg(3);
    const req = netState.inetHandles.get(hReq);
    if (!req || !req.response) {
      if (outReadPtr) mem.w32(outReadPtr, 0);
      setLastErr(6);
      return 0;
    }
    const body = req.response.body || new Uint8Array(0);
    const avail = Math.max(0, body.length - req.readPos);
    const n = Math.min(avail, want);
    if (n > 0 && bufPtr) {
      mem.u8.set(body.subarray(req.readPos, req.readPos + n), bufPtr);
      req.readPos += n;
    }
    if (outReadPtr) mem.w32(outReadPtr, n >>> 0);
    setLastErr(0);
    return 1;
  });

  reg(WI, 'InternetCloseHandle', 1, () => {
    const h = mem.arg(0);
    const obj = netState.inetHandles.get(h);
    if (!obj) { setLastErr(0); return 1; }
    obj.closed = true;
    netState.inetHandles.delete(h);
    if (obj.kind === 'request' && obj.callback && obj.context) {
      // Queue HANDLE_CLOSING (0x46 = 70) so CNetHttpClient cleans up its limbo list
      netState.pendingCallbacks.push({
        cbAddr: obj.callback,
        hInet: h,
        dwContext: obj.context,
        status: INTERNET_STATUS_HANDLE_CLOSING,
        dwResult: 0,
        dwError: 0,
        req: obj,
      });
    }
    setLastErr(0);
    return 1;
  });
}
