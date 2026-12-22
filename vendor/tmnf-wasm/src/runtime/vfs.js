// Dual-mode Virtual Filesystem (Node.js direct disk + Browser memory/HTTP overlay)
// Maps Windows paths (C:\TmNationsForever\..., GameData\..., Packs\..., C:\Users\Player\Documents\TrackMania\...)

export const APP_WIN_ROOT = 'C:\\TmNationsForever';
export const DOCS_WIN_ROOT = 'C:\\Users\\Player\\Documents';
export const USER_TM_WIN_ROOT = 'C:\\Users\\Player\\Documents\\TmForever';

export function normalizeWinPath(rawPath, cwd = APP_WIN_ROOT) {
  if (!rawPath) return cwd;
  let p = rawPath.replace(/\//g, '\\').trim();
  if (p.startsWith('\\\\?\\')) p = p.slice(4);
  if (/^[A-Za-z]:/.test(p)) {
    // Absolute path with drive letter
    if (p.length === 2 || p[2] !== '\\') p = p.slice(0, 2) + '\\' + p.slice(2);
  } else if (p.startsWith('\\')) {
    p = 'C:' + p;
  } else {
    p = cwd + '\\' + p;
  }
  const parts = p.split('\\');
  const drive = parts[0].toUpperCase();
  const stack = [];
  for (let i = 1; i < parts.length; i++) {
    const seg = parts[i];
    if (!seg || seg === '.') continue;
    if (seg === '..') { if (stack.length > 0) stack.pop(); }
    else stack.push(seg);
  }
  return drive + '\\' + stack.join('\\');
}

function wildcardToRegex(pattern) {
  // In Win32 FindFirstFileW, "*.*" matches all files AND dotless directories (identical to "*")
  if (pattern === '*.*' || pattern === '*') return /.*/;
  const esc = pattern.replace(/[.+^${}()|[\]\\]/g, '\\$&')
    .replace(/\*/g, '.*')
    .replace(/\?/g, '.');
  return new RegExp('^' + esc + '$', 'i');
}

export class VirtualFS {
  constructor(backend) {
    // backend: { readFileSync(relPath), statSync(relPath), listDirSync(relPath) }
    this.backend = backend;
    this.cwd = APP_WIN_ROOT;
    this.nextHandle = 0x2000;
    this.openFiles = new Map();     // handle -> { path, data (Uint8Array), pos, writable, dirty }
    this.findHandles = new Map();   // handle -> { entries, index }
    this.memFiles = new Map();      // lowerWinPath -> { name, data: Uint8Array, mtime }
    this.onFileWrite = null;        // optional (normWinPath, Uint8Array) => void persistence hook
    this.onFileDelete = null;       // optional (normWinPath) => void persistence hook
    this.memDirs = new Set([
      APP_WIN_ROOT.toLowerCase(),
      DOCS_WIN_ROOT.toLowerCase(),
      USER_TM_WIN_ROOT.toLowerCase(),
      (USER_TM_WIN_ROOT + '\\Config').toLowerCase(),
      (USER_TM_WIN_ROOT + '\\Tracks').toLowerCase(),
      (USER_TM_WIN_ROOT + '\\Tracks\\Challenges').toLowerCase(),
      (USER_TM_WIN_ROOT + '\\Tracks\\Replays').toLowerCase(),
      (USER_TM_WIN_ROOT + '\\Scores').toLowerCase(),
      (USER_TM_WIN_ROOT + '\\Cache').toLowerCase(),
      'c:\\windows',
      'c:\\windows\\system32',
      'c:\\temp',
    ]);
  }

  _toAppRel(normPath) {
    const lower = normPath.toLowerCase();
    const prefix = APP_WIN_ROOT.toLowerCase();
    if (lower === prefix) return '';
    if (lower.startsWith(prefix + '\\')) {
      return normPath.slice(APP_WIN_ROOT.length + 1).replace(/\\/g, '/');
    }
    return null;
  }

  writeMemFile(winPath, data) {
    const norm = normalizeWinPath(winPath, this.cwd);
    const bytes = data instanceof Uint8Array ? data : new TextEncoder().encode(data);
    this.memFiles.set(norm.toLowerCase(), {
      path: norm,
      name: norm.split('\\').pop(),
      data: new Uint8Array(bytes),
      mtime: Date.now(),
    });
    // Ensure parent dirs exist
    const parts = norm.split('\\');
    let cur = parts[0];
    for (let i = 1; i < parts.length - 1; i++) {
      cur += '\\' + parts[i];
      this.memDirs.add(cur.toLowerCase());
    }
  }

  createDir(rawPath) {
    const norm = normalizeWinPath(rawPath, this.cwd);
    const parts = norm.split('\\');
    let cur = parts[0];
    this.memDirs.add(cur.toLowerCase());
    for (let i = 1; i < parts.length; i++) {
      cur += '\\' + parts[i];
      this.memDirs.add(cur.toLowerCase());
    }
    return true;
  }

  removeDir(rawPath) {
    const norm = normalizeWinPath(rawPath, this.cwd);
    return this.memDirs.delete(norm.toLowerCase());
  }

  _readFullByNorm(norm) {
    const lower = norm.toLowerCase();
    const memEntry = this.memFiles.get(lower);
    if (memEntry) return memEntry.data;
    const rel = this._toAppRel(norm);
    if (rel !== null && this.backend) {
      const st = this.backend.statSync(rel);
      if (st && !st.isDir) return this.backend.readFileSync(rel);
    }
    return null;
  }

  moveFile(rawSrc, rawDst, replaceExisting = true) {
    const srcNorm = normalizeWinPath(rawSrc, this.cwd);
    const dstNorm = normalizeWinPath(rawDst, this.cwd);
    const srcLower = srcNorm.toLowerCase();
    const dstLower = dstNorm.toLowerCase();
    if (srcLower === dstLower) return true;
    const data = this._readFullByNorm(srcNorm);
    if (!data) return false;
    if (!replaceExisting && this.getAttributes(dstNorm) !== 0xFFFFFFFF) return false;
    const copy = new Uint8Array(data);
    this.writeMemFile(dstNorm, copy);
    const deleted = this.memFiles.delete(srcLower);
    if (this.onFileWrite) {
      try { this.onFileWrite(dstNorm, copy); } catch {}
    }
    if (deleted && this.onFileDelete) {
      try { this.onFileDelete(srcNorm); } catch {}
    }
    return true;
  }

  copyFile(rawSrc, rawDst, failIfExists = false) {
    const srcNorm = normalizeWinPath(rawSrc, this.cwd);
    const dstNorm = normalizeWinPath(rawDst, this.cwd);
    const data = this._readFullByNorm(srcNorm);
    if (!data) return false;
    if (failIfExists && this.getAttributes(dstNorm) !== 0xFFFFFFFF) return false;
    const copy = new Uint8Array(data);
    this.writeMemFile(dstNorm, copy);
    if (this.onFileWrite) {
      try { this.onFileWrite(dstNorm, copy); } catch {}
    }
    return true;
  }

  getAttributes(rawPath) {
    const norm = normalizeWinPath(rawPath, this.cwd);
    const lower = norm.toLowerCase();
    if (this.memFiles.has(lower)) return 0x80; // FILE_ATTRIBUTE_NORMAL
    if (this.memDirs.has(lower)) return 0x10;  // FILE_ATTRIBUTE_DIRECTORY
    const rel = this._toAppRel(norm);
    if (rel !== null && this.backend) {
      const st = this.backend.statSync(rel);
      if (st) return st.isDir ? 0x10 : 0x80;
    }
    return 0xFFFFFFFF; // INVALID_FILE_ATTRIBUTES
  }

  openFile(rawPath, access, creationDisp) {
    const norm = normalizeWinPath(rawPath, this.cwd);
    const lower = norm.toLowerCase();
    const wantsWrite = (access & 0x40000000) !== 0 || (access & 2) !== 0;

    // Check in-memory overlay first
    let memEntry = this.memFiles.get(lower);
    let data = null;
    let lazyRel = null;
    let lazySize = 0;

    if (memEntry) {
      if (creationDisp === 2 || creationDisp === 5) { // CREATE_ALWAYS / TRUNCATE_EXISTING
        memEntry.data = new Uint8Array(0);
      }
      data = memEntry.data;
    } else {
      const rel = this._toAppRel(norm);
      const st = (rel !== null && this.backend) ? this.backend.statSync(rel) : null;
      if (st && !st.isDir) {
        if (creationDisp === 2 || creationDisp === 5) {
          data = new Uint8Array(0);
          this.writeMemFile(norm, data);
          memEntry = this.memFiles.get(lower);
        } else if (typeof this.backend.readRangeSync === 'function') {
          // Lazy Range-backed handle: zero network I/O on open/stat/seek, only fetches pages actually read!
          lazyRel = rel;
          lazySize = st.size;
        } else {
          data = this.backend.readFileSync(rel);
        }
      } else {
        // File doesn't exist
        if (creationDisp === 1 || creationDisp === 2 || creationDisp === 4) {
          // CREATE_NEW / CREATE_ALWAYS / OPEN_ALWAYS
          data = new Uint8Array(0);
          this.writeMemFile(norm, data);
          memEntry = this.memFiles.get(lower);
        } else {
          return -1; // INVALID_HANDLE_VALUE
        }
      }
    }

    const handle = this.nextHandle++;
    this.openFiles.set(handle, {
      path: norm,
      lower,
      rel: lazyRel,
      size: data ? data.length : lazySize,
      data,
      pos: 0,
      writable: wantsWrite || !!memEntry,
      dirty: false,
      mtime: memEntry ? memEntry.mtime : 0,
    });
    return handle;
  }

  _materialize(f) {
    if (!f.data && f.rel !== null && this.backend) {
      f.data = this.backend.readFileSync(f.rel) || new Uint8Array(0);
      f.size = f.data.length;
    }
    return f.data;
  }

  readFile(handle, outBuf, offset, length) {
    const f = this.openFiles.get(handle);
    if (!f) return -1;
    const totalLen = f.data ? f.data.length : f.size;
    const avail = Math.max(0, totalLen - f.pos);
    const n = Math.min(length, avail);
    if (n > 0) {
      if (f.data) {
        outBuf.set(f.data.subarray(f.pos, f.pos + n), offset);
        f.pos += n;
      } else if (f.rel !== null && this.backend && typeof this.backend.readRangeSync === 'function') {
        const chunk = this.backend.readRangeSync(f.rel, f.pos, n);
        if (!chunk) return 0;
        const copied = Math.min(n, chunk.length);
        outBuf.set(chunk.subarray(0, copied), offset);
        f.pos += copied;
        return copied;
      }
    }
    return n;
  }

  writeFile(handle, srcBuf, offset, length) {
    const f = this.openFiles.get(handle);
    if (!f) return -1;
    this._materialize(f);
    const end = f.pos + length;
    if (end > f.data.length) {
      const grown = new Uint8Array(end);
      grown.set(f.data);
      f.data = grown;
    }
    f.data.set(srcBuf.subarray(offset, offset + length), f.pos);
    f.pos = end;
    f.size = f.data.length;
    f.dirty = true;
    const now = Date.now();
    f.mtime = now;
    this.memFiles.set(f.lower, {
      path: f.path,
      name: f.path.split('\\').pop(),
      data: f.data,
      mtime: now,
    });
    return length;
  }

  seekFile(handle, dist, moveMethod) {
    const f = this.openFiles.get(handle);
    if (!f) return -1;
    const totalLen = f.data ? f.data.length : f.size;
    let np = f.pos;
    if (moveMethod === 0) np = dist;
    else if (moveMethod === 1) np = f.pos + dist;
    else if (moveMethod === 2) np = totalLen + dist;
    if (np < 0) np = 0;
    f.pos = np;
    return np;
  }

  setEndOfFile(handle) {
    const f = this.openFiles.get(handle);
    if (!f) return false;
    this._materialize(f);
    const sliced = new Uint8Array(f.pos);
    sliced.set(f.data.subarray(0, Math.min(f.pos, f.data.length)));
    f.data = sliced;
    f.size = f.data.length;
    f.dirty = true;
    this.memFiles.set(f.lower, { path: f.path, name: f.path.split('\\').pop(), data: f.data, mtime: Date.now() });
    return true;
  }

  getFileSize(handle) {
    const f = this.openFiles.get(handle);
    return f ? (f.data ? f.data.length : f.size) : -1;
  }

  getFileMtime(handle) {
    const f = this.openFiles.get(handle);
    return f ? (f.mtime || 0) : 0;
  }

  setFileMtime(handle, ms) {
    const f = this.openFiles.get(handle);
    if (!f) return false;
    f.mtime = ms;
    const memEntry = this.memFiles.get(f.lower);
    if (memEntry) memEntry.mtime = ms;
    return true;
  }

  getFileData(handle) {
    const f = this.openFiles.get(handle);
    return f ? this._materialize(f) : null;
  }

  closeHandle(handle) {
    const f = this.openFiles.get(handle);
    if (f) {
      this.openFiles.delete(handle);
      if (f.dirty && f.data && this.onFileWrite) {
        try { this.onFileWrite(f.path, new Uint8Array(f.data)); } catch {}
      }
      return true;
    }
    if (this.findHandles.has(handle)) { this.findHandles.delete(handle); return true; }
    return false;
  }

  deleteFile(rawPath) {
    const norm = normalizeWinPath(rawPath, this.cwd);
    const deleted = this.memFiles.delete(norm.toLowerCase());
    if (deleted && this.onFileDelete) {
      try { this.onFileDelete(norm); } catch {}
    }
    return deleted;
  }

  findFirst(rawPattern) {
    const norm = normalizeWinPath(rawPattern, this.cwd);
    const lastSlash = norm.lastIndexOf('\\');
    const dir = norm.slice(0, lastSlash);
    const pat = norm.slice(lastSlash + 1);
    const re = wildcardToRegex(pat);
    const dirLower = dir.toLowerCase();

    const map = new Map(); // lowerName -> { name, isDir, size }
    // Collect from backend
    const rel = this._toAppRel(dir);
    if (rel !== null && this.backend) {
      const list = this.backend.listDirSync(rel);
      if (list) {
        for (const item of list) {
          if (re.test(item.name)) {
            map.set(item.name.toLowerCase(), item);
          }
        }
      }
    }
    // Collect from memDirs & memFiles
    const prefix = dirLower + '\\';
    for (const d of this.memDirs) {
      if (d.startsWith(prefix)) {
        const rest = d.slice(prefix.length);
        if (!rest.includes('\\') && re.test(rest)) {
          map.set(rest, { name: rest, isDir: true, size: 0 });
        }
      }
    }
    for (const [k, v] of this.memFiles.entries()) {
      if (k.startsWith(prefix)) {
        const rest = k.slice(prefix.length);
        if (!rest.includes('\\') && re.test(v.name)) {
          map.set(rest, { name: v.name, isDir: false, size: v.data.length, mtime: v.mtime });
        }
      }
    }

    const entries = Array.from(map.values());
    if (entries.length === 0) return { handle: -1, entry: null };
    const handle = this.nextHandle++;
    this.findHandles.set(handle, { entries, index: 1 });
    return { handle, entry: entries[0] };
  }

  findNext(handle) {
    const state = this.findHandles.get(handle);
    if (!state || state.index >= state.entries.length) return null;
    return state.entries[state.index++];
  }
}
