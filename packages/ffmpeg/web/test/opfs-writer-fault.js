// Test wrapper around `src/opfs-writer.js` that holds `FileSystemSyncAccessHandle.prototype.close()`
// to verify `onWritten` fires between `flush()` and `close()` on real >=16 MiB exports (#664).
const holdCloseMs = Number(new URL(import.meta.url).searchParams.get('holdCloseMs') ?? 0);
if (holdCloseMs > 0 && typeof FileSystemSyncAccessHandle !== 'undefined') {
  const { close } = FileSystemSyncAccessHandle.prototype;
  FileSystemSyncAccessHandle.prototype.close = function () {
    const until = performance.now() + holdCloseMs;
    while (performance.now() < until);
    return close.call(this);
  };
}
await import('../src/opfs-writer.js');
