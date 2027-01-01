// The files FFmpeg sees: a `Blob` read in slices, and an output that goes straight to where it is kept.
// Both are nodes of one small emscripten file system, so the bridge opens them by path.

const EIO = 29;
const EPERM = 63;
const EINVAL = 28;
const BLOCK = 1 << 20;
const SEQ_BLOCK = 16 * BLOCK;
const PREF_BLOCK = 8 * BLOCK;
const PREF_SLOTS = 3;
const WRITE_BUF = 16 * BLOCK;
const COMPACT_WRITE_BUF = 4 * BLOCK;
const ASYNC_BUF = 8 * BLOCK;
const ASYNC_MAX_INFLIGHT = 3;
const ASYNC_THRESHOLD = 16 * BLOCK;
const ASYNC_SCRIPT_MS = 10_000;
const JUMP_READ = 32 << 10; // what FFmpeg asks for on its own
// The memory of a block goes back at once. One that is only forgotten stays until the worker next sweeps.
const letGo = (bytes) => bytes?.buffer.transfer?.(0);

/** What an export may take up in memory when the browser can keep it nowhere else. */
export const MEMORY_LIMIT = 1 << 30;

// The last few blocks read. FFmpeg asks for small chunks at a time and goes back and forth between the
// sound and the picture of a file that keeps them apart. Once a caller streams sequentially past
// 2 MiB, switch to larger blocks; copy exports pipeline up to 3 async 8 MiB read-ahead slots (<= 40 MiB read-ahead cache).
class BlobFile {
  constructor(blob) {
    this.blob = blob;
    this.size = blob.size;
    this.reader = new FileReaderSync();
    this.blocks = new Map();
    this.seqStart = -1;
    this.seqBuf = null;
    this.prevSeqStart = -1;
    this.prevSeqBuf = null;
    this.seqEnd = 0;
    this.seqRun = 0;
    this.lastAt = 0;
    this.asyncPrefetch = false;
    this.prefLimit = PREF_SLOTS;
    this.pref = [];
    this.prefGen = 0;
    this.readEnd = -1;
    this.ahead = 0;
  }

  enablePrefetch(compact = false) {
    this.asyncPrefetch = true;
    this.prefLimit = compact ? 1 : PREF_SLOTS;
  }

  settle() {
    if (this.seqBuf === null || this.pref.length === 0) return null;
    const head = this.pref[0];
    const seqEnd = this.seqStart + this.seqBuf.length;
    if (head.start !== seqEnd || head.buf !== null || head.promise === null) return null;
    if (seqEnd - this.lastAt <= (this.seqBuf.length >> 1)) return head.promise;
    return null;
  }

  /** Forgets what was read, up to 40 MiB (32 MiB without prefetch), where nothing more is for now: what is asked for next is read again. */
  rest() {
    this.resetSeq();
    this.clearBlocks();
  }

  clearBlocks() {
    for (const bytes of this.blocks.values()) letGo(bytes);
    this.blocks.clear();
  }

  resetSeq() {
    letGo(this.seqBuf);
    letGo(this.prevSeqBuf);
    this.seqStart = -1;
    this.seqBuf = null;
    this.prevSeqStart = -1;
    this.prevSeqBuf = null;
    this.dropPrefetch();
    this.seqRun = 0;
  }

  dropPrefetch() {
    this.prefGen++;
    for (const slot of this.pref) letGo(slot.buf);
    this.pref = [];
  }

  fillPrefetch() {
    if (!this.asyncPrefetch || this.seqBuf === null || typeof this.blob.arrayBuffer !== 'function') return;
    let next = this.pref.length > 0 ? this.pref[this.pref.length - 1].end : this.seqStart + this.seqBuf.length;
    while (this.pref.length < this.prefLimit && next < this.size) {
      const start = next;
      const end = Math.min(this.size, start + PREF_BLOCK);
      const gen = this.prefGen;
      const slot = { start, end, buf: null, promise: null };
      slot.promise = this.blob.slice(start, end).arrayBuffer().then((buf) => {
        if (this.prefGen === gen && this.pref.includes(slot)) {
          slot.buf = new Uint8Array(buf);
          slot.promise = null;
        } else {
          buf.transfer?.(0); // it comes too late
        }
      }, () => {
        if (this.prefGen === gen) {
          const idx = this.pref.indexOf(slot);
          if (idx >= 0) this.pref.splice(idx, 1);
        }
      });
      this.pref.push(slot);
      next = end;
    }
  }

  enterSeq(at) {
    this.rest();
    const base = Math.floor(at / BLOCK) * BLOCK;
    const span = this.asyncPrefetch ? PREF_BLOCK : SEQ_BLOCK;
    const end = Math.min(this.size, base + span);
    this.seqStart = base;
    this.seqBuf = new Uint8Array(this.reader.readAsArrayBuffer(this.blob.slice(base, end)));
    this.lastAt = at;
    this.fillPrefetch();
  }

  readSeqSlice(at) {
    if (at >= this.seqStart && at < this.seqStart + this.seqBuf.length) {
      if (at > this.lastAt) this.lastAt = at;
      return this.seqBuf.subarray(at - this.seqStart);
    }
    if (this.prevSeqBuf !== null && at >= this.prevSeqStart && at < this.prevSeqStart + this.prevSeqBuf.length) {
      return this.prevSeqBuf.subarray(at - this.prevSeqStart);
    }
    const seqEnd = this.seqStart + this.seqBuf.length;
    const span = this.asyncPrefetch ? PREF_BLOCK : SEQ_BLOCK;
    if (at >= seqEnd && at < seqEnd + span) {
      letGo(this.prevSeqBuf);
      this.prevSeqStart = this.seqStart;
      this.prevSeqBuf = this.seqBuf;
      this.seqBuf = null; // the next one may fail to be read
      const hitIdx = this.pref.findIndex((s) => s.buf !== null && at >= s.start && at < s.start + s.buf.length);
      if (hitIdx >= 0) {
        for (let i = 0; i < hitIdx; i++) letGo(this.pref[i].buf);
        const hit = this.pref[hitIdx];
        this.pref.splice(0, hitIdx + 1);
        this.seqStart = hit.start;
        this.seqBuf = hit.buf;
      } else {
        this.dropPrefetch();
        const base = Math.floor(at / BLOCK) * BLOCK;
        const end = Math.min(this.size, base + span);
        this.seqStart = base;
        this.seqBuf = new Uint8Array(this.reader.readAsArrayBuffer(this.blob.slice(base, end)));
      }
      this.lastAt = at;
      this.fillPrefetch();
      return this.seqBuf.subarray(at - this.seqStart);
    }
    this.resetSeq();
    return null;
  }

  block(i) {
    let data = this.blocks.get(i);
    if (data === undefined) {
      data = new Uint8Array(this.reader.readAsArrayBuffer(this.blob.slice(i * BLOCK, (i + 1) * BLOCK)));
      if (this.blocks.size >= 8) {
        const [oldest, bytes] = this.blocks.entries().next().value;
        this.blocks.delete(oldest);
        letGo(bytes);
      }
    } else {
      this.blocks.delete(i);
    }
    this.blocks.set(i, data);
    return data;
  }

  read(buffer, offset, length, position) {
    // A large request is given in full only to who reads on: a file that keeps sound and picture apart jumps all the time.
    this.ahead = position === this.readEnd ? Math.min(Math.max(2 * this.ahead, JUMP_READ), length) : JUMP_READ;
    length = Math.min(length, this.ahead);
    let done = 0;
    while (done < length && position + done < this.size) {
      const at = position + done;
      let part = null;
      if (this.seqBuf !== null) {
        const view = this.readSeqSlice(at);
        if (view !== null) part = view.subarray(0, length - done);
      }
      if (part === null) {
        if (this.seqRun >= 2 * BLOCK && at >= this.seqEnd && at <= this.seqEnd + BLOCK) {
          this.enterSeq(at);
          part = this.seqBuf.subarray(at - this.seqStart, (at - this.seqStart) + length - done);
        } else {
          const data = this.block(Math.floor(at / BLOCK));
          part = data.subarray(at % BLOCK, (at % BLOCK) + length - done);
          if (at >= this.seqEnd && at <= this.seqEnd + BLOCK) {
            this.seqRun += part.length;
            this.seqEnd = Math.max(this.seqEnd, at + part.length);
          } else if (at < this.seqEnd - 2 * BLOCK || at > this.seqEnd + BLOCK) {
            this.seqRun = part.length;
            this.seqEnd = at + part.length;
          }
        }
      }
      if (part.length === 0) break;
      buffer.set(part, offset + done);
      done += part.length;
    }
    this.readEnd = position + done;
    return done;
  }
}

/** Mounts `/media` and returns `add(name, file)`, where `file` has `size` and `read` or `write`. */
export function mountFiles(FS) {
  const now = new Date(0);
  const deny = () => {
    throw new FS.ErrnoError(EPERM);
  };
  const nodeOps = {
    getattr: (node) => ({
      dev: 1, ino: node.id, mode: node.mode, nlink: 1, uid: 0, gid: 0, rdev: 0,
      size: node.file ? node.file.size : 0, atime: now, mtime: now, ctime: now, blksize: 4096, blocks: 0,
    }),
    setattr: () => {}, // O_TRUNC: an output starts out empty
    lookup: (parent, name) => {
      throw new FS.ErrnoError(44); // ENOENT
    },
    mknod: deny, rename: deny, unlink: deny, rmdir: deny, symlink: deny,
    readdir: () => ['.', '..'],
  };
  const guard = (node, work) => {
    try {
      return work(node.file);
    } catch (error) {
      node.failure ??= error;
      throw new FS.ErrnoError(EIO);
    }
  };
  const streamOps = {
    read: (stream, buffer, offset, length, position) =>
      guard(stream.node, (file) => file.read(new Uint8Array(buffer.buffer), offset, length, position)),
    write: (stream, buffer, offset, length, position) =>
      guard(stream.node, (file) => {
        file.write(new Uint8Array(buffer.buffer, offset, length), position);
        return length;
      }),
    llseek: (stream, offset, whence) => {
      const at = offset + (whence === 1 ? stream.position : whence === 2 ? stream.node.file.size : 0);
      if (at < 0) throw new FS.ErrnoError(EINVAL);
      return at;
    },
  };
  const node = (parent, name, mode, file) => {
    const n = FS.createNode(parent, name, mode);
    n.node_ops = nodeOps;
    n.stream_ops = streamOps;
    n.file = file;
    return n;
  };
  let root;
  const type = { mount: () => (root = node(null, '/', 0o40777, null)) };
  FS.mkdir('/media');
  FS.mount(type, {}, '/media');
  let count = 0;
  return {
    /** The path under which FFmpeg opens `file`. */
    add(file) {
      const name = `f${++count}`;
      const n = node(root, name, 0o100777, file);
      return {
        path: `/media/${name}`,
        file,
        remove: () => {
          file.rest?.();
          FS.destroyNode(n);
        },
        /** What the browser said when a read or write of it failed, which FFmpeg only knows as an I/O error. */
        takeFailure() {
          const { failure = null } = n;
          n.failure = null;
          return failure;
        },
      };
    },
  };
}

export const inputFile = (blob) => new BlobFile(blob);

// The outputs. `write` copies what it is given; `settle` gives a promise while too much is left to be written;
// `close` completes the file; `abort` leaves nothing behind.

class HandleOutput {
  static async open(handle) {
    const out = new HandleOutput();
    out.handle = handle;
    out.stream = await handle.createWritable();
    return out;
  }

  size = 0;
  kind = 'disk';
  waiting = 0;
  chain = Promise.resolve();
  error = null;
  held = new Uint8Array(4 * BLOCK);
  heldAt = 0;
  heldSize = 0;

  write(bytes, position) {
    if (this.error) throw this.error;
    if (position !== this.heldAt + this.heldSize || this.heldSize + bytes.length > this.held.length) {
      this.send();
      this.heldAt = position;
    }
    if (bytes.length > this.held.length) {
      this.put(bytes.slice(), position);
      this.heldAt = position + bytes.length;
    } else {
      this.held.set(bytes, this.heldSize);
      this.heldSize += bytes.length;
    }
    this.size = Math.max(this.size, position + bytes.length);
  }

  send() {
    if (this.heldSize > 0) this.put(this.held.slice(0, this.heldSize), this.heldAt);
    this.heldAt += this.heldSize;
    this.heldSize = 0;
  }

  put(data, position) {
    this.waiting += data.length;
    this.chain = this.chain
      .then(() => this.error ?? this.stream.write({ type: 'write', position, data }))
      .catch((error) => {
        this.error ??= error;
      })
      .then(() => {
        this.waiting -= data.length;
      });
  }

  settle() {
    if (this.error) throw this.error;
    return this.waiting > 16 * BLOCK ? this.chain : null;
  }

  async close() {
    this.send();
    await this.chain;
    if (this.error) throw this.error;
    await this.stream.close();
    return this.handle.getFile();
  }

  async abort() {
    this.error ??= new Error('The export was given up.'); // what still waits is not written
    await this.chain;
    await this.stream.abort().catch(() => {});
  }
}

const PREFIX = 'pion-ffmpeg-export-'; // of nothing that the page itself would keep there

// Keep temporary files apart from the page's data where possible. After site
// data is cleared, old and new default buckets can still share a directory on
// disk in Chromium 149. Closing an old writer can then destroy a NEW file in
// another tab. Named buckets get a separate directory on each creation.
const BUCKET = 'pion-ffmpeg';

async function privateStorage(bucket, creating = false) {
  try {
    let storage = navigator.storage;
    if (bucket) {
      // Keep any protection the page already has. Never ask for permission here.
      const keep = creating && await storage.persisted?.().catch(() => false);
      storage = await navigator.storageBuckets.open(BUCKET, keep ? { persisted: true } : {});
    }
    return await storage.getDirectory();
  } catch {
    return null;
  }
}

// A stuck filesystem must not keep the page waiting for a file or its lock forever.
export async function storageReply(work, ms, signal) {
  let timer;
  let cancel;
  try {
    const deadline = new Promise((_, reject) => {
      timer = setTimeout(() => reject(new DOMException('Storage did not answer.', 'TimeoutError')), ms);
      cancel = () => reject(signal.reason);
      if (signal?.aborted) cancel();
      else signal?.addEventListener('abort', cancel);
    });
    return await Promise.race([work, deadline]);
  } finally {
    clearTimeout(timer);
    signal?.removeEventListener('abort', cancel);
  }
}

// Ask for the current root at removal. After the browser clears a site, using an old
// bucket's directory handle can make Chromium 149 discard the new directory too.
async function removePrivate({ name, bucket }) {
  const root = await privateStorage(bucket);
  if (root) await root.removeEntry(name);
}

// Use the current directory even for a file already held by the page. After a
// bucket change, merely reading an old handle may affect a new file on disk.
async function privateFile({ name, bucket }) {
  const root = await privateStorage(bucket);
  if (!root) throw new DOMException('The file is no longer available.', 'NotReadableError');
  const handle = await root.getFileHandle(name);
  return handle.getFile();
}

// After site data is cleared, Web Locks can still refer to the old default bucket.
// Keep a zero-byte file open for writing in the same bucket as each export. A sweep
// cannot remove it while the page holds the writer, even from a newly opened tab.
const marker = (name) => name + '.lock';

// A page may keep just the File (even a URL made from it) after closing the
// engine. Its marker must survive collection of the engine and the result.
const writers = new Set();

async function mark(name) {
  if (!navigator.storageBuckets || !globalThis.FileSystemFileHandle?.prototype.createWritable) return null;
  const root = await privateStorage(true, true);
  if (!root) return null;
  const file = await root.getFileHandle(marker(name), { create: true });
  let writer;
  try {
    writer = await file.createWritable();
    // A sweep can remove the marker between creating it and opening the writer.
    // The writer now holds this name, so restore the entry before publishing it.
    await root.getFileHandle(marker(name), { create: true });
    writers.add(writer);
    return writer;
  } catch (error) {
    if (writer) await storageReply(writer.abort(), 5000).catch(() => {});
    await removePrivate({ name: marker(name), bucket: true }).catch(() => {});
    throw error;
  }
}

/** Reserve a private file for an export or a denoised soundtrack. Null without such storage. */
export async function reserve(format) {
  const name = `${PREFIX}${crypto.randomUUID()}.${format}`;
  const writer = await mark(name).catch(() => null);
  const target = { name, bucket: !!writer };
  let free;
  if (!writer) {
    if (!navigator.locks || !(await privateStorage(false))) return null;
    free = await new Promise((held, failed) => {
      navigator.locks.request(name, () => new Promise((resolve) => held(resolve))).catch(failed);
    });
  }
  const remove = async () => {
    // A worker that was ended keeps the file for a moment more. The next sweep collects any leftovers.
    for (let wait = 10; wait < 2000; wait *= 2) {
      try {
        await removePrivate(target);
        return;
      } catch (error) {
        if (error.name !== 'NoModificationAllowedError' && error.name !== 'InvalidStateError') return;
      }
      await new Promise((resolve) => setTimeout(resolve, wait));
    }
  };
  let released;
  const release = async () => {
    try {
      await storageReply(remove(), 5000);
    } finally {
      if (writer) {
        writers.delete(writer);
        await storageReply(writer.abort(), 5000);
        await storageReply(removePrivate({ name: marker(name), bucket: true }), 5000);
      } else free();
    }
  };
  const letGo = () => (released ??= release().catch(() => {}));
  return { target, letGo, file: () => privateFile(target) };
}

/** Remove private files left behind by closed pages. Take the list before checking who holds them. */
export async function sweepPrivate(root = null, bucket = false, ours = null) {
  if (!root) {
    // Older versions used the default bucket. Do not create a new one just to sweep it.
    const old = await privateStorage(false);
    if (old && navigator.locks) await sweepPrivate(old);
    if (!(await navigator.storageBuckets?.keys())?.includes(BUCKET)) return;
    const own = await privateStorage(true);
    if (own) await sweepPrivate(own, true);
    return;
  }
  const names = new Set();
  for await (const name of root.keys()) if (name.startsWith(PREFIX)) names.add(name);
  if (!names.size) return;
  if (!bucket) {
    const { held } = await navigator.locks.query();
    // A fresh worker may be in a different lock group from its page after a reset.
    const live = new Set(held.map((lock) => lock.name));
    if (ours && !live.has(ours)) return;
    for (const name of names) if (!live.has(name)) await root.removeEntry(name).catch(() => {});
    return;
  }
  // Chromium may list the writer's swap file too. Collect the whole group
  // only after removing its marker. Each reservation has a unique name.
  const groups = new Map();
  for (const name of names) {
    const [data] = name.split('.lock', 1);
    if (!groups.has(data)) groups.set(data, []);
    if (name !== marker(data)) groups.get(data).push(name);
  }
  for (const [data, files] of groups) {
    try {
      await root.removeEntry(marker(data));
    } catch (error) {
      if (error.name !== 'NotFoundError') continue; // still open or cannot tell
    }
    for (const name of files) await root.removeEntry(name).catch(() => {});
  }
}

// A file of the origin's own storage: on disk, but the browser has to hand it over as a download.
class PrivateOutput {
  static async open(root, target, { reserveBytes = 0, compact = false } = {}) {
    await sweepPrivate(root, target.bucket, target.name);
    if (target.bucket) await root.getFileHandle(marker(target.name)); // a new bucket lost our reservation
    if (!compact && reserveBytes >= ASYNC_THRESHOLD && typeof Worker === 'function') {
      try {
        return await AsyncPrivateOutput.open(target, reserveBytes);
      } catch (error) {
        if (error?.markerLost) throw error;
        // Nested module workers may be unavailable (e.g. restricted CSP/Safari); fall back to sync OPFS writes.
      }
    }
    const out = Object.assign(new PrivateOutput(), {
      target,
      writeBufSize: compact ? COMPACT_WRITE_BUF : WRITE_BUF,
    });
    try {
      const handle = await root.getFileHandle(target.name, { create: true });
      out.access = await handle.createSyncAccessHandle();
      if (reserveBytes > 0 && typeof out.access.truncate === 'function') {
        try {
          out.access.truncate(reserveBytes);
          out.preallocated = reserveBytes;
        } catch {
          out.preallocated = 0;
        }
      }
      return out;
    } catch (error) {
      await out.abort();
      throw error;
    }
  }

  size = 0;
  preallocated = 0;
  writeBufSize = WRITE_BUF;
  kind = 'private';
  held = null;
  heldAt = 0;
  heldSize = 0;

  flush() {
    if (this.heldSize === 0) return;
    const need = this.heldSize;
    const at = this.heldAt;
    const written = this.access.write(this.held.subarray(0, need), { at });
    this.heldAt = at + need;
    this.heldSize = 0;
    if (written !== need) throw new DOMException('The disk is full.', 'QuotaExceededError');
  }

  write(bytes, position) {
    this.held ??= new Uint8Array(this.writeBufSize);
    if (position !== this.heldAt + this.heldSize || this.heldSize + bytes.length > this.held.length) {
      this.flush();
      this.heldAt = position;
    }
    if (bytes.length >= this.held.length) {
      if (this.access.write(bytes, { at: position }) !== bytes.length) {
        throw new DOMException('The disk is full.', 'QuotaExceededError');
      }
      this.heldAt = position + bytes.length;
    } else {
      this.held.set(bytes, this.heldSize);
      this.heldSize += bytes.length;
    }
    this.size = Math.max(this.size, position + bytes.length);
  }

  settle() {}

  async close(onWritten) {
    this.flush();
    letGo(this.held);
    this.held = null;
    if (this.preallocated > this.size && typeof this.access.truncate === 'function') {
      this.access.truncate(this.size);
    }
    this.access.flush();
    // A large flush may take longer than the wait for a reply. close() itself
    // can block indefinitely after the browser has removed the storage bucket.
    onWritten?.();
    this.access.close();
    this.access = null;
    return privateFile(this.target);
  }

  // Clearing site data can close the handle behind our back. InvalidStateError alone
  // is not enough: it may also have come from a codec or a different file.
  wasClosed(error) {
    if (error.name !== 'InvalidStateError' || !this.access) return false;
    try {
      this.access.getSize();
      return false;
    } catch (e) {
      return e.name === 'InvalidStateError';
    }
  }

  async abort() {
    letGo(this.held);
    this.held = null;
    this.heldSize = 0;
    this.access?.close();
    this.access = null;
    await removePrivate(this.target).catch(() => {});
  }
}

class AsyncPrivateOutput {
  static async open(target, reserveBytes) {
    const out = Object.assign(new AsyncPrivateOutput(), { target });
    // Inline `new URL(...)` inside `new Worker(...)` so Vite/bundlers recognize it as a module worker.
    out.worker = new Worker(new URL('./opfs-writer.js', import.meta.url), { type: 'module' });
    out.worker.onmessage = (event) => out.onReply(event.data);
    out.worker.onerror = (event) => out.fail(new Error(event?.message || 'OPFS writer worker failed.'));
    let timer;
    try {
      // Wait only until the script announces itself; never time out `open` itself, or a slow disk could leave it holding the file lock.
      await new Promise((resolve, reject) => {
        out.pending.set(0, { resolve, reject });
        timer = setTimeout(() => reject(new Error('The OPFS writer did not load.')), ASYNC_SCRIPT_MS);
      });
      clearTimeout(timer);
      timer = undefined;
      await out.send('open', { target, reserveBytes });
      return out;
    } catch (error) {
      out.cleanupWorker();
      throw error;
    } finally {
      clearTimeout(timer);
    }
  }

  size = 0;
  kind = 'private';
  worker = null;
  workerDead = false;
  held = null;
  heldAt = 0;
  heldSize = 0;
  pool = [];
  nextId = 1;
  pending = new Map();
  inflight = 0;
  error = null;
  closedByStorage = false;
  waiters = [];

  wake() {
    if (this.waiters.length === 0) return;
    const list = this.waiters;
    this.waiters = [];
    for (const done of list) done();
  }

  fail(error) {
    this.workerDead = true;
    this.error ??= error;
    for (const entry of this.pending.values()) entry.reject(this.error);
    this.pending.clear();
    this.inflight = 0;
    this.wake();
  }

  onReply(msg) {
    const entry = this.pending.get(msg.id);
    if (!entry) {
      if (msg.buf) msg.buf.transfer?.(0);
      return;
    }
    if (msg.written) {
      entry.onWritten?.();
      entry.onWritten = null;
      return;
    }
    this.pending.delete(msg.id);
    if (msg.buf) {
      if (!this.error && msg.buf.byteLength === ASYNC_BUF && this.pool.length < ASYNC_MAX_INFLIGHT + 1) {
        this.pool.push(new Uint8Array(msg.buf));
      } else {
        msg.buf.transfer?.(0);
      }
    }
    if (msg.error) {
      const err = new DOMException(msg.error.message, msg.error.name);
      if (msg.error.wasClosed) this.closedByStorage = true;
      if (msg.error.markerLost) err.markerLost = true;
      this.error ??= err;
      entry.reject(err);
    } else {
      entry.resolve();
    }
    if (entry.isWrite) {
      this.inflight = Math.max(0, this.inflight - 1);
      if (this.inflight < ASYNC_MAX_INFLIGHT || this.inflight === 0 || this.error) this.wake();
    }
  }

  send(op, payload, transfer = [], isWrite = false, onWritten = null) {
    if (!this.worker) return Promise.reject(this.error ?? new Error('OPFS writer is closed.'));
    if (this.error && op !== 'abort') return Promise.reject(this.error);
    const id = this.nextId++;
    if (isWrite) this.inflight++;
    return new Promise((resolve, reject) => {
      this.pending.set(id, { resolve, reject, isWrite, onWritten });
      this.worker.postMessage({ id, op, ...payload }, transfer);
    });
  }

  alloc(minSize) {
    if (minSize <= ASYNC_BUF && this.pool.length > 0) return this.pool.pop();
    return new Uint8Array(Math.max(ASYNC_BUF, minSize));
  }

  flush() {
    if (this.heldSize === 0) return;
    const buf = this.held;
    const len = this.heldSize;
    const at = this.heldAt;
    this.held = null;
    this.heldAt = at + len;
    this.heldSize = 0;
    this.send('write', { buf: buf.buffer, len, at }, [buf.buffer], true).catch(() => {});
  }

  write(bytes, position) {
    if (this.error) throw this.error;
    if (this.held !== null && (position !== this.heldAt + this.heldSize || this.heldSize + bytes.length > this.held.length)) {
      this.flush();
    }
    if (this.held === null) {
      this.held = this.alloc(bytes.length);
      this.heldAt = position;
      this.heldSize = 0;
    }
    this.held.set(bytes, this.heldSize);
    this.heldSize += bytes.length;
    if (this.heldSize >= ASYNC_BUF) this.flush();
    this.size = Math.max(this.size, position + bytes.length);
  }

  settle() {
    if (this.error) throw this.error;
    if (this.inflight >= ASYNC_MAX_INFLIGHT) {
      return new Promise((resolve) => this.waiters.push(resolve)).then(() => {
        if (this.error) throw this.error;
      });
    }
    return null;
  }

  cleanupWorker() {
    letGo(this.held);
    this.held = null;
    this.heldSize = 0;
    for (const buf of this.pool) letGo(buf);
    this.pool = [];
    if (this.worker) {
      this.worker.onmessage = null;
      this.worker.onerror = null;
      this.worker.terminate();
      this.worker = null;
    }
    this.pending.clear();
    this.inflight = 0;
    this.wake();
  }

  async close(onWritten) {
    try {
      this.flush();
      while (this.inflight > 0 && !this.error) {
        await new Promise((resolve) => this.waiters.push(resolve));
      }
      if (this.error) throw this.error;
      await this.send('close', { size: this.size }, [], false, onWritten);
    } finally {
      this.cleanupWorker();
    }
    return privateFile(this.target);
  }

  wasClosed(error) {
    return Boolean(this.closedByStorage && error?.name === 'InvalidStateError');
  }

  async abort() {
    this.error ??= new Error('The export was given up.');
    letGo(this.held);
    this.held = null;
    this.heldSize = 0;
    if (this.worker && !this.workerDead) {
      // No timeout here: an in-flight write keeps the file locked in Chrome even after terminate(),
      // which would break a retry reusing the same name; cancellation has its own 5 s page deadline.
      try { await this.send('abort', {}); } catch {}
    }
    this.cleanupWorker();
    await removePrivate(this.target).catch(() => {});
  }
}

const TYPES = { mp4: 'video/mp4', gif: 'image/gif', wav: 'audio/wav' };

class MemoryOutput {
  size = 0;
  kind = 'memory';
  blocks = [];

  constructor(format) {
    this.type = TYPES[format];
  }

  write(bytes, position) {
    if (position + bytes.length > MEMORY_LIMIT) throw new DOMException('The memory limit is reached.', 'QuotaExceededError');
    for (let done = 0; done < bytes.length; ) {
      const at = position + done;
      const i = Math.floor(at / BLOCK);
      const part = bytes.subarray(done, done + BLOCK - (at % BLOCK));
      (this.blocks[i] ??= new Uint8Array(BLOCK)).set(part, at % BLOCK);
      done += part.length;
    }
    this.size = Math.max(this.size, position + bytes.length);
  }

  settle() {}

  async close() {
    const parts = Array.from({ length: Math.ceil(this.size / BLOCK) }, (_, i) =>
      (this.blocks[i] ?? new Uint8Array(BLOCK)).subarray(0, Math.min(BLOCK, this.size - i * BLOCK)));
    this.blocks = [];
    return new Blob(parts, { type: this.type });
  }

  async abort() {
    this.blocks = [];
  }
}

/** The best place for an export, an `mp4` or a `gif`: the file the person chose, else `target` in private storage, else memory. */
export async function openOutput(handle, target, only, format = 'mp4', options = {}) {
  if (handle) return HandleOutput.open(handle);
  if (!target || only === 'memory' || !globalThis.FileSystemFileHandle?.prototype.createSyncAccessHandle) return new MemoryOutput(format);
  try {
    const root = await privateStorage(target.bucket);
    if (!root) throw new DOMException('Cannot open the temporary directory.', 'NotReadableError');
    return await PrivateOutput.open(root, target, options);
  } catch (error) {
    if (error.name === 'NotFoundError' || error.name === 'NotReadableError') {
      throw Object.assign(new Error(error.message, { cause: error }), { outside: 'storage' });
    }
    throw error;
  }
}
