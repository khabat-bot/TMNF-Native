import { APP_WIN_ROOT, DOCS_WIN_ROOT, USER_TM_WIN_ROOT, normalizeWinPath } from './vfs.js';
import { TEB_ADDR, MEM_SIZE } from './memory.js';

// Windows FILETIME epoch offset (1601-01-01 to 1970-01-01 in 100ns ticks)
const FILETIME_EPOCH = 116444736000000000n;
// Fixed 2008-04-16 FILETIME for read-only installed TMNF assets so pre-seeded Config\checksum.txt stays valid
const ASSET_FILETIME = 128528000000000000n;

function nowFileTime() {
  return BigInt(Date.now()) * 10000n + FILETIME_EPOCH;
}
function fileTimeFromMs(ms) {
  return ms ? (BigInt(Math.floor(ms)) * 10000n + FILETIME_EPOCH) : ASSET_FILETIME;
}

export function registerWin32(runtime) {
  const { mem, thunks, vfs, log } = runtime;
  const reg = (dll, name, nArgs, fn) => {
    thunks.register(dll, name, () => {
      const ret = fn();
      if (ret !== undefined && ret !== '__NO_RET__') {
        mem.retStdcall(ret, nArgs);
      } else if (ret === undefined) {
        mem.retStdcall(0, nArgs);
      }
    }, nArgs);
  };
  const regCdecl = (dll, name, fn) => reg(dll, name, 0, fn);

  const env = runtime.win32 = {
    get lastError() { return mem.r32(TEB_ADDR + 0x34); },
    set lastError(v) { mem.w32(TEB_ADDR + 0x34, v >>> 0); },
    nextHandle: 0x10000,
    tls: new Uint32Array(1024),
    tlsUsed: new Uint8Array(1024),
    handles: new Map(), // handle -> { type, ... }
    regKeys: new Map(),
    wndClasses: new Map(),
    windows: new Map(),
    mainHwnd: 0,
    mainWndProc: 0,
    msgQueue: [],
    keyState: new Uint8Array(256),
    cursorX: 400,
    cursorY: 300,
    startTime: Date.now(),
    perfBase: runtime._perfBase ?? (typeof performance !== 'undefined' ? performance.now() : Date.now()),
    envBlockA: 0,
    envBlockW: 0,
    cmdLineA: 0,
    cmdLineW: 0,
    exePathA: `${APP_WIN_ROOT}\\TmForever.exe`,
    exePathW: `${APP_WIN_ROOT}\\TmForever.exe`,
    loadedModules: new Map([
      ['tmforever.exe', 0x00400000],
      ['kernel32.dll', 0x77000000],
      ['user32.dll', 0x77100000],
      ['gdi32.dll', 0x77200000],
      ['advapi32.dll', 0x77300000],
      ['d3d9.dll', 0x77400000],
      ['dinput8.dll', 0x77500000],
      ['openal32.dll', 0x77600000],
      ['winmm.dll', 0x77700000],
      ['ws2_32.dll', 0x77800000],
      ['wininet.dll', 0x77900000],
      ['shell32.dll', 0x77A00000],
      ['shfolder.dll', 0x77B00000],
      ['ole32.dll', 0x77C00000],
      ['oleaut32.dll', 0x77D00000],
      ['version.dll', 0x77E00000],
      ['rpcrt4.dll', 0x77F00000],
      ['binkw32.dll', 0x78000000],
      ['avifil32.dll', 0x78100000],
      ['iphlpapi.dll', 0x78200000],
      ['comdlg32.dll', 0x78300000],
      ['msvcrt.dll', 0x78400000],
      ['ntdll.dll', 0x78500000],
    ]),
    moduleHandleToName: new Map(),
    shouldYield: false,
    exited: false,
    exitCode: 0,
    traceApi: !!runtime.options?.traceApi,
  };
  for (const [k, v] of env.loadedModules) env.moduleHandleToName.set(v, k);

  // Initialize command line & environment blocks in guest memory
  const cmdStr = runtime.options?.commandLine || `"${env.exePathA}" /nologs`;
  env.cmdLineA = mem.allocCString(cmdStr);
  env.cmdLineW = mem.allocWString(cmdStr);
  const envStr = `PATH=C:\\Windows\\System32\0TEMP=C:\\Temp\0TMP=C:\\Temp\0USERPROFILE=C:\\Users\\Player\0USERNAME=Player\0COMPUTERNAME=WASM-PC\0OS=Windows_NT\0\0`;
  env.envBlockA = mem.heapAlloc(envStr.length + 2, true);
  for (let i = 0; i < envStr.length; i++) mem.w8(env.envBlockA + i, envStr.charCodeAt(i));
  env.envBlockW = mem.heapAlloc((envStr.length + 2) * 2, true);
  for (let i = 0; i < envStr.length; i++) mem.w16(env.envBlockW + i * 2, envStr.charCodeAt(i));

  const newHandle = (obj) => {
    const h = env.nextHandle++;
    env.handles.set(h, obj);
    return h;
  };

  function writeFindDataW(ptr, entry) {
    mem.u8.fill(0, ptr, ptr + 592);
    mem.w32(ptr + 0, entry.isDir ? 0x10 : 0x80); // dwFileAttributes
    const ft = fileTimeFromMs(entry.mtime);
    mem.w64(ptr + 4, ft);
    mem.w64(ptr + 12, ft);
    mem.w64(ptr + 20, ft);
    mem.w32(ptr + 28, Math.floor((entry.size || 0) / 0x100000000));
    mem.w32(ptr + 32, (entry.size || 0) >>> 0);
    mem.writeWString(ptr + 44, entry.name, 260);
  }

  function writeSystemTime(ptr, d) {
    mem.w16(ptr + 0, d.getUTCFullYear());
    mem.w16(ptr + 2, d.getUTCMonth() + 1);
    mem.w16(ptr + 4, d.getUTCDay());
    mem.w16(ptr + 6, d.getUTCDate());
    mem.w16(ptr + 8, d.getUTCHours());
    mem.w16(ptr + 10, d.getUTCMinutes());
    mem.w16(ptr + 12, d.getUTCSeconds());
    mem.w16(ptr + 14, d.getUTCMilliseconds());
  }

  // ===================== KERNEL32.dll =====================
  const K = 'KERNEL32.dll';
  reg(K, 'GetCurrentProcess', 0, () => 0xFFFFFFFF);
  reg(K, 'GetCurrentProcessId', 0, () => 1000);
  reg(K, 'GetCurrentThread', 0, () => 0xFFFFFFFE);
  reg(K, 'GetCurrentThreadId', 0, () => 1004);
  reg(K, 'GetLastError', 0, () => env.lastError);
  reg(K, 'SetLastError', 1, () => { env.lastError = mem.arg(0); return 0; });
  reg(K, 'IsDebuggerPresent', 0, () => 0);
  reg(K, 'DisableThreadLibraryCalls', 1, () => 1);
  reg(K, 'IsProcessorFeaturePresent', 1, () => {
    const feat = mem.arg(0);
    // 0 = PF_FLOATING_POINT_PRECISION_ERRATA (0 = no FDIV bug!), 3=MMX, 6=SSE, 10=SSE2, 12=NX
    if (feat === 0) return 0;
    if (feat === 3 || feat === 6 || feat === 10 || feat === 12) return 1;
    return 0;
  });
  reg(K, 'GetVersion', 0, () => 0x0A280105); // WinXP SP2 (5.1 build 2600)
  reg(K, 'GetVersionExA', 1, () => {
    const p = mem.arg(0);
    mem.w32(p + 4, 5); mem.w32(p + 8, 1); mem.w32(p + 12, 2600); mem.w32(p + 16, 2);
    mem.writeCString(p + 20, 'Service Pack 3', 128);
    return 1;
  });
  reg(K, 'GetVersionExW', 1, () => {
    const p = mem.arg(0);
    mem.w32(p + 4, 5); mem.w32(p + 8, 1); mem.w32(p + 12, 2600); mem.w32(p + 16, 2);
    mem.writeWString(p + 20, 'Service Pack 3', 128);
    return 1;
  });
  reg(K, 'GetSystemInfo', 1, () => {
    const p = mem.arg(0);
    mem.u8.fill(0, p, p + 36);
    mem.w32(p + 4, 4096);        // dwPageSize
    mem.w32(p + 8, 0x00010000);  // lpMinimumApplicationAddress
    mem.w32(p + 12, 0x7FFEFFFF); // lpMaximumApplicationAddress
    mem.w32(p + 16, 1);          // dwActiveProcessorMask
    mem.w32(p + 20, 1);          // dwNumberOfProcessors (keep single-threaded friendly!)
    mem.w32(p + 24, 586);        // dwProcessorType
    mem.w32(p + 28, 65536);      // dwAllocationGranularity
    mem.w16(p + 32, 6);          // wProcessorLevel
    return 0;
  });
  reg(K, 'GlobalMemoryStatus', 1, () => {
    const p = mem.arg(0);
    const avail = Math.max(16 * 1024 * 1024, (mem.virtPtr - mem.heapPtr) >>> 0);
    const load = Math.min(99, Math.max(1, Math.round((1 - avail / MEM_SIZE) * 100)));
    mem.w32(p + 0, 32);
    mem.w32(p + 4, load);
    mem.w32(p + 8, MEM_SIZE);
    mem.w32(p + 12, avail);
    mem.w32(p + 16, MEM_SIZE);
    mem.w32(p + 20, avail);
    mem.w32(p + 24, MEM_SIZE);
    mem.w32(p + 28, avail);
    return 0;
  });
  reg(K, 'GlobalMemoryStatusEx', 1, () => {
    const p = mem.arg(0);
    const avail = BigInt(Math.max(16 * 1024 * 1024, (mem.virtPtr - mem.heapPtr) >>> 0));
    const total = BigInt(MEM_SIZE);
    const load = Math.min(99, Math.max(1, Math.round((1 - Number(avail) / MEM_SIZE) * 100)));
    mem.w32(p + 0, 64);
    mem.w32(p + 4, load);
    mem.w64(p + 8, total);
    mem.w64(p + 16, avail);
    mem.w64(p + 24, total);
    mem.w64(p + 32, avail);
    mem.w64(p + 40, total);
    mem.w64(p + 48, avail);
    mem.w64(p + 56, 0n);
    return 1;
  });

  // Memory & Heap
  reg(K, 'GetProcessHeap', 0, () => 0x00010001);
  reg(K, 'HeapCreate', 3, () => newHandle({ type: 'heap' }));
  reg(K, 'HeapDestroy', 1, () => 1);
  reg(K, 'HeapAlloc', 3, () => {
    const flags = mem.arg(1), size = mem.arg(2);
    return mem.heapAlloc(size, (flags & 8) !== 0);
  });
  reg(K, 'HeapReAlloc', 4, () => {
    const flags = mem.arg(1), ptr = mem.arg(2), size = mem.arg(3);
    return mem.heapReAlloc(ptr, size, (flags & 8) !== 0);
  });
  reg(K, 'HeapFree', 3, () => { mem.heapFree(mem.arg(2)); return 1; });
  reg(K, 'HeapSize', 3, () => mem.heapSize(mem.arg(2)));
  reg(K, 'VirtualAlloc', 4, () => mem.virtualAlloc(mem.arg(0), mem.arg(1), mem.arg(2)));
  reg(K, 'VirtualFree', 3, () => { mem.virtualFree(mem.arg(0), mem.arg(1), mem.arg(2)); return 1; });
  reg(K, 'GlobalAlloc', 2, () => mem.heapAlloc(mem.arg(1), (mem.arg(0) & 0x40) !== 0));
  reg(K, 'GlobalLock', 1, () => mem.arg(0));
  reg(K, 'GlobalUnlock', 1, () => 1);
  reg(K, 'GlobalFree', 1, () => { mem.heapFree(mem.arg(0)); return 0; });
  reg(K, 'LocalAlloc', 2, () => mem.heapAlloc(mem.arg(1), (mem.arg(0) & 0x40) !== 0));
  reg(K, 'LocalFree', 1, () => { mem.heapFree(mem.arg(0)); return 0; });
  reg(K, 'IsBadReadPtr', 2, () => { const p = mem.arg(0); return (p < 0x1000 || p >= mem.u8.length) ? 1 : 0; });
  reg(K, 'IsBadWritePtr', 2, () => { const p = mem.arg(0); return (p < 0x1000 || p >= mem.u8.length) ? 1 : 0; });
  reg(K, 'IsBadCodePtr', 1, () => { const p = mem.arg(0); return (p < 0x1000 || p >= mem.u8.length) ? 1 : 0; });

  // TLS (mirrored into TEB.TlsSlots[0..63] at TEB_ADDR + 0xE10 for zero-crossing in-WASM TlsGetValue)
  reg(K, 'TlsAlloc', 0, () => {
    for (let i = 0; i < env.tlsUsed.length; i++) {
      if (!env.tlsUsed[i]) {
        env.tlsUsed[i] = 1;
        env.tls[i] = 0;
        if (i < 64) mem.w32(TEB_ADDR + 0xE10 + i * 4, 0);
        return i;
      }
    }
    return 0xFFFFFFFF;
  });
  reg(K, 'TlsFree', 1, () => {
    const i = mem.arg(0);
    if (i < env.tlsUsed.length) {
      env.tlsUsed[i] = 0;
      if (i < 64) mem.w32(TEB_ADDR + 0xE10 + i * 4, 0);
    }
    return 1;
  });
  reg(K, 'TlsGetValue', 1, () => { const i = mem.arg(0); return i < env.tls.length ? env.tls[i] : 0; });
  reg(K, 'TlsSetValue', 2, () => {
    const i = mem.arg(0), v = mem.arg(1);
    if (i < env.tls.length) {
      env.tls[i] = v;
      if (i < 64) mem.w32(TEB_ADDR + 0xE10 + i * 4, v);
    }
    return 1;
  });

  // Critical Sections & Interlocked
  reg(K, 'InitializeCriticalSection', 1, () => 0);
  reg(K, 'InitializeCriticalSectionAndSpinCount', 2, () => 1);
  reg(K, 'DeleteCriticalSection', 1, () => 0);
  reg(K, 'EnterCriticalSection', 1, () => 0);
  reg(K, 'LeaveCriticalSection', 1, () => 0);
  reg(K, 'InterlockedIncrement', 1, () => {
    const p = mem.arg(0); const v = (mem.ri32(p) + 1) | 0; mem.w32(p, v); return v;
  });
  reg(K, 'InterlockedDecrement', 1, () => {
    const p = mem.arg(0); const v = (mem.ri32(p) - 1) | 0; mem.w32(p, v); return v;
  });
  reg(K, 'InterlockedExchange', 2, () => {
    const p = mem.arg(0), nv = mem.arg(1), old = mem.r32(p); mem.w32(p, nv); return old;
  });
  reg(K, 'InterlockedCompareExchange', 3, () => {
    const p = mem.arg(0), exch = mem.arg(1), comp = mem.arg(2), old = mem.r32(p);
    if (old === comp) mem.w32(p, exch);
    return old;
  });

  // Sync / Events / Mutex / Threads
  reg(K, 'CreateEventA', 4, () => newHandle({ type: 'event', manual: !!mem.arg(1), signaled: !!mem.arg(2) }));
  reg(K, 'CreateEventW', 4, () => newHandle({ type: 'event', manual: !!mem.arg(1), signaled: !!mem.arg(2) }));
  reg(K, 'SetEvent', 1, () => { const o = env.handles.get(mem.arg(0)); if (o) o.signaled = true; return 1; });
  reg(K, 'ResetEvent', 1, () => { const o = env.handles.get(mem.arg(0)); if (o) o.signaled = false; return 1; });
  reg(K, 'CreateMutexA', 3, () => newHandle({ type: 'mutex' }));
  reg(K, 'CreateMutexW', 3, () => newHandle({ type: 'mutex' }));
  reg(K, 'WaitForSingleObject', 2, () => 0); // WAIT_OBJECT_0
  reg(K, 'WaitForSingleObjectEx', 3, () => 0);
  reg(K, 'Sleep', 1, () => { if (mem.arg(0) >= 10) env.shouldYield = true; return 0; });
  reg(K, 'SleepEx', 2, () => { if (mem.arg(0) >= 10) env.shouldYield = true; return 0; });
  reg(K, 'CreateThread', 6, () => {
    const startAddr = mem.arg(2), param = mem.arg(3), flags = mem.arg(4), tidPtr = mem.arg(5);
    const h = newHandle({ type: 'thread', startAddr, param, flags, exitCode: 0 });
    if (tidPtr) mem.w32(tidPtr, h);
    if (env.traceApi) log(`[Win32] CreateThread start=0x${startAddr.toString(16)} (${runtime.symbols.resolve(startAddr)}) param=0x${param.toString(16)}`);
    return h;
  });
  reg(K, 'ResumeThread', 1, () => 1);
  reg(K, 'SuspendThread', 1, () => 0);
  reg(K, 'TerminateThread', 2, () => 1);
  reg(K, 'GetExitCodeThread', 2, () => { const p = mem.arg(1); if (p) mem.w32(p, 0); return 1; });
  reg(K, 'GetThreadPriority', 1, () => 0);
  reg(K, 'SetThreadPriority', 2, () => 1);
  reg(K, 'GetPriorityClass', 1, () => 0x20);
  reg(K, 'SetPriorityClass', 2, () => 1);
  reg(K, 'SetThreadAffinityMask', 2, () => 1);

  // Time (unified monotonic clock matching QPC and DirectInput dwTimeStamp!)
  reg(K, 'GetTickCount', 0, () => runtime.nowMs());
  reg(K, 'QueryPerformanceFrequency', 1, () => { mem.w64(mem.arg(0), 1000000n); return 1; });
  reg(K, 'QueryPerformanceCounter', 1, () => {
    const now = (typeof performance !== 'undefined' ? performance.now() : Date.now());
    const us = BigInt(Math.floor((now - env.perfBase) * 1000));
    mem.w64(mem.arg(0), us > 0n ? us : 1n);
    return 1;
  });
  reg(K, 'GetSystemTimeAsFileTime', 1, () => { mem.w64(mem.arg(0), nowFileTime()); return 0; });
  reg(K, 'GetSystemTime', 1, () => { writeSystemTime(mem.arg(0), new Date()); return 0; });
  reg(K, 'GetLocalTime', 1, () => { writeSystemTime(mem.arg(0), new Date()); return 0; });
  reg(K, 'SystemTimeToFileTime', 2, () => { mem.w64(mem.arg(1), nowFileTime()); return 1; });
  reg(K, 'FileTimeToLocalFileTime', 2, () => { mem.w64(mem.arg(1), mem.r64(mem.arg(0))); return 1; });
  reg(K, 'FileTimeToSystemTime', 2, () => { writeSystemTime(mem.arg(1), new Date()); return 1; });
  reg(K, 'CompareFileTime', 2, () => {
    const a = mem.r64(mem.arg(0)), b = mem.r64(mem.arg(1));
    return a < b ? -1 : (a > b ? 1 : 0);
  });
  reg(K, 'GetTimeZoneInformation', 1, () => { mem.u8.fill(0, mem.arg(0), mem.arg(0) + 172); return 0; });

  // Startup, Process, Modules, Command Line, Env
  reg(K, 'GetStartupInfoA', 1, () => {
    const p = mem.arg(0);
    mem.u8.fill(0, p, p + 68);
    mem.w32(p, 68);
    return 0;
  });
  reg(K, 'GetCommandLineA', 0, () => env.cmdLineA);
  reg(K, 'GetCommandLineW', 0, () => env.cmdLineW);
  reg(K, 'GetEnvironmentStrings', 0, () => env.envBlockA);
  reg(K, 'GetEnvironmentStringsW', 0, () => env.envBlockW);
  reg(K, 'FreeEnvironmentStringsA', 1, () => 1);
  reg(K, 'FreeEnvironmentStringsW', 1, () => 1);
  reg(K, 'SetEnvironmentVariableA', 2, () => 1);
  reg(K, 'GetStdHandle', 1, () => {
    const n = mem.argI32(0);
    if (n === -10) return 0x10;
    if (n === -11) return 0x11;
    if (n === -12) return 0x12;
    return 0xFFFFFFFF;
  });
  reg(K, 'SetStdHandle', 2, () => 1);
  reg(K, 'GetFileType', 1, () => 2); // FILE_TYPE_CHAR
  reg(K, 'SetHandleCount', 1, () => mem.arg(0));
  reg(K, 'GetConsoleCP', 0, () => 1252);
  reg(K, 'GetConsoleOutputCP', 0, () => 1252);
  reg(K, 'GetConsoleMode', 2, () => { mem.w32(mem.arg(1), 0); return 1; });
  reg(K, 'AllocConsole', 0, () => 1);
  reg(K, 'FreeConsole', 0, () => 1);
  reg(K, 'WriteConsoleA', 5, () => {
    const s = mem.readCString(mem.arg(1), mem.arg(2));
    if (s.trim()) log(`[Console] ${s.trim()}`);
    if (mem.arg(3)) mem.w32(mem.arg(3), mem.arg(2));
    return 1;
  });
  reg(K, 'WriteConsoleW', 5, () => {
    const s = mem.readWStringLen(mem.arg(1), mem.arg(2));
    if (s.trim()) log(`[Console] ${s.trim()}`);
    if (mem.arg(3)) mem.w32(mem.arg(3), mem.arg(2));
    return 1;
  });
  reg(K, 'ReadConsoleW', 5, () => 0);
  reg(K, 'OutputDebugStringA', 1, () => {
    const s = mem.readCString(mem.arg(0));
    log(`[Debug] ${s.trim()}`);
    return 0;
  });
  reg(K, 'ExitProcess', 1, () => {
    env.exited = true;
    env.exitCode = mem.arg(0);
    log(`[Win32] ExitProcess(${env.exitCode})`);
    mem.eip = 0x019FFFF0; // HOST_RETURN_ADDR
    return '__NO_RET__';
  });
  reg(K, 'TerminateProcess', 2, () => {
    env.exited = true;
    env.exitCode = mem.arg(1);
    mem.eip = 0x019FFFF0;
    return '__NO_RET__';
  });
  reg(K, 'SetUnhandledExceptionFilter', 1, () => 0);
  reg(K, 'UnhandledExceptionFilter', 1, () => 1);

  // Full Win32 x86 SEH (Structured Exception Handling) for MSVC C++ try/catch (___CxxFrameHandler3)!
  const sehState = { active: false, rec: 0xFFFFFFFF, exRecPtr: 0, ctxPtr: 0, dispCtxPtr: 0, savedEsp: 0, savedEip: 0 };

  function buildContextStruct(ptr) {
    mem.u8.fill(0, ptr, ptr + 716);
    mem.w32(ptr + 0x00, 0x00010007); // CONTEXT_FULL
    mem.w32(ptr + 0x9C, mem.edi);
    mem.w32(ptr + 0xA0, mem.esi);
    mem.w32(ptr + 0xA4, mem.ebx);
    mem.w32(ptr + 0xA8, mem.edx);
    mem.w32(ptr + 0xAC, mem.ecx);
    mem.w32(ptr + 0xB0, mem.eax);
    mem.w32(ptr + 0xB4, mem.ebp);
    mem.w32(ptr + 0xB8, mem.eip);
    mem.w32(ptr + 0xC0, mem.eflags);
    mem.w32(ptr + 0xC4, mem.esp);
  }

  function invokeNextSehHandler() {
    while (sehState.rec !== 0xFFFFFFFF && sehState.rec >= 0x1000 && sehState.rec < MEM_SIZE) {
      const rec = sehState.rec;
      const nextRec = mem.r32(rec);
      const handler = mem.r32(rec + 4);
      sehState.rec = nextRec;
      if (handler >= 0x1000 && handler < MEM_SIZE) {
        // Call handler(ExceptionRecord, EstablisherFrame, ContextRecord, DispatcherContext) (cdecl)
        // Return address is sehReturnThunk: if handler returns ExceptionContinueSearch(1), we loop to next frame;
        // if handler unwinds via RtlUnwind and jumps directly to a C++ catch block, execution continues seamlessly!
        mem.push32(sehState.dispCtxPtr);
        mem.push32(sehState.ctxPtr);
        mem.push32(rec);
        mem.push32(sehState.exRecPtr);
        mem.push32(sehReturnThunk);
        mem.eip = handler;
        return '__NO_RET__';
      }
    }
    // No handler caught it — restore caller
    sehState.active = false;
    mem.esp = sehState.savedEsp;
    mem.eip = sehState.savedEip;
    mem.eax = 0;
    return '__NO_RET__';
  }

  const sehReturnThunk = thunks.registerAnon('SEH_HANDLER_RETURN', () => {
    const disposition = mem.eax;
    mem.esp = (mem.esp + 16) >>> 0; // clean 4 cdecl args
    if (disposition === 0) { // ExceptionContinueExecution
      const p = sehState.ctxPtr;
      mem.edi = mem.r32(p + 0x9C); mem.esi = mem.r32(p + 0xA0); mem.ebx = mem.r32(p + 0xA4);
      mem.edx = mem.r32(p + 0xA8); mem.ecx = mem.r32(p + 0xAC); mem.eax = mem.r32(p + 0xB0);
      mem.ebp = mem.r32(p + 0xB4); mem.eip = mem.r32(p + 0xB8); mem.eflags = mem.r32(p + 0xC0);
      mem.esp = mem.r32(p + 0xC4);
      sehState.active = false;
      return;
    }
    invokeNextSehHandler();
  });

  reg(K, 'RaiseException', 4, () => {
    const code = mem.arg(0), flags = mem.arg(1), nArgs = Math.min(mem.arg(2), 15), pArgs = mem.arg(3);
    const retAddr = mem.r32(mem.esp);
    const exRecPtr = mem.heapAlloc(80, true);
    mem.w32(exRecPtr + 0, code);
    mem.w32(exRecPtr + 4, flags);
    mem.w32(exRecPtr + 8, 0);
    mem.w32(exRecPtr + 12, retAddr);
    mem.w32(exRecPtr + 16, nArgs);
    if (pArgs && nArgs > 0) {
      for (let i = 0; i < nArgs; i++) mem.w32(exRecPtr + 20 + i * 4, mem.r32(pArgs + i * 4));
    }
    const ctxPtr = mem.heapAlloc(720, true);
    buildContextStruct(ctxPtr);
    mem.w32(ctxPtr + 0xB8, retAddr);
    mem.w32(ctxPtr + 0xC4, (mem.esp + 20) >>> 0);
    const dispCtxPtr = mem.heapAlloc(16, true);

    sehState.active = true;
    sehState.rec = mem.r32(0x00010000); // TEB fs:[0]
    sehState.exRecPtr = exRecPtr;
    sehState.ctxPtr = ctxPtr;
    sehState.dispCtxPtr = dispCtxPtr;
    sehState.savedEsp = (mem.esp + 20) >>> 0;
    sehState.savedEip = retAddr;
    if (env.traceApi) log(`[SEH] RaiseException(0x${code.toString(16)}) from ${runtime.symbols.resolve(retAddr)}, head=0x${sehState.rec.toString(16)}`);
    return invokeNextSehHandler();
  });

  reg(K, 'RtlUnwind', 4, () => {
    const targetFrame = mem.arg(0);
    const targetIp = mem.arg(1);
    let exRecPtr = mem.arg(2);
    const retVal = mem.arg(3);
    if (!exRecPtr) {
      exRecPtr = mem.heapAlloc(80, true);
      mem.w32(exRecPtr + 0, 0xC0000027); // STATUS_UNWIND
    }
    mem.w32(exRecPtr + 4, mem.r32(exRecPtr + 4) | 2); // EH_UNWINDING
    const ctxPtr = mem.heapAlloc(720, true);
    buildContextStruct(ctxPtr);
    const dispCtxPtr = mem.heapAlloc(16, true);

    // Pop and invoke unwind handlers up to targetFrame
    let cur = mem.r32(0x00010000);
    while (cur !== 0xFFFFFFFF && cur !== targetFrame && cur >= 0x1000 && cur < MEM_SIZE) {
      const next = mem.r32(cur);
      const handler = mem.r32(cur + 4);
      mem.w32(0x00010000, next); // unlink before invoking handler
      if (handler >= 0x1000 && handler < MEM_SIZE) {
        runtime.callX86(handler, [exRecPtr, cur, ctxPtr, dispCtxPtr]);
      }
      cur = next;
    }
    if (targetIp) {
      mem.eax = retVal;
      mem.esp = (mem.esp + 20) >>> 0;
      mem.eip = targetIp;
      return '__NO_RET__';
    }
    return retVal;
  });

  // Module & DLL loading
  const resolveMod = (name) => {
    if (!name) return 0x00400000;
    const base = name.replace(/.*[/\\]/, '').toLowerCase();
    const key = base.endsWith('.dll') || base.endsWith('.exe') ? base : base + '.dll';
    if (env.loadedModules.has(key)) return env.loadedModules.get(key);
    if (runtime.dllImages && runtime.dllImages.has(key)) return runtime.dllImages.get(key).imageBase;
    if (env.traceApi) log(`[Win32] LoadLibrary/GetModuleHandle unknown: ${name}`);
    return 0;
  };
  reg(K, 'GetModuleHandleA', 1, () => {
    const p = mem.arg(0);
    return p ? resolveMod(mem.readCString(p)) : 0x00400000;
  });
  reg(K, 'GetModuleHandleW', 1, () => {
    const p = mem.arg(0);
    return p ? resolveMod(mem.readWString(p)) : 0x00400000;
  });
  reg(K, 'LoadLibraryA', 1, () => resolveMod(mem.readCString(mem.arg(0))));
  reg(K, 'LoadLibraryW', 1, () => resolveMod(mem.readWString(mem.arg(0))));
  reg(K, 'FreeLibrary', 1, () => 1);
  reg(K, 'GetProcAddress', 2, () => {
    const hMod = mem.arg(0), procPtr = mem.arg(1);
    const procName = procPtr < 0x10000 ? `ord_${procPtr}` : mem.readCString(procPtr);
    // Check native loaded DLLs (like d3dx9_30.dll)
    if (runtime.dllImages) {
      for (const img of runtime.dllImages.values()) {
        if (img.imageBase === hMod) {
          const addr = img.exportsByName.get(procName) || 0;
          if (addr) return addr;
        }
      }
    }
    const dllName = env.moduleHandleToName.get(hMod) || 'kernel32.dll';
    const existing = thunks.lookupAddr(dllName, procName);
    if (existing) return existing;
    if (env.traceApi) log(`[Win32] GetProcAddress(${dllName}, ${procName}) -> 0`);
    return 0;
  });
  reg(K, 'GetModuleFileNameA', 3, () => {
    const buf = mem.arg(1), sz = mem.arg(2);
    return mem.writeCString(buf, env.exePathA, sz);
  });
  reg(K, 'GetModuleFileNameW', 3, () => {
    const buf = mem.arg(1), sz = mem.arg(2);
    return mem.writeWString(buf, env.exePathW, sz);
  });

  // Code pages, Locale, UTF-8 / UTF-16 conversions
  reg(K, 'GetACP', 0, () => 1252);
  reg(K, 'GetOEMCP', 0, () => 437);
  reg(K, 'IsValidCodePage', 1, () => 1);
  reg(K, 'IsValidLocale', 2, () => 1);
  reg(K, 'GetUserDefaultLCID', 0, () => 0x0409);
  reg(K, 'GetSystemDefaultLangID', 0, () => 0x0409);
  reg(K, 'EnumSystemLocalesA', 2, () => 1);
  reg(K, 'GetCPInfo', 2, () => {
    const p = mem.arg(1);
    mem.u8.fill(0, p, p + 20);
    mem.w32(p, 1); // MaxCharSize = 1
    mem.w8(p + 4, 0x3F); // '?'
    return 1;
  });
  reg(K, 'GetLocaleInfoA', 4, () => {
    const buf = mem.arg(2), cch = mem.arg(3);
    const val = 'en-US';
    if (cch === 0) return val.length + 1;
    return mem.writeCString(buf, val, cch) + 1;
  });
  reg(K, 'GetLocaleInfoW', 4, () => {
    const buf = mem.arg(2), cch = mem.arg(3);
    const val = 'en-US';
    if (cch === 0) return val.length + 1;
    return mem.writeWString(buf, val, cch) + 1;
  });
  reg(K, 'MultiByteToWideChar', 6, () => {
    const src = mem.arg(2), cbMulti = mem.argI32(3), dst = mem.arg(4), cchWide = mem.argI32(5);
    let str = '';
    if (cbMulti === -1) {
      str = mem.readCString(src) + '\0';
    } else {
      for (let i = 0; i < cbMulti; i++) str += String.fromCharCode(mem.r8(src + i));
    }
    if (cchWide === 0) return str.length;
    const n = Math.min(str.length, cchWide);
    for (let i = 0; i < n; i++) mem.w16(dst + i * 2, str.charCodeAt(i));
    return n;
  });
  reg(K, 'WideCharToMultiByte', 8, () => {
    const src = mem.arg(2), cchWide = mem.argI32(3), dst = mem.arg(4), cbMulti = mem.argI32(5);
    let str = '';
    if (cchWide === -1) {
      str = mem.readWString(src) + '\0';
    } else {
      str = mem.readWStringLen(src, cchWide);
    }
    if (cbMulti === 0) return str.length;
    const n = Math.min(str.length, cbMulti);
    for (let i = 0; i < n; i++) mem.w8(dst + i, str.charCodeAt(i) & 0xFF);
    return n;
  });
  reg(K, 'GetStringTypeA', 5, () => {
    const src = mem.arg(2), cnt = mem.argI32(3), out = mem.arg(4);
    const len = cnt === -1 ? mem.readCString(src).length + 1 : cnt;
    for (let i = 0; i < len; i++) {
      const ch = mem.r8(src + i);
      let t = 0;
      if (ch >= 0x41 && ch <= 0x5A) t |= 0x0101;
      else if (ch >= 0x61 && ch <= 0x7A) t |= 0x0102;
      else if (ch >= 0x30 && ch <= 0x39) t |= 0x0004;
      else if (ch === 0x20 || ch === 0x09 || ch === 0x0A || ch === 0x0D) t |= 0x0008;
      else if (ch < 0x20 || ch === 0x7F) t |= 0x0020;
      else t |= 0x0010;
      mem.w16(out + i * 2, t);
    }
    return 1;
  });
  reg(K, 'GetStringTypeW', 4, () => {
    const src = mem.arg(1), cnt = mem.argI32(2), out = mem.arg(3);
    const len = cnt === -1 ? mem.readWString(src).length + 1 : cnt;
    for (let i = 0; i < len; i++) {
      const ch = mem.r16(src + i * 2);
      let t = 0;
      if (ch >= 0x41 && ch <= 0x5A) t |= 0x0101;
      else if (ch >= 0x61 && ch <= 0x7A) t |= 0x0102;
      else if (ch >= 0x30 && ch <= 0x39) t |= 0x0004;
      else if (ch === 0x20 || ch === 0x09 || ch === 0x0A || ch === 0x0D) t |= 0x0008;
      else if (ch < 0x20 || ch === 0x7F) t |= 0x0020;
      else t |= 0x0010;
      mem.w16(out + i * 2, t);
    }
    return 1;
  });
  reg(K, 'LCMapStringA', 6, () => {
    const flags = mem.arg(1), src = mem.arg(2), cchSrc = mem.argI32(3), dst = mem.arg(4), cchDst = mem.argI32(5);
    let s = cchSrc === -1 ? mem.readCString(src) + '\0' : mem.readCString(src, cchSrc);
    if (flags & 0x100) s = s.toLowerCase();
    if (flags & 0x200) s = s.toUpperCase();
    if (cchDst === 0) return s.length;
    const n = Math.min(s.length, cchDst);
    for (let i = 0; i < n; i++) mem.w8(dst + i, s.charCodeAt(i) & 0xFF);
    return n;
  });
  reg(K, 'LCMapStringW', 6, () => {
    const flags = mem.arg(1), src = mem.arg(2), cchSrc = mem.argI32(3), dst = mem.arg(4), cchDst = mem.argI32(5);
    let s = cchSrc === -1 ? mem.readWString(src) + '\0' : mem.readWStringLen(src, cchSrc);
    if (flags & 0x100) s = s.toLowerCase();
    if (flags & 0x200) s = s.toUpperCase();
    if (cchDst === 0) return s.length;
    const n = Math.min(s.length, cchDst);
    for (let i = 0; i < n; i++) mem.w16(dst + i * 2, s.charCodeAt(i));
    return n;
  });
  reg(K, 'CompareStringA', 6, () => {
    const flags = mem.arg(1);
    let a = mem.readCString(mem.arg(2), mem.argI32(3) === -1 ? 4096 : mem.arg(3));
    let b = mem.readCString(mem.arg(4), mem.argI32(5) === -1 ? 4096 : mem.arg(5));
    if (flags & 1) { a = a.toLowerCase(); b = b.toLowerCase(); }
    return a < b ? 1 : (a > b ? 3 : 2);
  });
  reg(K, 'CompareStringW', 6, () => {
    const flags = mem.arg(1);
    let a = mem.argI32(3) === -1 ? mem.readWString(mem.arg(2)) : mem.readWStringLen(mem.arg(2), mem.arg(3));
    let b = mem.argI32(5) === -1 ? mem.readWString(mem.arg(4)) : mem.readWStringLen(mem.arg(4), mem.arg(5));
    if (flags & 1) { a = a.toLowerCase(); b = b.toLowerCase(); }
    return a < b ? 1 : (a > b ? 3 : 2);
  });
  reg(K, 'lstrcmpW', 2, () => {
    const a = mem.readWString(mem.arg(0)), b = mem.readWString(mem.arg(1));
    return a < b ? -1 : (a > b ? 1 : 0);
  });

  // Filesystem
  reg(K, 'GetCurrentDirectoryW', 2, () => {
    const n = mem.arg(0), buf = mem.arg(1);
    if (n === 0) return vfs.cwd.length + 1;
    return mem.writeWString(buf, vfs.cwd, n);
  });
  reg(K, 'CreateFileA', 7, () => {
    const path = mem.readCString(mem.arg(0));
    const h = vfs.openFile(path, mem.arg(1), mem.arg(4));
    if (env.traceApi) log(`[VFS] CreateFileA("${path}", disp=${mem.arg(4)}) -> ${h}`);
    if (h === -1) { env.lastError = 2; return 0xFFFFFFFF; }
    return h;
  });
  reg(K, 'CreateFileW', 7, () => {
    const path = mem.readWString(mem.arg(0));
    const h = vfs.openFile(path, mem.arg(1), mem.arg(4));
    if (env.traceApi) log(`[VFS] CreateFileW("${path}", disp=${mem.arg(4)}) -> ${h}`);
    if (h === -1) { env.lastError = 2; return 0xFFFFFFFF; }
    return h;
  });
  reg(K, 'ReadFile', 5, () => {
    const h = mem.arg(0), buf = mem.arg(1), len = mem.arg(2), outN = mem.arg(3);
    const n = vfs.readFile(h, mem.u8, buf, len);
    if (n < 0) return 0;
    if (outN) mem.w32(outN, n);
    return 1;
  });
  reg(K, 'ReadFileEx', 5, () => {
    const h = mem.arg(0), buf = mem.arg(1), len = mem.arg(2);
    const n = vfs.readFile(h, mem.u8, buf, len);
    return n >= 0 ? 1 : 0;
  });
  reg(K, 'WriteFile', 5, () => {
    const h = mem.arg(0), buf = mem.arg(1), len = mem.arg(2), outN = mem.arg(3);
    if (h === 0x11 || h === 0x12) {
      if (outN) mem.w32(outN, len);
      return 1;
    }
    const n = vfs.writeFile(h, mem.u8, buf, len);
    if (n < 0) return 0;
    if (outN) mem.w32(outN, n);
    return 1;
  });
  reg(K, 'WriteFileEx', 5, () => {
    const h = mem.arg(0), buf = mem.arg(1), len = mem.arg(2);
    if (h === 0x11 || h === 0x12) return 1;
    const n = vfs.writeFile(h, mem.u8, buf, len);
    return n >= 0 ? 1 : 0;
  });
  reg(K, 'SetFilePointer', 4, () => {
    const h = mem.arg(0), dist = mem.argI32(1), highPtr = mem.arg(2), method = mem.arg(3);
    const pos = vfs.seekFile(h, dist, method);
    if (highPtr) mem.w32(highPtr, 0);
    return pos < 0 ? 0xFFFFFFFF : pos;
  });
  reg(K, 'SetEndOfFile', 1, () => vfs.setEndOfFile(mem.arg(0)) ? 1 : 0);
  reg(K, 'FlushFileBuffers', 1, () => 1);
  reg(K, 'CancelIo', 1, () => 1);
  reg(K, 'GetFileSize', 2, () => {
    const sz = vfs.getFileSize(mem.arg(0));
    const highPtr = mem.arg(1);
    if (highPtr) mem.w32(highPtr, 0);
    return sz < 0 ? 0xFFFFFFFF : sz;
  });
  reg(K, 'GetFileTime', 4, () => {
    const ft = fileTimeFromMs(vfs.getFileMtime(mem.arg(0)));
    if (mem.arg(1)) mem.w64(mem.arg(1), ft);
    if (mem.arg(2)) mem.w64(mem.arg(2), ft);
    if (mem.arg(3)) mem.w64(mem.arg(3), ft);
    return 1;
  });
  reg(K, 'SetFileTime', 4, () => {
    const h = mem.arg(0), pWrite = mem.arg(3);
    if (pWrite) {
      const ft = mem.r64(pWrite);
      if (ft > 116444736000000000n) {
        vfs.setFileMtime(h, Number((ft - 116444736000000000n) / 10000n));
      }
    }
    return 1;
  });
  reg(K, 'CloseHandle', 1, () => {
    const h = mem.arg(0);
    if (vfs.closeHandle(h)) return 1;
    env.handles.delete(h);
    return 1;
  });
  reg(K, 'GetFileAttributesW', 1, () => {
    const p = mem.readWString(mem.arg(0));
    const a = vfs.getAttributes(p);
    if (a === 0xFFFFFFFF) env.lastError = 2;
    return a;
  });
  reg(K, 'GetFileAttributesA', 1, () => {
    const p = mem.readCString(mem.arg(0));
    const a = vfs.getAttributes(p);
    if (a === 0xFFFFFFFF) env.lastError = 2;
    return a;
  });
  reg(K, 'SetFileAttributesA', 2, () => 1);
  reg(K, 'SetFileAttributesW', 2, () => 1);
  reg(K, 'CreateDirectoryW', 2, () => { vfs.createDir(mem.readWString(mem.arg(0))); return 1; });
  reg(K, 'RemoveDirectoryW', 1, () => {
    vfs.removeDir(mem.readWString(mem.arg(0)));
    return 1;
  });
  reg(K, 'DeleteFileA', 1, () => vfs.deleteFile(mem.readCString(mem.arg(0))) ? 1 : 0);
  reg(K, 'DeleteFileW', 1, () => vfs.deleteFile(mem.readWString(mem.arg(0))) ? 1 : 0);
  reg(K, 'MoveFileW', 2, () => {
    const src = mem.readWString(mem.arg(0)), dst = mem.readWString(mem.arg(1));
    const ok = vfs.moveFile(src, dst, true);
    if (!ok) env.lastError = 2;
    return ok ? 1 : 0;
  });
  reg(K, 'MoveFileExW', 3, () => {
    const src = mem.readWString(mem.arg(0)), dst = mem.readWString(mem.arg(1)), flags = mem.arg(2);
    const replace = (flags & 1) !== 0; // MOVEFILE_REPLACE_EXISTING
    const ok = vfs.moveFile(src, dst, replace);
    if (!ok) env.lastError = 2;
    return ok ? 1 : 0;
  });
  reg(K, 'CopyFileW', 3, () => {
    const src = mem.readWString(mem.arg(0)), dst = mem.readWString(mem.arg(1)), failIfExists = mem.arg(2) !== 0;
    const ok = vfs.copyFile(src, dst, failIfExists);
    if (!ok) env.lastError = 2;
    return ok ? 1 : 0;
  });
  reg(K, 'FindFirstFileW', 2, () => {
    const pat = mem.readWString(mem.arg(0));
    const outPtr = mem.arg(1);
    const res = vfs.findFirst(pat);
    if (env.traceApi) log(`[VFS] FindFirstFileW("${pat}") -> ${res.handle} (${res.entry?.name || 'none'})`);
    if (res.handle === -1) { env.lastError = 2; return 0xFFFFFFFF; }
    writeFindDataW(outPtr, res.entry);
    return res.handle;
  });
  reg(K, 'FindNextFileW', 2, () => {
    const entry = vfs.findNext(mem.arg(0));
    if (!entry) { env.lastError = 18; return 0; }
    writeFindDataW(mem.arg(1), entry);
    return 1;
  });
  reg(K, 'FindClose', 1, () => { vfs.closeHandle(mem.arg(0)); return 1; });
  reg(K, 'CreateFileMappingW', 6, () => {
    const hFile = mem.arg(0), size = mem.arg(4);
    const data = hFile !== 0xFFFFFFFF ? vfs.getFileData(hFile) : null;
    return newHandle({ type: 'mapping', hFile, data, size: data ? data.length : size });
  });
  reg(K, 'CreateFileMappingA', 6, () => {
    const hFile = mem.arg(0), size = mem.arg(4);
    const data = hFile !== 0xFFFFFFFF ? vfs.getFileData(hFile) : null;
    return newHandle({ type: 'mapping', hFile, data, size: data ? data.length : size });
  });
  reg(K, 'OpenFileMappingA', 3, () => 0);
  reg(K, 'MapViewOfFile', 5, () => {
    const m = env.handles.get(mem.arg(0));
    if (!m) return 0;
    const off = mem.arg(3), reqBytes = mem.arg(4);
    const len = reqBytes || (m.data ? Math.max(0, m.data.length - off) : (m.size || 65536));
    const ptr = mem.virtualAlloc(0, len);
    if (m.data && off < m.data.length) {
      const n = Math.min(len, m.data.length - off);
      mem.u8.set(m.data.subarray(off, off + n), ptr);
    }
    return ptr;
  });
  reg(K, 'UnmapViewOfFile', 1, () => { mem.virtualFree(mem.arg(0)); return 1; });
  reg(K, 'GetShortPathNameW', 3, () => {
    const src = mem.readWString(mem.arg(0));
    return mem.writeWString(mem.arg(1), src, mem.arg(2));
  });
  reg(K, 'GetTempFileNameW', 4, () => {
    const rawDir = mem.readWString(mem.arg(0)).replace(/[\\\/]+$/, '');
    const pfx = mem.readWString(mem.arg(1)).slice(0, 3);
    const uUnique = mem.arg(2) & 0xFFFF;
    const outPtr = mem.arg(3);
    env.tempFileSeq = ((env.tempFileSeq || 0) + 1) & 0xFFFF;
    if (env.tempFileSeq === 0) env.tempFileSeq = 1;
    const num = uUnique !== 0 ? uUnique : env.tempFileSeq;
    const tmpPath = `${rawDir}\\${pfx}${num.toString(16).toUpperCase().padStart(4, '0')}.tmp`;
    if (uUnique === 0) {
      vfs.writeMemFile(tmpPath, new Uint8Array(0));
    }
    mem.writeWString(outPtr, tmpPath, 260);
    return num;
  });
  reg(K, 'GetDriveTypeW', 1, () => 3); // DRIVE_FIXED
  reg(K, 'GetVolumeInformationW', 8, () => {
    if (mem.arg(1)) mem.writeWString(mem.arg(1), 'TMNF', mem.arg(2));
    if (mem.arg(3)) mem.w32(mem.arg(3), 0x12345678);
    if (mem.arg(4)) mem.w32(mem.arg(4), 255);
    if (mem.arg(5)) mem.w32(mem.arg(5), 0);
    if (mem.arg(6)) mem.writeWString(mem.arg(6), 'NTFS', mem.arg(7));
    return 1;
  });
  reg(K, 'GetDiskFreeSpaceExW', 4, () => {
    const free = 10n * 1024n * 1024n * 1024n;
    if (mem.arg(1)) mem.w64(mem.arg(1), free);
    if (mem.arg(2)) mem.w64(mem.arg(2), free * 2n);
    if (mem.arg(3)) mem.w64(mem.arg(3), free);
    return 1;
  });
  reg(K, 'FindFirstVolumeW', 2, () => 0xFFFFFFFF);
  reg(K, 'FindNextVolumeW', 3, () => 0);
  reg(K, 'FindVolumeClose', 1, () => 1);
  reg(K, 'GetPrivateProfileStringA', 6, () => {
    const sec = mem.readCString(mem.arg(0));
    const key = mem.readCString(mem.arg(1));
    const def = mem.readCString(mem.arg(2));
    const out = mem.arg(3), sz = mem.arg(4);
    const file = mem.readCString(mem.arg(5));
    let val = def;
    // Actually parse Nadeo.ini if present!
    const h = vfs.openFile(file, 0x80000000, 3);
    if (h !== -1) {
      const data = vfs.getFileData(h);
      vfs.closeHandle(h);
      if (data) {
        const text = new TextDecoder('latin1').decode(data);
        let inSec = false;
        for (const rawLine of text.split(/\r?\n/)) {
          const line = rawLine.trim();
          if (!line || line.startsWith(';')) continue;
          if (line.startsWith('[') && line.endsWith(']')) {
            inSec = line.slice(1, -1).toLowerCase() === sec.toLowerCase();
          } else if (inSec) {
            const eq = line.indexOf('=');
            if (eq !== -1 && line.slice(0, eq).trim().toLowerCase() === key.toLowerCase()) {
              val = line.slice(eq + 1).trim();
              break;
            }
          }
        }
      }
    }
    return mem.writeCString(out, val, sz);
  });
  reg(K, 'CreateToolhelp32Snapshot', 2, () => 0xFFFFFFFF);
  reg(K, 'Process32First', 2, () => 0);
  reg(K, 'Process32Next', 2, () => 0);
  reg(K, 'FindResourceA', 3, () => 0);
  reg(K, 'LoadResource', 2, () => 0);
  reg(K, 'LockResource', 1, () => 0);
  reg(K, 'SizeofResource', 2, () => 0);

  // ===================== USER32.dll =====================
  const U = 'USER32.dll';
  reg(U, 'GetSystemMetrics', 1, () => {
    const idx = mem.arg(0);
    if (idx === 0) return runtime.width || 800;  // SM_CXSCREEN
    if (idx === 1) return runtime.height || 600; // SM_CYSCREEN
    return 0;
  });
  reg(U, 'RegisterClassExW', 1, () => {
    const p = mem.arg(0);
    const wndProc = mem.r32(p + 8);
    const namePtr = mem.r32(p + 40);
    const name = namePtr > 0xFFFF ? mem.readWString(namePtr) : `#${namePtr}`;
    env.wndClasses.set(name.toLowerCase(), { wndProc, name });
    log(`[USER32] RegisterClassExW("${name}", wndProc=0x${wndProc.toString(16)})`);
    return 0xC001 + env.wndClasses.size;
  });
  reg(U, 'UnregisterClassW', 2, () => 1);
  reg(U, 'CreateWindowExW', 12, () => {
    const clsPtr = mem.arg(1), titlePtr = mem.arg(2);
    const w = mem.argI32(6) > 0 ? mem.argI32(6) : (runtime.width || 800);
    const h = mem.argI32(7) > 0 ? mem.argI32(7) : (runtime.height || 600);
    const clsName = clsPtr > 0xFFFF ? mem.readWString(clsPtr) : `#${clsPtr}`;
    const title = titlePtr ? mem.readWString(titlePtr) : '';
    const cls = env.wndClasses.get(clsName.toLowerCase());
    const hwnd = 0x00100001 + env.windows.size;
    const win = { hwnd, clsName, title, w, h, wndProc: cls ? cls.wndProc : 0, userData: 0, style: mem.arg(3) };
    env.windows.set(hwnd, win);
    if (!env.mainHwnd) { env.mainHwnd = hwnd; env.mainWndProc = win.wndProc; }
    log(`[USER32] CreateWindowExW("${clsName}", "${title}", ${w}x${h}) -> hwnd=0x${hwnd.toString(16)}`);
    return hwnd;
  });
  reg(U, 'ShowWindow', 2, () => 1);
  reg(U, 'UpdateWindow', 1, () => 1);
  reg(U, 'SetWindowPos', 7, () => 1);
  reg(U, 'SetWindowTextW', 2, () => 1);
  reg(U, 'GetWindowRect', 2, () => {
    const r = mem.arg(1);
    mem.w32(r, 0); mem.w32(r + 4, 0);
    mem.w32(r + 8, runtime.width || 800); mem.w32(r + 12, runtime.height || 600);
    return 1;
  });
  reg(U, 'GetClientRect', 2, () => {
    const r = mem.arg(1);
    mem.w32(r, 0); mem.w32(r + 4, 0);
    mem.w32(r + 8, runtime.width || 800); mem.w32(r + 12, runtime.height || 600);
    return 1;
  });
  reg(U, 'ClientToScreen', 2, () => 1);
  reg(U, 'GetDesktopWindow', 0, () => 0x00010010);
  reg(U, 'GetFocus', 0, () => env.mainHwnd || 0x00100001);
  reg(U, 'SetFocus', 1, () => env.mainHwnd || 0x00100001);
  reg(U, 'SetForegroundWindow', 1, () => 1);
  reg(U, 'BringWindowToTop', 1, () => 1);
  reg(U, 'IsIconic', 1, () => 0);
  reg(U, 'GetDC', 1, () => 0x00200001);
  reg(U, 'ReleaseDC', 2, () => 1);
  env.cursorDisplayCount = 0;
  reg(U, 'ShowCursor', 1, () => {
    const show = mem.arg(0);
    env.cursorDisplayCount += show ? 1 : -1;
    return env.cursorDisplayCount | 0;
  });
  reg(U, 'SetCursorPos', 2, () => { env.cursorX = mem.argI32(0); env.cursorY = mem.argI32(1); return 1; });
  reg(U, 'GetCursor', 0, () => 0x00300001);
  reg(U, 'LoadCursorW', 2, () => 0x00300001);
  reg(U, 'LoadIconW', 2, () => 0x00300002);
  reg(U, 'LoadImageW', 6, () => 0x00300003);
  reg(U, 'LoadAcceleratorsW', 2, () => 0);
  reg(U, 'GetIconInfo', 2, () => 0);
  reg(U, 'SetTimer', 4, () => 1);
  reg(U, 'KillTimer', 2, () => 1);
  reg(U, 'SetRect', 5, () => {
    const r = mem.arg(0);
    mem.w32(r, mem.arg(1)); mem.w32(r + 4, mem.arg(2)); mem.w32(r + 8, mem.arg(3)); mem.w32(r + 12, mem.arg(4));
    return 1;
  });
  reg(U, 'GetWindowLongW', 2, () => {
    const w = env.windows.get(mem.arg(0)), idx = mem.argI32(1);
    if (!w) return 0;
    if (idx === -21) return w.userData;
    if (idx === -16) return w.style;
    if (idx === -4) return w.wndProc;
    return 0;
  });
  reg(U, 'SetWindowLongW', 3, () => {
    const w = env.windows.get(mem.arg(0)), idx = mem.argI32(1), val = mem.arg(2);
    if (!w) return 0;
    if (idx === -21) { const o = w.userData; w.userData = val; return o; }
    if (idx === -16) { const o = w.style; w.style = val; return o; }
    if (idx === -4) { const o = w.wndProc; w.wndProc = val; return o; }
    return 0;
  });
  reg(U, 'PeekMessageW', 5, () => {
    const msgPtr = mem.arg(0), remove = mem.arg(4);
    if (env.msgQueue.length === 0) return 0;
    const m = (remove & 1) ? env.msgQueue.shift() : env.msgQueue[0];
    mem.w32(msgPtr + 0, m.hwnd || env.mainHwnd);
    mem.w32(msgPtr + 4, m.msg);
    mem.w32(msgPtr + 8, m.wParam || 0);
    mem.w32(msgPtr + 12, m.lParam || 0);
    mem.w32(msgPtr + 16, m.ts !== undefined ? (m.ts >>> 0) : runtime.nowMs());
    mem.w32(msgPtr + 20, env.cursorX);
    mem.w32(msgPtr + 24, env.cursorY);
    return 1;
  });
  reg(U, 'PeekMessageA', 5, () => 0);
  reg(U, 'GetMessageA', 4, () => 0);
  reg(U, 'TranslateMessage', 1, () => 0);
  reg(U, 'TranslateAcceleratorW', 3, () => 0);
  reg(U, 'DispatchMessageW', 1, () => {
    const msgPtr = mem.arg(0);
    const hwnd = mem.r32(msgPtr), msg = mem.r32(msgPtr + 4), wp = mem.r32(msgPtr + 8), lp = mem.r32(msgPtr + 12);
    const w = env.windows.get(hwnd);
    if (w && w.wndProc) {
      return runtime.callX86(w.wndProc, [hwnd, msg, wp, lp]);
    }
    return 0;
  });
  reg(U, 'SendMessageW', 4, () => {
    const hwnd = mem.arg(0), msg = mem.arg(1), wp = mem.arg(2), lp = mem.arg(3);
    const w = env.windows.get(hwnd);
    if (w && w.wndProc) return runtime.callX86(w.wndProc, [hwnd, msg, wp, lp]);
    return 0;
  });
  reg(U, 'DefWindowProcW', 4, () => 0);
  reg(U, 'PostQuitMessage', 1, () => { env.exited = true; env.exitCode = mem.arg(0); return 0; });
  reg(U, 'PostThreadMessageA', 4, () => 1);
  reg(U, 'MsgWaitForMultipleObjects', 5, () => 0);
  reg(U, 'GetAsyncKeyState', 1, () => {
    const vk = mem.arg(0) & 0xFF;
    return env.keyState[vk] ? 0x8001 : 0;
  });
  reg(U, 'CharUpperW', 1, () => {
    const p = mem.arg(0);
    if (p < 0x10000) return String.fromCharCode(p).toUpperCase().charCodeAt(0);
    const s = mem.readWString(p).toUpperCase();
    mem.writeWString(p, s);
    return p;
  });
  reg(U, 'MessageBoxW', 4, () => {
    log(`[MessageBoxW] ${mem.readWString(mem.arg(2))}: ${mem.readWString(mem.arg(1))}`);
    return 1; // IDOK
  });
  reg(U, 'MessageBoxA', 4, () => {
    log(`[MessageBoxA] ${mem.readCString(mem.arg(2))}: ${mem.readCString(mem.arg(1))}`);
    return 1;
  });
  reg(U, 'DialogBoxParamW', 5, () => 1);
  reg(U, 'EndDialog', 2, () => 1);
  reg(U, 'GetDlgItem', 2, () => 0);
  reg(U, 'EnableWindow', 2, () => 1);
  reg(U, 'FindWindowExW', 4, () => 0);
  reg(U, 'GetProcessWindowStation', 0, () => 0x00400001);
  reg(U, 'GetUserObjectInformationW', 5, () => 0);
  reg(U, 'OpenClipboard', 1, () => 0);
  reg(U, 'CloseClipboard', 0, () => 1);
  reg(U, 'EmptyClipboard', 0, () => 1);
  reg(U, 'GetClipboardData', 1, () => 0);
  reg(U, 'SetClipboardData', 2, () => 0);
  reg(U, 'IsClipboardFormatAvailable', 1, () => 0);

  // ===================== WINMM.dll =====================
  const WM = 'WINMM.dll';
  reg(WM, 'timeGetTime', 0, () => runtime.nowMs());
  reg(WM, 'timeBeginPeriod', 1, () => 0);
  reg(WM, 'timeEndPeriod', 1, () => 0);
  reg(WM, 'timeGetDevCaps', 2, () => {
    const p = mem.arg(0);
    if (p) { mem.w32(p, 1); mem.w32(p + 4, 1000000); }
    return 0;
  });
  // Full RIFF/WAV MMIO implementation (supports both FOURCC_MEM in-memory buffers and VFS files)
  const MMIO_FOURCC_MEM = 0x204d454d; // 'MEM '
  const MMIO_RIFF = 0x46464952;       // 'RIFF'
  const MMIO_LIST = 0x5453494c;       // 'LIST'
  reg(WM, 'mmioOpenW', 3, () => {
    const filePtr = mem.arg(0), infoPtr = mem.arg(1);
    let data = null;
    if (infoPtr) {
      const fccIOProc = mem.r32(infoPtr + 4);
      const cchBuffer = mem.r32(infoPtr + 0x14);
      const pchBuffer = mem.r32(infoPtr + 0x18);
      if (fccIOProc === MMIO_FOURCC_MEM && pchBuffer && cchBuffer > 0) {
        data = mem.u8.slice(pchBuffer, pchBuffer + cchBuffer);
      }
    }
    if (!data && filePtr) {
      const p = mem.readWString(filePtr);
      const fh = vfs.openFile(p, 0x80000000, 3);
      if (fh !== -1) {
        data = vfs.getFileData(fh);
        vfs.closeHandle(fh);
      }
    }
    if (!data) return 0;
    return newHandle({ type: 'mmio', data, pos: 0 });
  });
  reg(WM, 'mmioClose', 2, () => {
    env.handles.delete(mem.arg(0));
    return 0;
  });
  reg(WM, 'mmioDescend', 4, () => {
    const h = env.handles.get(mem.arg(0));
    const ckPtr = mem.arg(1), parentPtr = mem.arg(2), flags = mem.arg(3);
    if (!h || h.type !== 'mmio' || !ckPtr) return 257; // MMIOERR_FILENOTFOUND
    const data = h.data;
    const dv = new DataView(data.buffer, data.byteOffset, data.byteLength);
    let endLimit = data.length;
    if (parentPtr) {
      const pSize = mem.r32(parentPtr + 4);
      const pOff = mem.r32(parentPtr + 12);
      endLimit = Math.min(data.length, pOff + pSize);
    }
    const wantCkid = (flags & 0x10) ? mem.r32(ckPtr + 0) : ((flags & 0x20) ? MMIO_RIFF : ((flags & 0x40) ? MMIO_LIST : 0));
    const wantFcc = (flags & (0x20 | 0x40)) ? mem.r32(ckPtr + 8) : 0;
    while (h.pos + 8 <= endLimit) {
      const ckid = dv.getUint32(h.pos, true);
      const cksize = dv.getUint32(h.pos + 4, true);
      const isContainer = (ckid === MMIO_RIFF || ckid === MMIO_LIST);
      const fccType = (isContainer && h.pos + 12 <= endLimit) ? dv.getUint32(h.pos + 8, true) : 0;
      const match =
        (flags === 0) ||
        ((flags & 0x10) && ckid === wantCkid) ||
        ((flags & 0x20) && ckid === MMIO_RIFF && (!wantFcc || fccType === wantFcc)) ||
        ((flags & 0x40) && ckid === MMIO_LIST && (!wantFcc || fccType === wantFcc));
      if (match) {
        mem.w32(ckPtr + 0, ckid);
        mem.w32(ckPtr + 4, cksize);
        mem.w32(ckPtr + 8, fccType);
        mem.w32(ckPtr + 12, h.pos + 8); // dwDataOffset
        mem.w32(ckPtr + 16, 0);         // dwFlags
        h.pos += isContainer ? 12 : 8;
        return 0; // MMSYSERR_NOERROR
      }
      // Skip to next chunk (word-aligned)
      const next = h.pos + 8 + cksize + (cksize & 1);
      if (next <= h.pos) break;
      h.pos = next;
    }
    return 265; // MMIOERR_CHUNKNOTFOUND
  });
  reg(WM, 'mmioAscend', 3, () => {
    const h = env.handles.get(mem.arg(0)), ckPtr = mem.arg(1);
    if (!h || h.type !== 'mmio' || !ckPtr) return 1;
    const cksize = mem.r32(ckPtr + 4);
    const dataOff = mem.r32(ckPtr + 12);
    h.pos = Math.min(h.data.length, dataOff + cksize + (cksize & 1));
    return 0;
  });
  reg(WM, 'mmioRead', 3, () => {
    const h = env.handles.get(mem.arg(0)), dst = mem.arg(1), len = mem.argI32(2);
    if (!h || h.type !== 'mmio' || len < 0) return -1;
    const avail = Math.max(0, Math.min(len, h.data.length - h.pos));
    if (avail > 0) {
      mem.u8.set(h.data.subarray(h.pos, h.pos + avail), dst);
      h.pos += avail;
    }
    return avail;
  });
  reg(WM, 'mmioSeek', 3, () => {
    const h = env.handles.get(mem.arg(0)), off = mem.argI32(1), origin = mem.arg(2);
    if (!h || h.type !== 'mmio') return -1;
    let np = h.pos;
    if (origin === 0) np = off;
    else if (origin === 1) np = h.pos + off;
    else if (origin === 2) np = h.data.length + off;
    h.pos = Math.max(0, Math.min(h.data.length, np));
    return h.pos;
  });

  // ===================== ADVAPI32.dll =====================
  const A = 'ADVAPI32.dll';
  reg(A, 'RegOpenKeyExA', 5, () => 2); // ERROR_FILE_NOT_FOUND
  reg(A, 'RegOpenKeyExW', 5, () => 2);
  reg(A, 'RegOpenKeyA', 3, () => 2);
  reg(A, 'RegCreateKeyExA', 9, () => { if (mem.arg(7)) mem.w32(mem.arg(7), newHandle({ type: 'reg' })); return 0; });
  reg(A, 'RegQueryValueExA', 6, () => 2);
  reg(A, 'RegQueryValueExW', 6, () => 2);
  reg(A, 'RegSetValueExA', 6, () => 0);
  reg(A, 'RegCloseKey', 1, () => 0);
  reg(A, 'GetUserNameW', 2, () => {
    const buf = mem.arg(0), lenPtr = mem.arg(1);
    const max = mem.r32(lenPtr);
    const n = mem.writeWString(buf, 'Player', max);
    mem.w32(lenPtr, n + 1);
    return 1;
  });
  reg(A, 'AllocateAndInitializeSid', 11, () => 0);
  reg(A, 'FreeSid', 1, () => 0);
  reg(A, 'GetSecurityInfo', 8, () => 5);
  reg(A, 'SetSecurityInfo', 7, () => 0);
  reg(A, 'SetEntriesInAclW', 4, () => 5);
  reg(A, 'RegisterEventSourceA', 2, () => 0);
  reg(A, 'DeregisterEventSource', 1, () => 1);
  reg(A, 'ReportEventA', 9, () => 1);
  // CryptoAPI CSPRNG (dynamically resolved by OpenSSL RAND_poll via LoadLibrary("ADVAPI32.DLL") + GetProcAddress)
  const cryptAcquire = () => {
    const phProv = mem.arg(0);
    if (phProv) mem.w32(phProv, newHandle({ type: 'crypt_prov' }));
    return 1;
  };
  reg(A, 'CryptAcquireContextA', 5, cryptAcquire);
  reg(A, 'CryptAcquireContextW', 5, cryptAcquire);
  reg(A, 'CryptGenRandom', 3, () => {
    const dwLen = mem.arg(1) >>> 0, pbBuf = mem.arg(2) >>> 0;
    if (pbBuf && dwLen > 0 && pbBuf + dwLen <= mem.u8.length) {
      const slice = mem.u8.subarray(pbBuf, pbBuf + dwLen);
      if (globalThis.crypto?.getRandomValues) {
        // getRandomValues caps at 65536 bytes per call
        for (let off = 0; off < dwLen; off += 65536) {
          globalThis.crypto.getRandomValues(slice.subarray(off, Math.min(dwLen, off + 65536)));
        }
      } else {
        for (let i = 0; i < dwLen; i++) slice[i] = (Math.random() * 256) | 0;
      }
    }
    return 1;
  });
  reg(A, 'CryptReleaseContext', 2, () => { env.handles.delete(mem.arg(0)); return 1; });

  // ===================== SHFOLDER / SHELL32 / VERSION / RPCRT4 / OLE / GDI / COMDLG / IPHLPAPI =====================
  reg('SHFOLDER.dll', 'SHGetFolderPathW', 5, () => {
    const out = mem.arg(4);
    mem.writeWString(out, DOCS_WIN_ROOT, 260);
    return 0; // S_OK
  });
  reg('SHELL32.dll', 'CommandLineToArgvW', 2, () => {
    const cmd = mem.readWString(mem.arg(0));
    const parts = cmd.match(/"[^"]*"|\S+/g) || [env.exePathW];
    const clean = parts.map((p) => p.replace(/^"|"$/g, ''));
    const argv = mem.heapAlloc((clean.length + 1) * 4, true);
    for (let i = 0; i < clean.length; i++) mem.w32(argv + i * 4, mem.allocWString(clean[i]));
    if (mem.arg(1)) mem.w32(mem.arg(1), clean.length);
    return argv;
  });
  reg('SHELL32.dll', 'ShellExecuteW', 6, () => 33);
  reg('SHELL32.dll', 'SHFileOperationW', 1, () => 0);
  reg('VERSION.dll', 'GetFileVersionInfoSizeW', 2, () => 0);
  reg('VERSION.dll', 'GetFileVersionInfoW', 4, () => 0);
  reg('VERSION.dll', 'VerQueryValueW', 4, () => 0);
  reg('RPCRT4.dll', 'UuidCreate', 1, () => {
    const p = mem.arg(0);
    if (globalThis.crypto?.getRandomValues) {
      globalThis.crypto.getRandomValues(mem.u8.subarray(p, p + 16));
    } else {
      for (let i = 0; i < 16; i++) mem.w8(p + i, (Math.random() * 256) | 0);
    }
    return 0;
  });
  reg('RPCRT4.dll', 'UuidToStringA', 2, () => {
    const uuidPtr = mem.arg(0);
    const outPtr = mem.arg(1);
    const d1 = mem.r32(uuidPtr).toString(16).padStart(8, '0');
    const d2 = mem.r16(uuidPtr + 4).toString(16).padStart(4, '0');
    const d3 = mem.r16(uuidPtr + 6).toString(16).padStart(4, '0');
    const b = [];
    for (let i = 0; i < 8; i++) b.push(mem.r8(uuidPtr + 8 + i).toString(16).padStart(2, '0'));
    const str = `${d1}-${d2}-${d3}-${b[0]}${b[1]}-${b.slice(2).join('')}`;
    mem.w32(outPtr, mem.allocCString(str));
    return 0;
  });
  reg('RPCRT4.dll', 'RpcStringFreeA', 1, () => 0);
  reg('ole32.dll', 'CoInitialize', 1, () => 0);
  reg('ole32.dll', 'CoUninitialize', 0, () => 0);
  reg('ole32.dll', 'CoCreateInstance', 5, () => 0x80040154); // REGDB_E_CLASSNOTREG
  reg('OLEAUT32.dll', 'ord_2', 1, () => mem.allocWString(mem.readWString(mem.arg(0)))); // SysAllocString
  reg('OLEAUT32.dll', 'ord_6', 1, () => 0); // SysFreeString
  reg('GDI32.dll', 'GetDIBits', 7, () => 0);
  reg('COMDLG32.dll', 'GetOpenFileNameW', 1, () => 0);
  reg('COMDLG32.dll', 'GetSaveFileNameW', 1, () => 0);
  reg('COMDLG32.dll', 'CommDlgExtendedError', 0, () => 0);

  // WS2_32.dll, WININET.dll, and IPHLPAPI.DLL are registered by src/runtime/net_win32.js!

  // ===================== binkw32.dll & AVIFIL32.dll (skip intro videos cleanly) =====================
  const BK = 'binkw32.dll';
  reg(BK, '_BinkOpen@8', 2, () => 0);
  reg(BK, '_BinkClose@4', 1, () => 0);
  reg(BK, '_BinkDoFrame@4', 1, () => 0);
  reg(BK, '_BinkNextFrame@4', 1, () => 0);
  reg(BK, '_BinkWait@4', 1, () => 0);
  reg(BK, '_BinkGetRects@8', 2, () => 0);
  reg(BK, '_BinkCopyToBufferRect@44', 11, () => 0);
  reg(BK, '_BinkGoto@12', 3, () => 0);
  reg(BK, '_BinkSetPan@12', 3, () => 0);
  reg(BK, '_BinkSetVolume@12', 3, () => 0);
  reg(BK, '_BinkPause@8', 2, () => 0);
  reg(BK, '_BinkSetSoundOnOff@8', 2, () => 0);
  reg(BK, '_BinkOpenDirectSound@4', 1, () => 0);
  reg(BK, '_BinkSetSoundSystem@8', 2, () => 0);
  reg(BK, '_BinkService@4', 1, () => 0);
  reg(BK, '_BinkSetSoundTrack@8', 2, () => 0);

  const AV = 'AVIFIL32.dll';
  for (const [fn, n] of [
    ['AVIFileInit', 0], ['AVIFileExit', 0], ['AVIFileOpenW', 4], ['AVIFileRelease', 1],
    ['AVIFileInfoW', 3], ['AVIFileGetStream', 4], ['AVIFileCreateStreamW', 3],
    ['AVIStreamRelease', 1], ['AVIStreamInfoW', 3], ['AVIStreamStart', 1], ['AVIStreamLength', 1],
    ['AVIStreamSampleToTime', 2], ['AVIStreamGetFrameOpen', 2], ['AVIStreamGetFrame', 2],
    ['AVIStreamGetFrameClose', 1], ['AVIStreamBeginStreaming', 4], ['AVIStreamEndStreaming', 1],
    ['AVIStreamSetFormat', 4], ['AVIStreamWrite', 8], ['AVIMakeCompressedStream', 4], ['AVISaveOptions', 5],
  ]) reg(AV, fn, n, () => 0x80004005);

  // ===================== msvcrt.dll (needed if d3dx9_30.dll executes) =====================
  const M = 'msvcrt.dll';
  regCdecl(M, 'malloc', () => mem.heapAlloc(mem.arg(0), false));
  regCdecl(M, 'calloc', () => mem.heapAlloc(mem.arg(0) * mem.arg(1), true));
  regCdecl(M, 'realloc', () => mem.heapReAlloc(mem.arg(0), mem.arg(1), false));
  regCdecl(M, 'free', () => { mem.heapFree(mem.arg(0)); return 0; });
  regCdecl(M, '??2@YAPAXI@Z', () => mem.heapAlloc(mem.arg(0), false));
  regCdecl(M, '??3@YAXPAX@Z', () => { mem.heapFree(mem.arg(0)); return 0; });
  regCdecl(M, 'memcpy', () => {
    const d = mem.arg(0), s = mem.arg(1), n = mem.arg(2);
    mem.u8.copyWithin(d, s, s + n);
    return d;
  });
  regCdecl(M, 'memmove', () => {
    const d = mem.arg(0), s = mem.arg(1), n = mem.arg(2);
    mem.u8.copyWithin(d, s, s + n);
    return d;
  });
  regCdecl(M, 'memset', () => {
    const d = mem.arg(0), v = mem.arg(1) & 0xFF, n = mem.arg(2);
    mem.u8.fill(v, d, d + n);
    return d;
  });
  regCdecl(M, 'memcmp', () => {
    const a = mem.arg(0), b = mem.arg(1), n = mem.arg(2);
    for (let i = 0; i < n; i++) {
      const d = mem.r8(a + i) - mem.r8(b + i);
      if (d) return d < 0 ? -1 : 1;
    }
    return 0;
  });
  regCdecl(M, 'strlen', () => mem.readCString(mem.arg(0)).length);
  regCdecl(M, 'strcmp', () => {
    const a = mem.readCString(mem.arg(0)), b = mem.readCString(mem.arg(1));
    return a < b ? -1 : (a > b ? 1 : 0);
  });
  regCdecl(M, '_stricmp', () => {
    const a = mem.readCString(mem.arg(0)).toLowerCase(), b = mem.readCString(mem.arg(1)).toLowerCase();
    return a < b ? -1 : (a > b ? 1 : 0);
  });
  regCdecl(M, 'strncmp', () => {
    const n = mem.arg(2);
    const a = mem.readCString(mem.arg(0), n), b = mem.readCString(mem.arg(1), n);
    return a < b ? -1 : (a > b ? 1 : 0);
  });
  regCdecl(M, '_strnicmp', () => {
    const n = mem.arg(2);
    const a = mem.readCString(mem.arg(0), n).toLowerCase(), b = mem.readCString(mem.arg(1), n).toLowerCase();
    return a < b ? -1 : (a > b ? 1 : 0);
  });
  regCdecl(M, 'strcpy', () => { const d = mem.arg(0); mem.writeCString(d, mem.readCString(mem.arg(1))); return d; });
  regCdecl(M, 'strncpy', () => {
    const d = mem.arg(0), s = mem.readCString(mem.arg(1)), n = mem.arg(2);
    for (let i = 0; i < n; i++) mem.w8(d + i, i < s.length ? s.charCodeAt(i) : 0);
    return d;
  });
  regCdecl(M, 'strchr', () => {
    const s = mem.arg(0), ch = mem.arg(1) & 0xFF;
    for (let i = 0; i < 65536; i++) {
      const b = mem.r8(s + i);
      if (b === ch) return s + i;
      if (b === 0) return 0;
    }
    return 0;
  });
  regCdecl(M, '_initterm', () => {
    const start = mem.arg(0), end = mem.arg(1);
    for (let p = start; p < end; p += 4) {
      const fn = mem.r32(p);
      if (fn) runtime.callX86(fn, []);
    }
    return 0;
  });
  regCdecl(M, '_onexit', () => mem.arg(0));
  regCdecl(M, '__dllonexit', () => mem.arg(0));
  regCdecl(M, '_except_handler3', () => 1);
  regCdecl(M, '__CxxFrameHandler', () => 1);
  regCdecl(M, '_purecall', () => 0);
  regCdecl(M, '?terminate@@YAXXZ', () => 0);
  regCdecl(M, 'abort', () => 0);
  regCdecl(M, 'exit', () => 0);
  regCdecl(M, 'setlocale', () => mem.allocCString('C'));
  regCdecl(M, '_strdup', () => mem.allocCString(mem.readCString(mem.arg(0))));
  regCdecl(M, 'wcslen', () => mem.readWString(mem.arg(0)).length);
  regCdecl(M, 'wcstombs', () => {
    const dst = mem.arg(0), src = mem.arg(1), n = mem.arg(2);
    const s = mem.readWString(src);
    if (!dst) return s.length;
    return mem.writeCString(dst, s, n);
  });
  regCdecl(M, 'isalpha', () => { const c = mem.arg(0) & 0xFF; return ((c >= 65 && c <= 90) || (c >= 97 && c <= 122)) ? 1 : 0; });
  regCdecl(M, 'isdigit', () => { const c = mem.arg(0) & 0xFF; return (c >= 48 && c <= 57) ? 1 : 0; });
  regCdecl(M, 'isalnum', () => { const c = mem.arg(0) & 0xFF; return ((c >= 65 && c <= 90) || (c >= 97 && c <= 122) || (c >= 48 && c <= 57)) ? 1 : 0; });
  regCdecl(M, 'isxdigit', () => { const c = mem.arg(0) & 0xFF; return ((c >= 48 && c <= 57) || (c >= 65 && c <= 70) || (c >= 97 && c <= 102)) ? 1 : 0; });
  regCdecl(M, 'isspace', () => { const c = mem.arg(0) & 0xFF; return (c === 32 || (c >= 9 && c <= 13)) ? 1 : 0; });
  regCdecl(M, 'iswspace', () => { const c = mem.arg(0); return (c === 32 || (c >= 9 && c <= 13)) ? 1 : 0; });
  regCdecl(M, 'iswalpha', () => { const c = mem.arg(0); return ((c >= 65 && c <= 90) || (c >= 97 && c <= 122)) ? 1 : 0; });
  regCdecl(M, 'iswdigit', () => { const c = mem.arg(0); return (c >= 48 && c <= 57) ? 1 : 0; });
  regCdecl(M, 'iswpunct', () => { const c = mem.arg(0); return (c >= 33 && c <= 126 && !((c >= 65 && c <= 90) || (c >= 97 && c <= 122) || (c >= 48 && c <= 57))) ? 1 : 0; });
  regCdecl(M, 'tolower', () => { const c = mem.arg(0) & 0xFF; return (c >= 65 && c <= 90) ? c + 32 : c; });
  regCdecl(M, 'toupper', () => { const c = mem.arg(0) & 0xFF; return (c >= 97 && c <= 122) ? c - 32 : c; });
  regCdecl(M, 'atoi', () => parseInt(mem.readCString(mem.arg(0)), 10) | 0);
  regCdecl(M, 'atol', () => parseInt(mem.readCString(mem.arg(0)), 10) | 0);
  regCdecl(M, '_ultoa', () => {
    const val = mem.arg(0) >>> 0, buf = mem.arg(1), radix = mem.arg(2) || 10;
    mem.writeCString(buf, val.toString(radix));
    return buf;
  });
  let randSeed = 1;
  regCdecl(M, 'srand', () => { randSeed = mem.arg(0) >>> 0; return 0; });
  regCdecl(M, 'rand', () => { randSeed = (Math.imul(randSeed, 214013) + 2531011) >>> 0; return (randSeed >>> 16) & 0x7FFF; });

  // x87 FPU math functions (return in ST(0))
  regCdecl(M, 'floor', () => { mem.fpuPush(Math.floor(mem.argF64(0))); return 0; });
  regCdecl(M, 'ceil', () => { mem.fpuPush(Math.ceil(mem.argF64(0))); return 0; });
  regCdecl(M, 'atof', () => { mem.fpuPush(parseFloat(mem.readCString(mem.arg(0))) || 0); return 0; });
  regCdecl(M, 'strtod', () => {
    const sPtr = mem.arg(0), endPtr = mem.arg(1);
    const s = mem.readCString(sPtr);
    const m = /^\s*[+-]?(?:\d+\.?\d*|\.\d+)(?:[eE][+-]?\d+)?/.exec(s);
    const val = m ? parseFloat(m[0]) : 0;
    if (endPtr) mem.w32(endPtr, sPtr + (m ? m[0].length : 0));
    mem.fpuPush(val);
    return 0;
  });
  regCdecl(M, 'ldexp', () => {
    const x = mem.argF64(0), exp = mem.ri32(mem.esp + 12);
    mem.fpuPush(x * Math.pow(2, exp));
    return 0;
  });
  regCdecl(M, 'frexp', () => {
    const x = mem.argF64(0), expPtr = mem.r32(mem.esp + 12);
    if (x === 0) { if (expPtr) mem.w32(expPtr, 0); mem.fpuPush(0); return 0; }
    const e = Math.floor(Math.log2(Math.abs(x))) + 1;
    if (expPtr) mem.w32(expPtr, e | 0);
    mem.fpuPush(x / Math.pow(2, e));
    return 0;
  });
  regCdecl(M, 'modf', () => {
    const x = mem.argF64(0), iptr = mem.r32(mem.esp + 12);
    const ip = Math.trunc(x);
    if (iptr) mem.dv.setFloat64(iptr, ip, true);
    mem.fpuPush(x - ip);
    return 0;
  });
  regCdecl(M, '_isnan', () => Number.isNaN(mem.argF64(0)) ? 1 : 0);
  regCdecl(M, '_finite', () => Number.isFinite(mem.argF64(0)) ? 1 : 0);
  regCdecl(M, '_fpclass', () => {
    const v = mem.argF64(0);
    if (Number.isNaN(v)) return 0x0002;
    if (v === 0) return 0x0040;
    return v > 0 ? 0x0100 : 0x0008;
  });
  regCdecl(M, '_controlfp', () => 0);
  regCdecl(M, '_clearfp', () => 0);

  // MSVC _CI* x87 intrinsics (operand(s) already on x87 stack!)
  regCdecl(M, '_CIsqrt', () => { mem.fpuSet(0, Math.sqrt(mem.fpuGet(0))); return 0; });
  regCdecl(M, '_CIexp', () => { mem.fpuSet(0, Math.exp(mem.fpuGet(0))); return 0; });
  regCdecl(M, '_CIcosh', () => { mem.fpuSet(0, Math.cosh(mem.fpuGet(0))); return 0; });
  regCdecl(M, '_CIsinh', () => { mem.fpuSet(0, Math.sinh(mem.fpuGet(0))); return 0; });
  regCdecl(M, '_CItanh', () => { mem.fpuSet(0, Math.tanh(mem.fpuGet(0))); return 0; });
  regCdecl(M, '_CIasin', () => { mem.fpuSet(0, Math.asin(mem.fpuGet(0))); return 0; });
  regCdecl(M, '_CIacos', () => { mem.fpuSet(0, Math.acos(mem.fpuGet(0))); return 0; });
  regCdecl(M, '_CIpow', () => { const e = mem.fpuPop(); mem.fpuSet(0, Math.pow(mem.fpuGet(0), e)); return 0; });
  regCdecl(M, '_CIfmod', () => { const y = mem.fpuPop(); mem.fpuSet(0, mem.fpuGet(0) % y); return 0; });

  // Format helper for sprintf / _vsnprintf
  function formatPrintf(fmt, vaPtr) {
    let out = '', off = 0;
    for (let i = 0; i < fmt.length; i++) {
      if (fmt[i] !== '%') { out += fmt[i]; continue; }
      i++;
      if (fmt[i] === '%') { out += '%'; continue; }
      // Parse flags, width, precision, length
      let zeroPad = false, width = 0, prec = -1;
      while ('-+ #0'.includes(fmt[i])) { if (fmt[i] === '0') zeroPad = true; i++; }
      while (fmt[i] >= '0' && fmt[i] <= '9') { width = width * 10 + (fmt.charCodeAt(i++) - 48); }
      if (fmt[i] === '.') { i++; prec = 0; while (fmt[i] >= '0' && fmt[i] <= '9') prec = prec * 10 + (fmt.charCodeAt(i++) - 48); }
      while ('hlLzjtI'.includes(fmt[i])) { if (fmt[i] === 'I' && fmt.slice(i, i + 3) === 'I64') i += 2; i++; }
      const spec = fmt[i];
      let s = '';
      if (spec === 's') { const p = mem.r32(vaPtr + off); off += 4; s = p ? mem.readCString(p) : '(null)'; }
      else if (spec === 'S') { const p = mem.r32(vaPtr + off); off += 4; s = p ? mem.readWString(p) : '(null)'; }
      else if (spec === 'd' || spec === 'i') { s = String(mem.ri32(vaPtr + off)); off += 4; }
      else if (spec === 'u') { s = String(mem.r32(vaPtr + off) >>> 0); off += 4; }
      else if (spec === 'x' || spec === 'p') { s = (mem.r32(vaPtr + off) >>> 0).toString(16); off += 4; }
      else if (spec === 'X') { s = (mem.r32(vaPtr + off) >>> 0).toString(16).toUpperCase(); off += 4; }
      else if (spec === 'c') { s = String.fromCharCode(mem.r32(vaPtr + off) & 0xFF); off += 4; }
      else if (spec === 'f' || spec === 'g' || spec === 'e' || spec === 'G' || spec === 'E') {
        const d = mem.dv.getFloat64(vaPtr + off, true); off += 8;
        s = prec >= 0 ? d.toFixed(prec) : String(d);
      }
      if (width > s.length) s = (zeroPad ? '0' : ' ').repeat(width - s.length) + s;
      out += s;
    }
    return out;
  }
  regCdecl(M, '_vsnprintf', () => {
    const buf = mem.arg(0), max = mem.arg(1), fmt = mem.readCString(mem.arg(2)), va = mem.arg(3);
    const s = formatPrintf(fmt, va);
    return mem.writeCString(buf, s, max);
  });
  regCdecl(M, 'sprintf', () => {
    const buf = mem.arg(0), fmt = mem.readCString(mem.arg(1));
    const s = formatPrintf(fmt, mem.esp + 12);
    return mem.writeCString(buf, s);
  });
  regCdecl(M, 'sscanf', () => 0);
  regCdecl(M, 'qsort', () => {
    const base = mem.arg(0), num = mem.arg(1), size = mem.arg(2), cmpFn = mem.arg(3);
    if (num <= 1 || !cmpFn) return 0;
    const tmp = mem.heapAlloc(size, false);
    // Insertion sort calling guest comparator (exact, deterministic)
    for (let i = 1; i < num; i++) {
      let j = i;
      while (j > 0) {
        const a = base + (j - 1) * size, b = base + j * size;
        const r = runtime.callX86(cmpFn, [a, b]) | 0;
        if (r <= 0) break;
        mem.u8.copyWithin(tmp, a, a + size);
        mem.u8.copyWithin(a, b, b + size);
        mem.u8.copyWithin(b, tmp, tmp + size);
        j--;
      }
    }
    mem.heapFree(tmp);
    return 0;
  });
  regCdecl(M, '_setjmp3', () => {
    const jb = mem.arg(0);
    mem.w32(jb + 0, mem.ebp);
    mem.w32(jb + 4, mem.ebx);
    mem.w32(jb + 8, mem.edi);
    mem.w32(jb + 12, mem.esi);
    mem.w32(jb + 16, mem.esp + 4);
    mem.w32(jb + 20, mem.r32(mem.esp)); // return address
    return 0;
  });
  regCdecl(M, 'longjmp', () => {
    const jb = mem.arg(0), val = mem.arg(1) || 1;
    mem.ebp = mem.r32(jb + 0);
    mem.ebx = mem.r32(jb + 4);
    mem.edi = mem.r32(jb + 8);
    mem.esi = mem.r32(jb + 12);
    mem.esp = mem.r32(jb + 16);
    mem.eip = mem.r32(jb + 20);
    mem.eax = val;
    return '__NO_RET__';
  });
}
