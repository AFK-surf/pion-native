//! Rust twin of `../pion` for `packages/fs_ops`: the same workloads with `std::fs` + `libc`,
//! issuing the same system calls in the same order as `native/pion_fs_ops.c` (no extra
//! validation or fallbacks in the timed loops beyond what the Pion side also does).
//!
//! usage: fs_ops_bench_rust lstat|open-pread|flock|atomic|clone|readdir <dir> <n> [sync]
//!
//! stdout is byte-identical to the Pion twin; timings go to stderr as one JSON object.

use sha2::{Digest, Sha256};
use std::ffi::CString;
use std::fs::{self, OpenOptions};
use std::io::Write;
use std::os::unix::ffi::OsStrExt;
use std::os::unix::fs::{FileTypeExt, MetadataExt, OpenOptionsExt, PermissionsExt};
use std::path::Path;
use std::time::Instant;

fn die(msg: &str) -> ! {
    eprintln!("fs_ops_bench_rust: {msg}");
    std::process::exit(2)
}

fn timing(total_ns: u128, ops: usize) {
    eprintln!("{{\"total_ns\":{},\"ops\":{},\"ns_per_op\":{}}}", total_ns, ops, total_ns / ops as u128);
}

fn pattern(n: usize, seed: usize) -> Vec<u8> {
    (0..n).map(|i| ((i * 31 + seed * 7 + (i >> 8)) & 255) as u8).collect()
}

fn sha(b: &[u8]) -> String {
    let d = Sha256::digest(b);
    d.iter().map(|x| format!("{x:02x}")).collect()
}

fn errno() -> i32 {
    std::io::Error::last_os_error().raw_os_error().unwrap_or(libc::EIO)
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
    r.iter().map(|x| format!("{x:02x}")).collect()
}

fn sync_parent_dir(path: &Path) -> Result<(), i32> {
    let dir = match path.parent() {
        Some(p) if !p.as_os_str().is_empty() => p,
        _ => Path::new("."),
    };
    let ignorable = |e: i32| {
        matches!(e, libc::EINVAL | libc::EROFS | libc::EBADF | libc::ENOTSUP | libc::EOPNOTSUPP | libc::ENOSYS | libc::EPERM | libc::EACCES)
    };
    let f = match OpenOptions::new().read(true).custom_flags(libc::O_DIRECTORY).open(dir) {
        Ok(f) => f,
        Err(e) => {
            let c = e.raw_os_error().unwrap_or(libc::EIO);
            return if ignorable(c) { Ok(()) } else { Err(c) };
        }
    };
    // fsync(2) (as the C bridge), not `sync_all` (F_FULLFSYNC on macOS).
    if unsafe { libc::fsync(std::os::fd::AsRawFd::as_raw_fd(&f)) } != 0 && !ignorable(errno()) {
        return Err(errno());
    }
    Ok(())
}

/// Same algorithm as `pion_fs_ops_write_file_atomic`.
fn write_file_atomic(path: &Path, data: &[u8], mode: u32, sync_dir: bool) -> Result<(), i32> {
    let parent = path.parent().unwrap_or(Path::new(""));
    let tmp = parent.join(format!(".pion-fs-tmp.{}.{}", std::process::id(), rand_hex16()));
    let mut f = OpenOptions::new()
        .write(true)
        .create_new(true)
        .mode(mode)
        .custom_flags(libc::O_NOFOLLOW | libc::O_CLOEXEC)
        .open(&tmp)
        .map_err(|e| e.raw_os_error().unwrap_or(libc::EIO))?;
    let fd = std::os::fd::AsRawFd::as_raw_fd(&f);
    let res = (|| {
        if unsafe { libc::fchmod(fd, mode as libc::mode_t) } != 0 {
            return Err(errno());
        }
        f.write_all(data).map_err(|e| e.raw_os_error().unwrap_or(libc::EIO))?;
        if unsafe { libc::fsync(fd) } != 0 {
            return Err(errno());
        }
        Ok(())
    })();
    drop(f);
    if let Err(e) = res {
        let _ = fs::remove_file(&tmp);
        return Err(e);
    }
    if let Err(e) = fs::rename(&tmp, path) {
        let _ = fs::remove_file(&tmp);
        return Err(e.raw_os_error().unwrap_or(libc::EIO));
    }
    if sync_dir {
        sync_parent_dir(path)?;
    }
    Ok(())
}

fn bench_lstat(dir: &Path, n: usize) {
    let path = dir.join("f.bin");
    write_file_atomic(&path, &pattern(1234, 1), 0o644, false).unwrap_or_else(|_| die("setup"));
    let (mut size_sum, mut files) = (0u64, 0usize);
    let t0 = Instant::now();
    for _ in 0..n {
        let m = fs::symlink_metadata(&path).unwrap_or_else(|_| die("lstat"));
        size_sum += m.len();
        if m.file_type().is_file() {
            files += 1;
        }
    }
    let total = t0.elapsed().as_nanos();
    println!("lstat n={n} files={files} size_sum={size_sum}");
    timing(total, n);
}

/// `openat` walk of `root` + `sub/` + leaf with O_NOFOLLOW, as `pion_fs_ops_open_ro_under`.
fn open_ro_under(root: &CString, sub: &CString, leaf: &CString) -> Result<(i32, i64), i32> {
    unsafe {
        let r = libc::open(root.as_ptr(), libc::O_RDONLY | libc::O_DIRECTORY | libc::O_NOFOLLOW | libc::O_CLOEXEC);
        if r < 0 {
            return Err(errno());
        }
        let d = libc::openat(r, sub.as_ptr(), libc::O_RDONLY | libc::O_DIRECTORY | libc::O_NOFOLLOW | libc::O_CLOEXEC);
        libc::close(r);
        if d < 0 {
            return Err(errno());
        }
        let fd = libc::openat(d, leaf.as_ptr(), libc::O_RDONLY | libc::O_NOFOLLOW | libc::O_NONBLOCK | libc::O_CLOEXEC);
        libc::close(d);
        if fd < 0 {
            return Err(errno());
        }
        let mut st: libc::stat = std::mem::zeroed();
        if libc::fstat(fd, &mut st) != 0 || (st.st_mode & libc::S_IFMT) != libc::S_IFREG {
            libc::close(fd);
            return Err(libc::EINVAL);
        }
        Ok((fd, st.st_size as i64))
    }
}

fn bench_open_pread(dir: &Path, n: usize) {
    fs::create_dir_all(dir.join("sub")).unwrap_or_else(|_| die("setup"));
    write_file_atomic(&dir.join("sub/data.bin"), &pattern(8192, 2), 0o644, false).unwrap_or_else(|_| die("setup"));
    let root = CString::new(dir.as_os_str().as_bytes()).unwrap();
    let (sub, leaf) = (CString::new("sub").unwrap(), CString::new("data.bin").unwrap());
    let mut buf = vec![0u8; 4096];
    let mut bytes = 0u64;
    let t0 = Instant::now();
    for _ in 0..n {
        let (fd, _size) = open_ro_under(&root, &sub, &leaf).unwrap_or_else(|_| die("open"));
        let got = unsafe { libc::pread(fd, buf.as_mut_ptr().cast(), 4096, 0) };
        if got != 4096 {
            die("pread");
        }
        bytes += got as u64;
        if unsafe { libc::close(fd) } != 0 {
            die("close");
        }
    }
    let total = t0.elapsed().as_nanos();
    println!("open-pread n={n} bytes={bytes} sha256={}", sha(&buf));
    timing(total, n);
}

fn bench_flock(dir: &Path, n: usize) {
    let path = dir.join("bench.lock");
    let mut taken = 0usize;
    let t0 = Instant::now();
    for _ in 0..n {
        let f = OpenOptions::new()
            .read(true)
            .append(true)
            .create(true)
            .mode(0o600)
            .custom_flags(libc::O_NOFOLLOW | libc::O_NONBLOCK | libc::O_CLOEXEC)
            .open(&path)
            .unwrap_or_else(|_| die("open"));
        let fd = std::os::fd::AsRawFd::as_raw_fd(&f);
        let mut st: libc::stat = unsafe { std::mem::zeroed() };
        if unsafe { libc::fstat(fd, &mut st) } != 0 || (st.st_mode & libc::S_IFMT) != libc::S_IFREG {
            die("fstat");
        }
        if unsafe { libc::flock(fd, libc::LOCK_EX | libc::LOCK_NB) } != 0 {
            die("busy");
        }
        taken += 1;
        unsafe { libc::flock(fd, libc::LOCK_UN) };
        drop(f);
    }
    let total = t0.elapsed().as_nanos();
    println!("flock n={n} taken={taken}");
    timing(total, n);
}

fn bench_atomic(dir: &Path, n: usize, sync: bool) {
    let path = dir.join("atomic.bin");
    let payload = pattern(4096, 3);
    let t0 = Instant::now();
    for _ in 0..n {
        write_file_atomic(&path, &payload, 0o644, sync).unwrap_or_else(|_| die("write_file_atomic"));
    }
    let total = t0.elapsed().as_nanos();
    let back = fs::read(&path).unwrap_or_else(|_| die("read"));
    let left = fs::read_dir(dir).unwrap_or_else(|_| die("ls")).count();
    println!("atomic n={n} sync_dir={} entries={left} sha256={}", if sync { 1 } else { 0 }, sha(&back));
    timing(total, n);
}

#[cfg(target_os = "macos")]
extern "C" {
    fn clonefile(src: *const libc::c_char, dst: *const libc::c_char, flags: libc::c_int) -> libc::c_int;
}

/// Same algorithm as `pion_fs_ops_clone_file(excl = 0, allow_copy_fallback = 1)`.
fn clone_file(src: &Path, dst: &Path) -> Result<i32, i32> {
    let m = fs::symlink_metadata(src).map_err(|e| e.raw_os_error().unwrap_or(libc::EIO))?;
    if !m.file_type().is_file() {
        return Err(libc::EINVAL);
    }
    if let Ok(d) = fs::symlink_metadata(dst) {
        if d.is_dir() {
            return Err(libc::EISDIR);
        }
    }
    let fmode = m.mode() & 0o777;
    let parent = dst.parent().unwrap_or(Path::new(""));
    let tmp = parent.join(format!(".pion-fs-clone.{}.{}", std::process::id(), rand_hex16()));
    let tc = CString::new(tmp.as_os_str().as_bytes()).unwrap();
    #[cfg(target_os = "macos")]
    {
        let sc = CString::new(src.as_os_str().as_bytes()).unwrap();
        if unsafe { clonefile(sc.as_ptr(), tc.as_ptr(), 1 /* CLONE_NOFOLLOW */) } == 0 {
            unsafe { libc::utimes(tc.as_ptr(), std::ptr::null()) };
            fs::rename(&tmp, dst).map_err(|e| e.raw_os_error().unwrap_or(libc::EIO))?;
            return Ok(1);
        }
    }
    let sf = OpenOptions::new()
        .read(true)
        .custom_flags(libc::O_NOFOLLOW | libc::O_NONBLOCK | libc::O_CLOEXEC)
        .open(src)
        .map_err(|e| e.raw_os_error().unwrap_or(libc::EIO))?;
    let sfd = std::os::fd::AsRawFd::as_raw_fd(&sf);
    let mut st: libc::stat = unsafe { std::mem::zeroed() };
    if unsafe { libc::fstat(sfd, &mut st) } != 0 || (st.st_mode & libc::S_IFMT) != libc::S_IFREG {
        return Err(libc::EINVAL);
    }
    let df = OpenOptions::new()
        .write(true)
        .create_new(true)
        .mode(fmode)
        .custom_flags(libc::O_NOFOLLOW | libc::O_CLOEXEC)
        .open(&tmp)
        .map_err(|e| e.raw_os_error().unwrap_or(libc::EIO))?;
    let dfd = std::os::fd::AsRawFd::as_raw_fd(&df);
    let _ = fs::set_permissions(&tmp, fs::Permissions::from_mode(fmode));
    #[allow(unused_mut)]
    let mut kind = 2;
    #[cfg(target_os = "linux")]
    if unsafe { libc::ioctl(dfd, 0x4004_9409 /* FICLONE */, sfd) } == 0 {
        kind = 1;
    }
    if kind == 2 {
        let mut buf = vec![0u8; 256 * 1024];
        loop {
            let n = unsafe { libc::read(sfd, buf.as_mut_ptr().cast(), buf.len()) };
            if n < 0 {
                let _ = fs::remove_file(&tmp);
                return Err(errno());
            }
            if n == 0 {
                break;
            }
            let mut off = 0usize;
            while off < n as usize {
                let w = unsafe { libc::write(dfd, buf.as_ptr().add(off).cast(), n as usize - off) };
                if w <= 0 {
                    let _ = fs::remove_file(&tmp);
                    return Err(errno());
                }
                off += w as usize;
            }
        }
    }
    drop(df);
    drop(sf);
    fs::rename(&tmp, dst).map_err(|e| e.raw_os_error().unwrap_or(libc::EIO))?;
    Ok(kind)
}

fn bench_clone(dir: &Path, n: usize) {
    let (src, dst) = (dir.join("src.bin"), dir.join("dst.bin"));
    write_file_atomic(&src, &pattern(1 << 20, 4), 0o644, false).unwrap_or_else(|_| die("setup"));
    let (mut cow, mut copy) = (0, 0);
    let t0 = Instant::now();
    for _ in 0..n {
        match clone_file(&src, &dst) {
            Ok(1) => cow += 1,
            Ok(_) => copy += 1,
            Err(e) => die(&format!("clone_file {e}")),
        }
    }
    let total = t0.elapsed().as_nanos();
    let back = fs::read(&dst).unwrap_or_else(|_| die("read"));
    eprintln!("clone kinds: cow={cow} copy={copy}");
    println!("clone n={n} bytes={} sha256={}", back.len(), sha(&back));
    timing(total, n);
}

fn bench_readdir(dir: &Path, n: usize) {
    let d = dir.join("many");
    fs::create_dir(&d).unwrap_or_else(|_| die("setup"));
    fs::set_permissions(&d, fs::Permissions::from_mode(0o755)).unwrap_or_else(|_| die("setup"));
    for i in 0..1000 {
        write_file_atomic(&d.join(format!("file-{}", 10000 + i)), &[], 0o644, false).unwrap_or_else(|_| die("setup"));
    }
    let mut entries = 0usize;
    let mut last = String::new();
    let t0 = Instant::now();
    for k in 0..n {
        // (name, kind) from d_type, sorted by name bytes: what `read_dir(sorted = true)` returns.
        let mut es: Vec<(Vec<u8>, u8)> = Vec::new();
        for e in fs::read_dir(&d).unwrap_or_else(|_| die("read_dir")) {
            let e = e.unwrap_or_else(|_| die("entry"));
            let t = e.file_type().unwrap_or_else(|_| die("type"));
            let kind = if t.is_file() {
                0
            } else if t.is_dir() {
                1
            } else if t.is_symlink() {
                2
            } else if t.is_fifo() {
                3
            } else {
                3
            };
            es.push((e.file_name().as_bytes().to_vec(), kind));
        }
        es.sort_unstable_by(|a, b| a.0.cmp(&b.0));
        entries += es.len();
        if k == n - 1 {
            for (name, kind) in &es {
                last.push_str(std::str::from_utf8(name).unwrap());
                last.push_str(if *kind == 0 { "|f\n" } else { "|o\n" });
            }
        }
    }
    let total = t0.elapsed().as_nanos();
    println!("readdir n={n} entries={entries} sha256={}", sha(last.as_bytes()));
    timing(total, n);
}

fn main() {
    let args: Vec<String> = std::env::args().collect();
    if args.len() < 3 {
        die("usage: fs_ops_bench_rust lstat|open-pread|flock|atomic|clone|readdir <dir> <n> [sync]");
    }
    let dir = Path::new(&args[2]);
    let arg = |i: usize, d: usize| args.get(i).and_then(|s| s.parse().ok()).unwrap_or(d);
    match args[1].as_str() {
        "lstat" => bench_lstat(dir, arg(3, 50000)),
        "open-pread" => bench_open_pread(dir, arg(3, 20000)),
        "flock" => bench_flock(dir, arg(3, 20000)),
        "atomic" => bench_atomic(dir, arg(3, 2000), arg(4, 0) != 0),
        "clone" => bench_clone(dir, arg(3, 1000)),
        "readdir" => bench_readdir(dir, arg(3, 500)),
        m => die(&format!("unknown mode {m}")),
    }
}
