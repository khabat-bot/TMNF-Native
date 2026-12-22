// Origin Private File System (OPFS) persistence layer for static GitHub Pages deployment
// Stores:
//   - tmnf_game/      : user-provided extracted TrackMania files (zero copyrighted assets hosted)
//   - tmnf_meta/      : manifest.json + precomputed Config\checksum.txt XML
//   - tmnf_userdata/  : player profile, medals, replays, settings (replaces /api/userdata)

const GAME_DIR = 'tmnf_game';
const META_DIR = 'tmnf_meta';
const USER_DIR = 'tmnf_userdata';

export function isBootFile(relPath, size) {
  const low = relPath.toLowerCase();
  return (
    low === 'tmforever.exe' ||
    low === 'd3dx9_30.dll' ||
    low === 'nadeo.ini' ||
    low === 'gamedata/gfxdeviceperfs.txt' ||
    low === 'gamedata/nationslist.xml' ||
    low === 'gamedata/translations/en/en.mo' ||
    low === 'packs/packlist.dat' ||
    low === 'packs/resource.pak' ||
    low === 'packs/game.pak' ||
    low.startsWith('gamedata/menu/') ||
    low.startsWith('gamedata/menuforever/') ||
    low.startsWith('gamedata/skins/avatars/flags/') ||
    (low.startsWith('gamedata/interface/') && size <= 1500000) ||
    low.endsWith('.constructioncampaign.gbx') ||
    (low.startsWith('gamedata/tracks/campaigns/') && low.endsWith('.challenge.gbx'))
  );
}

// Build directory/file manifest matching BrowserDiskBackend's expected format
export function buildManifestFromFileList(fileList) {
  // fileList: [{ path: 'GameData/...', size: number }]
  const dirsMap = new Map(); // lowerDir -> Map<lowerName, { name, isDir, size }>
  const files = {};
  const bootFiles = [];

  const ensureDir = (dirPath) => {
    const low = dirPath.toLowerCase();
    if (!dirsMap.has(low)) dirsMap.set(low, new Map());
    if (dirPath !== '') {
      const idx = dirPath.lastIndexOf('/');
      const parent = idx >= 0 ? dirPath.slice(0, idx) : '';
      const name = idx >= 0 ? dirPath.slice(idx + 1) : dirPath;
      ensureDir(parent);
      const pm = dirsMap.get(parent.toLowerCase());
      if (!pm.has(name.toLowerCase())) {
        pm.set(name.toLowerCase(), { name, isDir: true, size: 0 });
      }
    }
  };
  ensureDir('');

  for (const item of fileList) {
    const cleanPath = item.path.replace(/\\/g, '/').replace(/^\/+/, '');
    if (!cleanPath) continue;
    const idx = cleanPath.lastIndexOf('/');
    const parent = idx >= 0 ? cleanPath.slice(0, idx) : '';
    const name = idx >= 0 ? cleanPath.slice(idx + 1) : cleanPath;
    ensureDir(parent);
    dirsMap.get(parent.toLowerCase()).set(name.toLowerCase(), {
      name,
      isDir: false,
      size: item.size,
    });
    files[cleanPath.toLowerCase()] = { path: cleanPath, size: item.size };
    if (isBootFile(cleanPath, item.size)) {
      bootFiles.push(cleanPath);
    }
  }

  const dirs = {};
  for (const [k, m] of dirsMap.entries()) {
    dirs[k] = Array.from(m.values());
  }
  return { dirs, files, bootFiles };
}

async function getNestedDir(root, relParts, create = false) {
  let cur = root;
  for (const part of relParts) {
    if (!part) continue;
    cur = await cur.getDirectoryHandle(part, { create });
  }
  return cur;
}

export async function writeOpfsFile(root, subDir, relPath, data) {
  const parts = relPath.replace(/\\/g, '/').split('/').filter(Boolean);
  const name = parts.pop();
  const dir = await getNestedDir(root, [subDir, ...parts], true);
  const fh = await dir.getFileHandle(name, { create: true });
  const bytes = data instanceof Uint8Array ? data : new Uint8Array(data);
  if (typeof fh.createSyncAccessHandle === 'function') {
    const sah = await fh.createSyncAccessHandle();
    try {
      sah.truncate(0);
      sah.write(bytes, { at: 0 });
      sah.flush();
    } finally {
      sah.close();
    }
  } else {
    const w = await fh.createWritable();
    await w.write(bytes);
    await w.close();
  }
}

export async function readOpfsFile(root, subDir, relPath) {
  try {
    const parts = relPath.replace(/\\/g, '/').split('/').filter(Boolean);
    const name = parts.pop();
    const dir = await getNestedDir(root, [subDir, ...parts], false);
    const fh = await dir.getFileHandle(name, { create: false });
    const f = await fh.getFile();
    return new Uint8Array(await f.arrayBuffer());
  } catch {
    return null;
  }
}

export async function deleteOpfsFile(root, subDir, relPath) {
  try {
    const parts = relPath.replace(/\\/g, '/').split('/').filter(Boolean);
    const name = parts.pop();
    const dir = await getNestedDir(root, [subDir, ...parts], false);
    await dir.removeEntry(name);
  } catch {}
}

export async function loadInstalledGameMeta() {
  const root = await navigator.storage.getDirectory();
  const raw = await readOpfsFile(root, META_DIR, 'manifest.json');
  if (!raw) return null;
  try {
    const meta = JSON.parse(new TextDecoder().decode(raw));
    if (!meta || !meta.files || !meta.files['tmforever.exe']) return null;
    return meta;
  } catch {
    return null;
  }
}

export async function loadChecksumCacheXml() {
  const root = await navigator.storage.getDirectory();
  const raw = await readOpfsFile(root, META_DIR, 'checksum.txt');
  return raw ? new TextDecoder().decode(raw) : '';
}

export async function readGameBinary(relPath) {
  const root = await navigator.storage.getDirectory();
  return readOpfsFile(root, GAME_DIR, relPath);
}

// Walk tmnf_game/ once on launch and return Map<lowerRelPath, File> of lightweight disk-backed File handles.
// No file bytes are loaded into RAM; BrowserDiskBackend uses File.slice() + Blob URL sync XHR for instant
// on-demand random-access reads directly from OPFS (works reliably on every browser without Service Worker sync-XHR limits).
export async function openAllOpfsGameFiles() {
  const root = await navigator.storage.getDirectory();
  const gameRoot = await root.getDirectoryHandle(GAME_DIR, { create: false });
  const fileMap = new Map();
  const walk = async (dirHandle, prefix) => {
    const tasks = [];
    for await (const [name, handle] of dirHandle.entries()) {
      const rel = prefix ? `${prefix}/${name}` : name;
      if (handle.kind === 'directory') {
        tasks.push(walk(handle, rel));
      } else {
        tasks.push(handle.getFile().then((f) => fileMap.set(rel.toLowerCase(), f)));
      }
    }
    await Promise.all(tasks);
  };
  await walk(gameRoot, '');
  return fileMap;
}

export async function loadAllUserDataFiles() {
  const root = await navigator.storage.getDirectory();
  const out = [];
  let userRoot;
  try {
    userRoot = await root.getDirectoryHandle(USER_DIR, { create: false });
  } catch {
    return out;
  }
  const walk = async (dirHandle, prefix) => {
    for await (const [name, handle] of dirHandle.entries()) {
      const rel = prefix ? `${prefix}/${name}` : name;
      if (handle.kind === 'directory') {
        await walk(handle, rel);
      } else {
        const f = await handle.getFile();
        out.push({ path: rel, bytes: new Uint8Array(await f.arrayBuffer()) });
      }
    }
  };
  await walk(userRoot, '');
  return out;
}

export async function saveUserDataFile(relPath, bytes) {
  const root = await navigator.storage.getDirectory();
  await writeOpfsFile(root, USER_DIR, relPath, bytes);
}

export async function removeUserDataFile(relPath) {
  const root = await navigator.storage.getDirectory();
  await deleteOpfsFile(root, USER_DIR, relPath);
}

export async function clearInstalledGameData(clearUserSaves = false) {
  const root = await navigator.storage.getDirectory();
  try { await root.removeEntry(GAME_DIR, { recursive: true }); } catch {}
  try { await root.removeEntry(META_DIR, { recursive: true }); } catch {}
  if (clearUserSaves) {
    try { await root.removeEntry(USER_DIR, { recursive: true }); } catch {}
  }
}
