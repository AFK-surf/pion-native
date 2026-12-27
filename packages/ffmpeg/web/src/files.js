// The files FFmpeg sees: a `Blob` read in slices, and an output that goes straight to where it is kept.
// Both are nodes of one small emscripten file system, so the bridge opens them by path.

const EIO = 29;
const EPERM = 63;
const EINVAL = 28;
const BLOCK = 1 << 20;
const SEQ_BLOCK = 16 * BLOCK;
const WRITE_BUF = 4 * BLOCK;
// The memory of a block goes back at once. One that is only forgotten stays until the worker next sweeps.
const letGo = (bytes) => bytes?.buffer.transfer?.(0);

/** What an export may take up in memory when the browser can keep it nowhere else. */
export const MEMORY_LIMIT = 1 << 30;

// The last few blocks read. FFmpeg asks for 32 KiB at a time and goes back and forth between the
// sound and the picture of a file that keeps them apart. Once a caller streams sequentially past
// 2 MiB (export/copy), switch to 16 MiB blocks with one async prefetch overlapped with WASM work.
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
    this.prefStart = -1;
    this.prefBuf = null;
    this.prefPending = -1;
    this.prefPromise = null;
  }

  enablePrefetch() {
    this.asyncPrefetch = true;
  }

  settle() {
    if (this.seqBuf === null || this.prefPromise === null) return null;
    if (this.seqStart + this.seqBuf.length - this.lastAt <= 6 * BLOCK) return this.prefPromise;
    return null;
  }

  /** Forgets what was read, up to 48 MiB, where nothing more is for now: what is asked for next is read again. */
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
    letGo(this.prefBuf);
    this.prefStart = -1;
    this.prefBuf = null;
    this.prefPending = -1;
    this.prefPromise = null;
  }

  prefetch(start) {
    if (!this.asyncPrefetch || start >= this.size || start === this.prefStart || start === this.prefPending || typeof this.blob.arrayBuffer !== 'function') return;
    this.prefPending = start;
    const end = Math.min(this.size, start + SEQ_BLOCK);
    const p = this.blob.slice(start, end).arrayBuffer().then((buf) => {
      if (this.prefPending === start) {
        this.prefStart = start;
        this.prefBuf = new Uint8Array(buf);
        this.prefPending = -1;
        this.prefPromise = null;
      } else {
        buf.transfer?.(0); // it comes too late
      }
    }, () => {
      if (this.prefPending === start) {
        this.prefPending = -1;
        this.prefPromise = null;
      }
    });
    this.prefPromise = p;
  }

  enterSeq(at) {
    this.rest();
    const base = Math.floor(at / BLOCK) * BLOCK;
    const end = Math.min(this.size, base + SEQ_BLOCK);
    this.seqStart = base;
    this.seqBuf = new Uint8Array(this.reader.readAsArrayBuffer(this.blob.slice(base, end)));
    this.lastAt = at;
    this.prefetch(base + this.seqBuf.length);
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
    if (at >= seqEnd && at < seqEnd + SEQ_BLOCK) {
      letGo(this.prevSeqBuf);
      this.prevSeqStart = this.seqStart;
      this.prevSeqBuf = this.seqBuf;
      this.seqBuf = null; // the next one may fail to be read
      if (this.prefBuf !== null && at >= this.prefStart && at < this.prefStart + this.prefBuf.length) {
        this.seqStart = this.prefStart;
        this.seqBuf = this.prefBuf;
        this.prefStart = -1;
        this.prefBuf = null;
      } else {
        this.dropPrefetch();
        const base = Math.floor(at / BLOCK) * BLOCK;
        const end = Math.min(this.size, base + SEQ_BLOCK);
        this.seqStart = base;
        this.seqBuf = new Uint8Array(this.reader.readAsArrayBuffer(this.blob.slice(base, end)));
      }
      this.lastAt = at;
      this.prefetch(this.seqStart + this.seqBuf.length);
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

/** The origin's private storage, or null where the browser has none, as in private windows of some. */
const privateStorage = async () => (navigator.locks && (await navigator.storage?.getDirectory?.().catch(() => null))) || null;

/**
 * A name in the private storage for an export, an `mp4` or a `gif`, for the page to hold: a lock of that name tells the workers of
 * all pages that the file is still wanted. `letGo` ends that and removes the file. Null without such storage.
 */
export async function reserve(format) {
  const root = await privateStorage();
  if (root === null) return null;
  const name = `${PREFIX}${crypto.randomUUID()}.${format}`;
  const free = await new Promise((held, failed) => {
    navigator.locks.request(name, () => new Promise((resolve) => held(resolve))).catch(failed);
  });
  const letGo = async () => {
    // A worker that was ended keeps the file for a moment more. What is still there after that goes with the next export.
    for (let wait = 10; wait < 2000; wait *= 2) {
      const gone = await root.removeEntry(name).then(() => true, (error) => error.name === 'NotFoundError');
      if (gone) break;
      await new Promise((resolve) => setTimeout(resolve, wait));
    }
    free();
  };
  return { name, letGo };
}

/** Removes unlocked temporary export/denoise files left behind in OPFS by closed tabs. */
export async function sweepPrivate(root = null) {
  const dir = root ?? (await privateStorage());
  if (dir === null) return;
  const names = [];
  for await (const name of dir.keys()) if (name.startsWith(PREFIX)) names.push(name);
  if (names.length === 0) return;
  const { held } = await navigator.locks.query();
  for (const name of names) if (!held.some((lock) => lock.name === name)) await dir.removeEntry(name).catch(() => {});
}

// A file of the origin's own storage: on disk, but the browser has to hand it over as a download.
class PrivateOutput {
  static async open(root, name) {
    // What nobody can reach any more, of pages that are gone.
    await sweepPrivate(root);
    const out = Object.assign(new PrivateOutput(), { root, name });
    try {
      out.handle = await root.getFileHandle(name, { create: true });
      out.access = await out.handle.createSyncAccessHandle();
      return out;
    } catch (error) {
      await out.abort();
      throw error;
    }
  }

  size = 0;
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
    this.held ??= new Uint8Array(WRITE_BUF);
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

  async close() {
    this.flush();
    this.held = null;
    this.access.flush();
    this.access.close();
    return this.handle.getFile();
  }

  async abort() {
    this.held = null;
    this.heldSize = 0;
    this.access?.close();
    await this.root.removeEntry(this.name).catch(() => {});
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

/** The best place for an export, an `mp4` or a `gif`: the file the person chose, else `name` in private storage, else memory. */
export async function openOutput(handle, name, only, format = 'mp4') {
  if (handle) return HandleOutput.open(handle);
  const root = name && only !== 'memory' && globalThis.FileSystemFileHandle?.prototype.createSyncAccessHandle ? await privateStorage() : null;
  return root === null ? new MemoryOutput(format) : PrivateOutput.open(root, name);
}
