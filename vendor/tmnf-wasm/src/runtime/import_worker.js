// Dedicated Web Worker for fast, non-blocking client-side installation into OPFS
// Unpacks the official tmnationsforever_setup.exe (via WASM LZMA1 + Inno 5.2.3 + MSZIP CAB)

import { openInnoSetupInstaller } from './inno_extractor.js';
import { buildManifestFromFileList, writeOpfsFile } from './opfs_store.js';

const GAME_DIR = 'tmnf_game';
const META_DIR = 'tmnf_meta';

self.onmessage = async (ev) => {
  const msg = ev.data || {};
  try {
    if (msg.type === 'import-exe') {
      await handleImportExe(msg.file, msg.lzmaWasmUrl);
    }
  } catch (err) {
    self.postMessage({ type: 'error', message: err?.message || String(err) });
  }
};

async function handleImportExe(file, lzmaWasmUrl) {
  self.postMessage({ type: 'progress', pct: 2, text: 'Reading installer...' });
  const lzmaResp = await fetch(lzmaWasmUrl);
  if (!lzmaResp.ok) throw new Error(`Failed to fetch lzma_dec.wasm (HTTP ${lzmaResp.status})`);
  const lzmaBytes = await lzmaResp.arrayBuffer();

  const reader = {
    size: file.size,
    async readSlice(offset, length) {
      const ab = await file.slice(offset, offset + length).arrayBuffer();
      return new Uint8Array(ab);
    },
  };

  const installer = await openInnoSetupInstaller(reader, lzmaBytes);
  self.postMessage({
    type: 'progress',
    pct: 6,
    text: 'Preparing to unpack game files...',
  });

  const root = await navigator.storage.getDirectory();
  try { await root.removeEntry(GAME_DIR, { recursive: true }); } catch {}
  try { await root.removeEntry(META_DIR, { recursive: true }); } catch {}

  const dirCache = new Map();
  const getDirCached = async (dirPath) => {
    const key = dirPath.toLowerCase();
    if (dirCache.has(key)) return dirCache.get(key);
    const parts = dirPath ? dirPath.split('/').filter(Boolean) : [];
    let cur = await root.getDirectoryHandle(GAME_DIR, { create: true });
    for (const p of parts) {
      cur = await cur.getDirectoryHandle(p, { create: true });
    }
    dirCache.set(key, cur);
    return cur;
  };

  const writeFast = async (relPath, bytes) => {
    const clean = relPath.replace(/\\/g, '/').replace(/^\/+/, '');
    const idx = clean.lastIndexOf('/');
    const parent = idx >= 0 ? clean.slice(0, idx) : '';
    const name = idx >= 0 ? clean.slice(idx + 1) : clean;
    const dir = await getDirCached(parent);
    const fh = await dir.getFileHandle(name, { create: true });
    if (typeof fh.createSyncAccessHandle === 'function') {
      const sah = await fh.createSyncAccessHandle();
      try {
        sah.truncate(0);
        sah.write(bytes, { at: 0 });
      } finally {
        sah.close();
      }
    } else {
      const w = await fh.createWritable();
      await w.write(bytes);
      await w.close();
    }
  };

  const installedList = [];
  let lastReport = 0;
  const t0 = performance.now();

  await installer.extractAll(
    async (relPath, bytes) => {
      await writeFast(relPath, bytes);
      installedList.push({ path: relPath, size: bytes.length });
    },
    (done, total, relPath, totalBytes) => {
      const now = performance.now();
      if (now - lastReport > 120 || done === total) {
        lastReport = now;
        const pct = 8 + (done / Math.max(1, total)) * 88;
        const pctWhole = Math.round((done / Math.max(1, total)) * 100);
        self.postMessage({
          type: 'progress',
          pct,
          text: `Unpacking game files (${pctWhole}%)...`,
        });
      }
    }
  );

  self.postMessage({ type: 'progress', pct: 97, text: 'Finishing setup...' });
  const manifest = buildManifestFromFileList(installedList);
  const meta = {
    version: 1,
    sourceName: file.name,
    installedAt: new Date().toISOString(),
    fileCount: installedList.length,
    totalBytes: installedList.reduce((a, f) => a + f.size, 0),
    ...manifest,
  };

  await writeOpfsFile(root, META_DIR, 'manifest.json', new TextEncoder().encode(JSON.stringify(meta)));
  await writeOpfsFile(root, META_DIR, 'checksum.txt', new TextEncoder().encode(installer.checksumXml));

  const secs = ((performance.now() - t0) / 1000).toFixed(1);
  self.postMessage({
    type: 'done',
    meta,
    secs,
  });
}
