// Service Worker for static GitHub Pages deployment
// Intercepts /__opfs__/gamedata/* requests (including synchronous XHR byte-range reads from BrowserDiskBackend)
// and serves exact HTTP 206 Partial Content byte slices directly from the browser's Origin Private File System!

const OPFS_PREFIX = '/__opfs__/gamedata/';
const GAME_DIR = 'tmnf_game';

// Cache of case-insensitive directory entries so OPFS path lookups are fast
let opfsRootPromise = null;
const fileHandleCache = new Map(); // lowerRelPath -> FileSystemFileHandle

self.addEventListener('install', (event) => {
  event.waitUntil(self.skipWaiting());
});

self.addEventListener('activate', (event) => {
  event.waitUntil(self.clients.claim());
});

self.addEventListener('message', (event) => {
  if (event.data && event.data.type === 'clear-cache') {
    fileHandleCache.clear();
  }
});

async function resolveOpfsFile(relPath) {
  const key = relPath.toLowerCase();
  const cached = fileHandleCache.get(key);
  if (cached) return cached;

  if (!opfsRootPromise) opfsRootPromise = navigator.storage.getDirectory();
  const root = await opfsRootPromise;
  const gameDir = await root.getDirectoryHandle(GAME_DIR, { create: false });
  const parts = relPath.split('/').filter(Boolean);
  if (parts.length === 0) return null;

  let cur = gameDir;
  for (let i = 0; i < parts.length - 1; i++) {
    const seg = parts[i];
    try {
      cur = await cur.getDirectoryHandle(seg, { create: false });
    } catch {
      // Case-insensitive fallback lookup
      let found = null;
      const segLow = seg.toLowerCase();
      for await (const [name, handle] of cur.entries()) {
        if (handle.kind === 'directory' && name.toLowerCase() === segLow) {
          found = handle;
          break;
        }
      }
      if (!found) return null;
      cur = found;
    }
  }

  const fileName = parts[parts.length - 1];
  let fh = null;
  try {
    fh = await cur.getFileHandle(fileName, { create: false });
  } catch {
    const nameLow = fileName.toLowerCase();
    for await (const [name, handle] of cur.entries()) {
      if (handle.kind === 'file' && name.toLowerCase() === nameLow) {
        fh = handle;
        break;
      }
    }
  }
  if (fh) {
    if (fileHandleCache.size > 4096) fileHandleCache.clear();
    fileHandleCache.set(key, fh);
  }
  return fh;
}

async function handleOpfsGamedataRequest(request, relEncoded) {
  try {
    const relPath = relEncoded.split('/').map(decodeURIComponent).join('/');
    const fh = await resolveOpfsFile(relPath);
    if (!fh) {
      return new Response('Not found in OPFS: ' + relPath, { status: 404 });
    }
    const file = await fh.getFile();
    const rangeHeader = request.headers.get('range');
    if (rangeHeader && file.size > 0) {
      const m = /^bytes=(\d*)-(\d*)$/.exec(rangeHeader.trim());
      if (m) {
        let start = m[1] === '' ? 0 : parseInt(m[1], 10);
        let end = m[2] === '' ? file.size - 1 : parseInt(m[2], 10);
        if (m[1] === '' && m[2] !== '') {
          start = Math.max(0, file.size - end);
          end = file.size - 1;
        }
        if (start >= 0 && start < file.size && end >= start) {
          if (end >= file.size) end = file.size - 1;
          const slice = file.slice(start, end + 1);
          return new Response(slice, {
            status: 206,
            statusText: 'Partial Content',
            headers: {
              'Content-Type': 'application/octet-stream',
              'Accept-Ranges': 'bytes',
              'Content-Range': `bytes ${start}-${end}/${file.size}`,
              'Content-Length': String(end - start + 1),
            },
          });
        }
        return new Response(null, {
          status: 416,
          headers: { 'Content-Range': `bytes */${file.size}` },
        });
      }
    }
    return new Response(file, {
      status: 200,
      headers: {
        'Content-Type': 'application/octet-stream',
        'Accept-Ranges': 'bytes',
        'Content-Length': String(file.size),
      },
    });
  } catch (err) {
    return new Response('OPFS error: ' + String(err), { status: 500 });
  }
}

self.addEventListener('fetch', (event) => {
  const url = new URL(event.request.url);
  const idx = url.pathname.indexOf(OPFS_PREFIX);
  if (idx >= 0) {
    const relEncoded = url.pathname.slice(idx + OPFS_PREFIX.length);
    event.respondWith(handleOpfsGamedataRequest(event.request, relEncoded));
  }
});
