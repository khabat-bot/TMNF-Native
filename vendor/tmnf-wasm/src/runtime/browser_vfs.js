// Browser VFS backend: uses pre-fetched directory manifest + async preloaded boot files
// + lazy HTTP Range 64 KB paged reader (so scanning 150 MB of skin zips only fetches header/tail KB!)
// + transparent full-file sync XHR fallback when full contiguous data is requested.

const RANGE_PAGE_SIZE = 524288; // 512 KB sparse pages for large on-demand files (8x fewer sync XHRs)
const WHOLE_FILE_OPFS_LIMIT = 4 * 1024 * 1024; // Read <= 4 MB OPFS files in one shot into RAM cache

function encodeRelPath(p) {
  return p.split('/').map(encodeURIComponent).join('/');
}

function decodeBinaryXhrText(txt) {
  const out = new Uint8Array(txt.length);
  for (let i = 0; i < txt.length; i++) out[i] = txt.charCodeAt(i) & 0xFF;
  return out;
}

export class BrowserDiskBackend {
  constructor(manifest, options = {}) {
    // manifest: { dirs: { lowerRelDir: [{ name, isDir, size }] }, files: { lowerRelPath: { path, size } } }
    this.baseUrl = (options.baseUrl || './__opfs__/gamedata/').replace(/\/+$/, '') + '/';
    this.opfsFiles = options.opfsFiles || null; // Map<lowerRelPath, File> (lazy disk-backed OPFS File handles)
    this.dirs = new Map();
    this.files = new Map();
    this.cache = new Map(); // lowerRelPath -> full Uint8Array
    this.pages = new Map(); // lowerRelPath -> Map<pageIdx, Uint8Array>

    for (const [k, v] of Object.entries(manifest.dirs || {})) {
      this.dirs.set(k.toLowerCase(), v);
    }
    for (const [k, v] of Object.entries(manifest.files || {})) {
      this.files.set(k.toLowerCase(), v);
    }
  }

  _fileUrl(relPath) {
    return this.baseUrl + encodeRelPath(relPath);
  }

  _readBlobSync(blob) {
    const url = URL.createObjectURL(blob);
    try {
      const xhr = new XMLHttpRequest();
      xhr.open('GET', url, false);
      xhr.overrideMimeType('text/plain; charset=x-user-defined');
      xhr.send(null);
      if (xhr.status === 200 || xhr.status === 0) {
        return decodeBinaryXhrText(xhr.responseText);
      }
    } catch (e) {
      console.warn('[BrowserVFS] Sync Blob XHR failed:', e);
    } finally {
      URL.revokeObjectURL(url);
    }
    return null;
  }

  async preloadFiles(relPaths, onProgress, options = {}) {
    let loaded = 0;
    const total = relPaths.length;
    const concurrency = options.background ? 2 : 16;
    const yieldEvery = options.background ? 1 : 0;
    const maxBytes = options.maxBytes || Infinity;
    let totalBytes = 0;
    let idx = 0;
    const worker = async () => {
      while (idx < relPaths.length) {
        if (totalBytes >= maxBytes) break;
        const rel = relPaths[idx++];
        const key = rel.replace(/\\/g, '/').toLowerCase();
        const entry = this.files.get(key);
        if (entry && !this.cache.has(key) && totalBytes + entry.size <= maxBytes) {
          try {
            const opfsFile = this.opfsFiles?.get(key);
            if (opfsFile) {
              const buf = new Uint8Array(await opfsFile.arrayBuffer());
              this.cache.set(key, buf);
              this.pages.delete(key);
              totalBytes += buf.length;
            } else {
              const resp = await fetch(this._fileUrl(entry.path));
              if (resp.ok) {
                const buf = new Uint8Array(await resp.arrayBuffer());
                this.cache.set(key, buf);
                this.pages.delete(key);
                totalBytes += buf.length;
              }
            }
          } catch {}
          if (yieldEvery > 0) {
            await new Promise((r) => setTimeout(r, 8));
          }
        }
        loaded++;
        if (onProgress) onProgress(loaded, total, rel);
      }
    };
    const workers = [];
    for (let i = 0; i < concurrency; i++) workers.push(worker());
    await Promise.all(workers);
  }

  statSync(relPath) {
    const key = (relPath || '').replace(/\\/g, '/').replace(/^\/+|\/+$/g, '').toLowerCase();
    if (key === '' || this.dirs.has(key)) return { isDir: true, size: 0 };
    const f = this.files.get(key);
    if (f) return { isDir: false, size: f.size };
    return null;
  }

  listDirSync(relPath) {
    const key = (relPath || '').replace(/\\/g, '/').replace(/^\/+|\/+$/g, '').toLowerCase();
    return this.dirs.get(key) || null;
  }

  _fetchRangeSync(entry, start, endInclusive) {
    const key = entry.path.toLowerCase();
    const opfsFile = this.opfsFiles?.get(key);
    if (opfsFile) {
      return this._readBlobSync(opfsFile.slice(start, endInclusive + 1));
    }
    try {
      const xhr = new XMLHttpRequest();
      xhr.open('GET', this._fileUrl(entry.path), false);
      xhr.setRequestHeader('Range', `bytes=${start}-${endInclusive}`);
      xhr.overrideMimeType('text/plain; charset=x-user-defined');
      xhr.send(null);
      if (xhr.status === 206) {
        return decodeBinaryXhrText(xhr.responseText);
      }
      if (xhr.status >= 200 && xhr.status < 300) {
        // Server ignored Range and returned full file -> cache full file!
        const full = decodeBinaryXhrText(xhr.responseText);
        if (full.length < 256 * 1024 * 1024) this.cache.set(entry.path.toLowerCase(), full);
        return full.subarray(start, Math.min(full.length, endInclusive + 1));
      }
    } catch (e) {
      console.warn('[BrowserVFS] Sync range fetch failed for', entry.path, start, endInclusive, e);
    }
    return null;
  }

  readRangeSync(relPath, offset, length) {
    const key = (relPath || '').replace(/\\/g, '/').replace(/^\/+|\/+$/g, '').toLowerCase();
    if (length <= 0) return new Uint8Array(0);

    const cached = this.cache.get(key);
    if (cached) {
      if (offset >= cached.length) return new Uint8Array(0);
      return cached.subarray(offset, Math.min(cached.length, offset + length));
    }

    const entry = this.files.get(key);
    if (!entry || offset >= entry.size) return null;

    // Small/medium files: fetch entire file once and cache (up to 4 MB for local OPFS files!)
    const wholeLimit = this.opfsFiles?.has(key) ? WHOLE_FILE_OPFS_LIMIT : RANGE_PAGE_SIZE;
    if (entry.size <= wholeLimit) {
      const full = this.readFileSync(relPath);
      if (!full) return null;
      return full.subarray(offset, Math.min(full.length, offset + length));
    }

    const end = Math.min(entry.size, offset + length);
    const actualLen = end - offset;
    if (actualLen <= 0) return new Uint8Array(0);

    let filePages = this.pages.get(key);
    if (!filePages) {
      filePages = new Map();
      this.pages.set(key, filePages);
    }

    const firstPage = Math.floor(offset / RANGE_PAGE_SIZE);
    const lastPage = Math.floor((end - 1) / RANGE_PAGE_SIZE);

    // Batch contiguous missing pages into a single Range HTTP request!
    let p = firstPage;
    while (p <= lastPage) {
      if (filePages.has(p)) { p++; continue; }
      const runStart = p;
      while (p <= lastPage && !filePages.has(p)) p++;
      const runEnd = p - 1;
      const byteStart = runStart * RANGE_PAGE_SIZE;
      const byteEnd = Math.min(entry.size - 1, (runEnd + 1) * RANGE_PAGE_SIZE - 1);
      const chunk = this._fetchRangeSync(entry, byteStart, byteEnd);
      if (!chunk) return null;
      // Split fetched span into 64 KB cached pages
      for (let rp = runStart; rp <= runEnd; rp++) {
        const relOff = (rp - runStart) * RANGE_PAGE_SIZE;
        const pageLen = Math.min(RANGE_PAGE_SIZE, chunk.length - relOff);
        if (pageLen > 0) {
          filePages.set(rp, chunk.slice(relOff, relOff + pageLen));
        }
      }
    }

    // Fast path: single page
    if (firstPage === lastPage) {
      const pg = filePages.get(firstPage);
      const pgOff = offset - firstPage * RANGE_PAGE_SIZE;
      return pg.subarray(pgOff, pgOff + actualLen);
    }

    // Multi-page assembly
    const out = new Uint8Array(actualLen);
    let dst = 0;
    for (let rp = firstPage; rp <= lastPage; rp++) {
      const pg = filePages.get(rp);
      const pgStart = rp === firstPage ? (offset - rp * RANGE_PAGE_SIZE) : 0;
      const copyLen = Math.min(pg.length - pgStart, actualLen - dst);
      out.set(pg.subarray(pgStart, pgStart + copyLen), dst);
      dst += copyLen;
    }
    return out;
  }

  readFileSync(relPath) {
    const key = (relPath || '').replace(/\\/g, '/').replace(/^\/+|\/+$/g, '').toLowerCase();
    if (this.cache.has(key)) return this.cache.get(key);
    const entry = this.files.get(key);
    if (!entry) return null;

    const opfsFile = this.opfsFiles?.get(key);
    if (opfsFile) {
      const out = this._readBlobSync(opfsFile);
      if (out) {
        if (out.length < 256 * 1024 * 1024) {
          this.cache.set(key, out);
          this.pages.delete(key);
        }
        return out;
      }
      return null;
    }

    // On-demand synchronous binary XHR fallback (works on localhost for Stadium.pak, tracks, skins)
    try {
      const xhr = new XMLHttpRequest();
      xhr.open('GET', this._fileUrl(entry.path), false);
      xhr.overrideMimeType('text/plain; charset=x-user-defined');
      xhr.send(null);
      if (xhr.status >= 200 && xhr.status < 300) {
        const out = decodeBinaryXhrText(xhr.responseText);
        if (out.length < 256 * 1024 * 1024) {
          this.cache.set(key, out);
          this.pages.delete(key);
        }
        return out;
      }
    } catch (e) {
      console.warn('[BrowserVFS] Sync fetch failed for', entry.path, e);
    }
    return null;
  }
}
