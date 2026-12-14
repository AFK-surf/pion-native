//! Rust twin of `../pion` for `packages/keyring`: the file backend implemented with `libc` +
//! `sha2`, issuing the same system calls in the same order as `native/pion_keyring.c`
//! (root `O_DIRECTORY | O_NOFOLLOW` + `fstat` checks, SHA-256 entry names, `flock`, `O_EXCL`
//! `0600` temporary, `fsync`, `renameat`, `fsync(root)`, zeroing the replaced / deleted record,
//! lock-free readers re-checking `st_nlink`, every buffer zeroed), and the macOS login keychain
//! through `security-framework` (`SecItem*` generic passwords).
//!
//! usage: keyring_bench_rust set|get|exists|cycle|keychain <dir> <n> [tag]
//!
//! stdout is byte-identical to the Pion twin; timings go to stderr as one JSON object.

use sha2::{Digest, Sha256};
use std::ffi::CString;
use std::time::Instant;

fn die(msg: &str) -> ! {
    eprintln!("keyring_bench_rust: {msg}");
    std::process::exit(2)
}

fn timing(total_ns: u128, ops: usize) {
    eprintln!("{{\"total_ns\":{},\"ops\":{},\"ns_per_op\":{}}}", total_ns, ops, total_ns / ops as u128);
}

fn pattern(n: usize, seed: usize) -> Vec<u8> {
    (0..n).map(|i| ((i * 31 + seed * 7 + (i >> 8)) & 255) as u8).collect()
}

fn hex(b: &[u8]) -> String {
    b.iter().map(|x| format!("{x:02x}")).collect()
}

fn errno() -> i32 {
    std::io::Error::last_os_error().raw_os_error().unwrap_or(libc::EIO)
}

fn zero(b: &mut [u8]) {
    for x in b.iter_mut() {
        unsafe { std::ptr::write_volatile(x, 0) };
    }
    std::sync::atomic::compiler_fence(std::sync::atomic::Ordering::SeqCst);
}

fn rand_hex16() -> String {
    let mut r = [0u8; 8];
    #[cfg(target_os = "macos")]
    unsafe {
        libc::arc4random_buf(r.as_mut_ptr().cast(), 8)
    };
    #[cfg(target_os = "linux")]
    unsafe {
        libc::syscall(libc::SYS_getrandom, r.as_mut_ptr(), 8usize, 0);
    }
    hex(&r)
}

fn entry_name(svc: &[u8], acct: &[u8]) -> CString {
    let mut h = Sha256::new();
    h.update(b"pion-keyring-v1\0");
    h.update((svc.len() as u32).to_be_bytes());
    h.update(svc);
    h.update((acct.len() as u32).to_be_bytes());
    h.update(acct);
    CString::new(hex(&h.finalize())).unwrap()
}

struct Root {
    fd: i32,
}

impl Drop for Root {
    fn drop(&mut self) {
        unsafe { libc::close(self.fd) };
    }
}

fn open_root(path: &str, create: bool) -> Result<Root, i32> {
    let mut p = path.as_bytes();
    while p.len() > 1 && p[p.len() - 1] == b'/' {
        p = &p[..p.len() - 1];
    }
    let c = CString::new(p).map_err(|_| libc::EINVAL)?;
    let mut fd = -1;
    for attempt in 0..2 {
        fd = unsafe { libc::open(c.as_ptr(), libc::O_RDONLY | libc::O_DIRECTORY | libc::O_NOFOLLOW | libc::O_CLOEXEC) };
        if fd >= 0 || errno() != libc::ENOENT || !create || attempt == 1 {
            break;
        }
        if unsafe { libc::mkdir(c.as_ptr(), 0o700) } != 0 && errno() != libc::EEXIST {
            break;
        }
    }
    if fd < 0 {
        return Err(errno());
    }
    let mut st: libc::stat = unsafe { std::mem::zeroed() };
    if unsafe { libc::fstat(fd, &mut st) } != 0
        || (st.st_mode & libc::S_IFMT) != libc::S_IFDIR
        || st.st_uid != unsafe { libc::geteuid() }
        || (st.st_mode & 0o077) != 0
    {
        unsafe { libc::close(fd) };
        return Err(libc::EACCES);
    }
    Ok(Root { fd })
}

fn entry_ok(st: &libc::stat) -> bool {
    (st.st_mode & libc::S_IFMT) == libc::S_IFREG && st.st_uid == unsafe { libc::geteuid() } && (st.st_mode & 0o077) == 0
}

fn wipe_fd(fd: i32) {
    let mut st: libc::stat = unsafe { std::mem::zeroed() };
    if unsafe { libc::fstat(fd, &mut st) } != 0 || (st.st_mode & libc::S_IFMT) != libc::S_IFREG || st.st_size <= 0 {
        return;
    }
    let zeros = [0u8; 4096];
    let mut off: i64 = 0;
    while off < st.st_size as i64 {
        let n = std::cmp::min(4096, (st.st_size as i64 - off) as usize);
        let w = unsafe { libc::pwrite(fd, zeros.as_ptr().cast(), n, off as libc::off_t) };
        if w < 0 {
            if errno() == libc::EINTR {
                continue;
            }
            return;
        }
        off += w as i64;
    }
    unsafe { libc::fsync(fd) };
}

fn record(svc: &[u8], acct: &[u8], payload: &[u8]) -> Vec<u8> {
    let mut r = Vec::with_capacity(16 + svc.len() + acct.len() + payload.len());
    r.extend_from_slice(b"PKR1");
    r.extend_from_slice(&(svc.len() as u32).to_le_bytes());
    r.extend_from_slice(&(acct.len() as u32).to_le_bytes());
    r.extend_from_slice(&(payload.len() as u32).to_le_bytes());
    r.extend_from_slice(svc);
    r.extend_from_slice(acct);
    r.extend_from_slice(payload);
    r
}

fn file_set(root: &str, svc: &str, acct: &str, secret: &[u8]) -> Result<(), i32> {
    let r = open_root(root, true)?;
    let name = entry_name(svc.as_bytes(), acct.as_bytes());
    unsafe { libc::flock(r.fd, libc::LOCK_EX) };
    let mut rec = record(svc.as_bytes(), acct.as_bytes(), secret);
    let mut tmp = CString::default();
    let mut fd = -1;
    for _ in 0..16 {
        tmp = CString::new(format!(".tmp-{}", rand_hex16())).unwrap();
        fd = unsafe {
            libc::openat(r.fd, tmp.as_ptr(), libc::O_WRONLY | libc::O_CREAT | libc::O_EXCL | libc::O_NOFOLLOW | libc::O_CLOEXEC, 0o600)
        };
        if fd >= 0 || errno() != libc::EEXIST {
            break;
        }
    }
    if fd < 0 {
        zero(&mut rec);
        return Err(errno());
    }
    let ok = unsafe { libc::fchmod(fd, 0o600) } == 0
        && unsafe { libc::write(fd, rec.as_ptr().cast(), rec.len()) } == rec.len() as isize
        && unsafe { libc::fsync(fd) } == 0;
    zero(&mut rec);
    unsafe { libc::close(fd) };
    if !ok {
        unsafe { libc::unlinkat(r.fd, tmp.as_ptr(), 0) };
        return Err(errno());
    }
    let mut old = unsafe { libc::openat(r.fd, name.as_ptr(), libc::O_RDWR | libc::O_NOFOLLOW | libc::O_NONBLOCK | libc::O_CLOEXEC) };
    if old >= 0 {
        let mut st: libc::stat = unsafe { std::mem::zeroed() };
        if unsafe { libc::fstat(old, &mut st) } != 0
            || (st.st_mode & libc::S_IFMT) != libc::S_IFREG
            || st.st_uid != unsafe { libc::geteuid() }
        {
            unsafe { libc::close(old) };
            old = -1;
        }
    }
    if unsafe { libc::renameat(r.fd, tmp.as_ptr(), r.fd, name.as_ptr()) } != 0 {
        let e = errno();
        unsafe { libc::unlinkat(r.fd, tmp.as_ptr(), 0) };
        if old >= 0 {
            unsafe { libc::close(old) };
        }
        return Err(e);
    }
    unsafe { libc::fsync(r.fd) };
    if old >= 0 {
        wipe_fd(old);
        unsafe { libc::close(old) };
    }
    Ok(())
}

fn file_get(root: &str, svc: &str, acct: &str) -> Result<Option<Vec<u8>>, i32> {
    let r = match open_root(root, false) {
        Ok(r) => r,
        Err(libc::ENOENT) => return Ok(None),
        Err(e) => return Err(e),
    };
    let name = entry_name(svc.as_bytes(), acct.as_bytes());
    for _ in 0..64 {
        let fd = unsafe { libc::openat(r.fd, name.as_ptr(), libc::O_RDONLY | libc::O_NOFOLLOW | libc::O_NONBLOCK | libc::O_CLOEXEC) };
        if fd < 0 {
            return if errno() == libc::ENOENT { Ok(None) } else { Err(errno()) };
        }
        let mut st: libc::stat = unsafe { std::mem::zeroed() };
        if unsafe { libc::fstat(fd, &mut st) } != 0 || !entry_ok(&st) || st.st_size < 16 {
            unsafe { libc::close(fd) };
            return Err(libc::EACCES);
        }
        let n = st.st_size as usize;
        let mut rec = vec![0u8; n];
        let mut got = 0;
        while got < n {
            let k = unsafe { libc::pread(fd, rec[got..].as_mut_ptr().cast(), n - got, got as libc::off_t) };
            if k <= 0 {
                unsafe { libc::close(fd) };
                zero(&mut rec);
                return Err(libc::EIO);
            }
            got += k as usize;
        }
        let stale = unsafe { libc::fstat(fd, &mut st) } != 0 || st.st_nlink == 0;
        unsafe { libc::close(fd) };
        if stale {
            zero(&mut rec);
            continue;
        }
        let (s, a) = (svc.as_bytes(), acct.as_bytes());
        let rd = |o: usize| u32::from_le_bytes([rec[o], rec[o + 1], rec[o + 2], rec[o + 3]]) as usize;
        if &rec[..4] != b"PKR1" || rd(4) != s.len() || rd(8) != a.len() || 16 + s.len() + a.len() + rd(12) != n
            || &rec[16..16 + s.len()] != s
            || &rec[16 + s.len()..16 + s.len() + a.len()] != a
        {
            zero(&mut rec);
            return Err(libc::EIO);
        }
        let out = rec[16 + s.len() + a.len()..].to_vec();
        zero(&mut rec);
        return Ok(Some(out));
    }
    Err(libc::EIO)
}

fn file_exists(root: &str, svc: &str, acct: &str) -> Result<bool, i32> {
    let r = match open_root(root, false) {
        Ok(r) => r,
        Err(libc::ENOENT) => return Ok(false),
        Err(e) => return Err(e),
    };
    let name = entry_name(svc.as_bytes(), acct.as_bytes());
    let mut st: libc::stat = unsafe { std::mem::zeroed() };
    if unsafe { libc::fstatat(r.fd, name.as_ptr(), &mut st, libc::AT_SYMLINK_NOFOLLOW) } != 0 {
        return if errno() == libc::ENOENT { Ok(false) } else { Err(errno()) };
    }
    if entry_ok(&st) { Ok(true) } else { Err(libc::EACCES) }
}

fn file_delete(root: &str, svc: &str, acct: &str) -> Result<bool, i32> {
    let r = match open_root(root, false) {
        Ok(r) => r,
        Err(libc::ENOENT) => return Ok(false),
        Err(e) => return Err(e),
    };
    let name = entry_name(svc.as_bytes(), acct.as_bytes());
    unsafe { libc::flock(r.fd, libc::LOCK_EX) };
    let fd = unsafe { libc::openat(r.fd, name.as_ptr(), libc::O_RDWR | libc::O_NOFOLLOW | libc::O_NONBLOCK | libc::O_CLOEXEC) };
    if fd < 0 {
        return if errno() == libc::ENOENT { Ok(false) } else { Err(errno()) };
    }
    let mut st: libc::stat = unsafe { std::mem::zeroed() };
    if unsafe { libc::fstat(fd, &mut st) } != 0 || (st.st_mode & libc::S_IFMT) != libc::S_IFREG {
        unsafe { libc::close(fd) };
        return Err(libc::EACCES);
    }
    if unsafe { libc::unlinkat(r.fd, name.as_ptr(), 0) } != 0 {
        let e = errno();
        unsafe { libc::close(fd) };
        return Err(e);
    }
    unsafe { libc::fsync(r.fd) };
    wipe_fd(fd);
    unsafe { libc::close(fd) };
    Ok(true)
}

fn bench_set(root: &str, n: usize) {
    let secrets = [pattern(64, 1), pattern(64, 2)];
    let t0 = Instant::now();
    for i in 0..n {
        file_set(root, "bench", "acct", &secrets[i & 1]).unwrap_or_else(|e| die(&format!("set: {e}")));
    }
    let total = t0.elapsed().as_nanos();
    let back = file_get(root, "bench", "acct").ok().flatten().unwrap_or_else(|| die("get after set"));
    println!("set n={n} last_len={} sha256={}", back.len(), hex(&Sha256::digest(&back)));
    timing(total, n);
}

fn bench_get(root: &str, n: usize) {
    file_set(root, "bench", "acct", &pattern(64, 3)).unwrap_or_else(|e| die(&format!("set: {e}")));
    let mut all = Vec::with_capacity(64 * n);
    let t0 = Instant::now();
    for _ in 0..n {
        let b = file_get(root, "bench", "acct").ok().flatten().unwrap_or_else(|| die("get"));
        all.extend_from_slice(&b);
    }
    let total = t0.elapsed().as_nanos();
    println!("get n={n} bytes={} sha256={}", all.len(), hex(&Sha256::digest(&all)));
    timing(total, n);
}

fn bench_exists(root: &str, n: usize) {
    file_set(root, "bench", "acct", &pattern(64, 4)).unwrap_or_else(|e| die(&format!("set: {e}")));
    let mut hits = 0;
    let t0 = Instant::now();
    for i in 0..n {
        let acct = if i & 1 == 0 { "acct" } else { "none" };
        if file_exists(root, "bench", acct).unwrap_or_else(|e| die(&format!("exists: {e}"))) {
            hits += 1;
        }
    }
    let total = t0.elapsed().as_nanos();
    println!("exists n={n} hits={hits}");
    timing(total, n);
}

fn bench_cycle(root: &str, n: usize) {
    let mut all = Vec::with_capacity(64 * n);
    let mut deleted = 0;
    let t0 = Instant::now();
    for i in 0..n {
        let acct = format!("a{}", i % 16);
        file_set(root, "bench", &acct, &pattern(64, i)).unwrap_or_else(|e| die(&format!("set: {e}")));
        let b = file_get(root, "bench", &acct).ok().flatten().unwrap_or_else(|| die("get"));
        all.extend_from_slice(&b);
        if file_delete(root, "bench", &acct).unwrap_or_else(|e| die(&format!("delete: {e}"))) {
            deleted += 1;
        }
    }
    let total = t0.elapsed().as_nanos();
    println!("cycle n={n} deleted={deleted} bytes={} sha256={}", all.len(), hex(&Sha256::digest(&all)));
    timing(total, n);
}

#[cfg(target_os = "macos")]
fn bench_keychain(n: usize, tag: &str) {
    use security_framework::passwords::{delete_generic_password, get_generic_password, set_generic_password};
    let service = format!("pion-keyring-bench.{tag}");
    let mut all = Vec::with_capacity(64 * n);
    let t0 = Instant::now();
    for i in 0..n {
        set_generic_password(&service, "acct", &pattern(64, i)).unwrap_or_else(|e| die(&format!("keychain set: {e}")));
        let b = get_generic_password(&service, "acct").unwrap_or_else(|e| die(&format!("keychain get: {e}")));
        all.extend_from_slice(&b);
        delete_generic_password(&service, "acct").unwrap_or_else(|e| die(&format!("keychain delete: {e}")));
    }
    let total = t0.elapsed().as_nanos();
    println!("keychain n={n} bytes={} sha256={}", all.len(), hex(&Sha256::digest(&all)));
    timing(total, n);
}

#[cfg(not(target_os = "macos"))]
fn bench_keychain(_n: usize, _tag: &str) {
    die("keychain mode is macOS-only")
}

fn main() {
    let args: Vec<String> = std::env::args().collect();
    if args.len() < 3 {
        die("usage: keyring_bench_rust set|get|exists|cycle|keychain <dir> <n> [tag]");
    }
    let n = |d: usize| args.get(3).and_then(|s| s.parse().ok()).unwrap_or(d);
    let root = format!("{}/root", args[2]);
    match args[1].as_str() {
        "set" => bench_set(&root, n(2000)),
        "get" => bench_get(&root, n(20000)),
        "exists" => bench_exists(&root, n(50000)),
        "cycle" => bench_cycle(&root, n(1000)),
        "keychain" => bench_keychain(n(200), args.get(4).map(|s| s.as_str()).unwrap_or("x")),
        m => die(&format!("unknown mode {m}")),
    }
}
