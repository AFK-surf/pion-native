// Dedicated module worker for asynchronous OPFS `FileSystemSyncAccessHandle` writes.
// Keeps blocking disk I/O off the export worker while recycling transferred buffers.

const BUCKET = 'pion-ffmpeg';

let access = null;
let preallocated = 0;
let failed = null;

async function privateStorage(bucket) {
  try {
    let storage = navigator.storage;
    if (bucket) storage = await navigator.storageBuckets.open(BUCKET, {});
    return await storage.getDirectory();
  } catch {
    return null;
  }
}

function describeError(error) {
  const name = error?.name || 'Error';
  const message = error?.message || String(error);
  let wasClosed = false;
  if (name === 'InvalidStateError' && access) {
    try { access.getSize(); } catch (check) { wasClosed = check?.name === 'InvalidStateError'; }
  }
  return { name, message, wasClosed };
}

function closeQuietly() {
  try { access?.close(); } catch {}
  access = null;
}

self.onmessage = async ({ data: msg }) => {
  if (msg.op === 'open') {
    try {
      const root = await privateStorage(msg.target.bucket);
      if (!root) throw new DOMException('Cannot open the temporary directory.', 'NotReadableError');
      if (msg.target.bucket) {
        try {
          await root.getFileHandle(`${msg.target.name}.lock`);
        } catch (error) {
          self.postMessage({ id: msg.id, error: { ...describeError(error), markerLost: true } });
          return;
        }
      }
      const handle = await root.getFileHandle(msg.target.name, { create: true });
      access = await handle.createSyncAccessHandle();
      preallocated = 0;
      failed = null;
      if (msg.reserveBytes > 0 && typeof access.truncate === 'function') {
        try { access.truncate(msg.reserveBytes); preallocated = msg.reserveBytes; } catch { preallocated = 0; }
      }
      self.postMessage({ id: msg.id, ok: true });
    } catch (error) {
      closeQuietly();
      self.postMessage({ id: msg.id, error: describeError(error) });
    }
    return;
  }
  if (msg.op === 'write') {
    if (failed) { self.postMessage({ id: msg.id, error: failed, buf: msg.buf }, [msg.buf]); return; }
    try {
      const view = new Uint8Array(msg.buf, 0, msg.len);
      if (access.write(view, { at: msg.at }) !== msg.len) throw new DOMException('The disk is full.', 'QuotaExceededError');
      self.postMessage({ id: msg.id, ok: true, buf: msg.buf }, [msg.buf]);
    } catch (error) {
      failed = describeError(error);
      self.postMessage({ id: msg.id, error: failed, buf: msg.buf }, [msg.buf]);
    }
    return;
  }
  if (msg.op === 'close') {
    if (failed) { closeQuietly(); self.postMessage({ id: msg.id, error: failed }); return; }
    try {
      if (preallocated > msg.size) access.truncate(msg.size);
      access.flush();
      // Signal flushed before access.close(), which can hang indefinitely after site data is cleared (#664).
      self.postMessage({ id: msg.id, written: true });
      access.close();
      access = null;
      self.postMessage({ id: msg.id, ok: true });
    } catch (error) {
      const described = describeError(error);
      closeQuietly();
      self.postMessage({ id: msg.id, error: described });
    }
    return;
  }
  if (msg.op === 'abort') {
    closeQuietly();
    preallocated = 0;
    failed = null;
    self.postMessage({ id: msg.id, ok: true });
  }
};

self.postMessage({ id: 0, ok: true }); // script loaded
