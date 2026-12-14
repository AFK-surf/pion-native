//! `std::fs` + `libc` twins of the `fs_ops` calls the storage pipeline makes, the same system
//! calls in the same order (shared with `packages/fs_ops/bench/rust`).

use std::ffi::CString;
use std::fs::{self, OpenOptions};
use std::io::Write;
use std::os::unix::ffi::OsStrExt;
use std::os::unix::fs::{MetadataExt, OpenOptionsExt, PermissionsExt};
use std::path::Path;

pub fn errno() -> i32 {
    std::io::Error::last_os_error()
        .raw_os_error()
        .unwrap_or(libc::EIO)
}

pub fn rand_hex16() -> String {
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

pub fn sync_parent_dir(path: &Path) -> Result<(), i32> {
    let dir = match path.parent() {
        Some(p) if !p.as_os_str().is_empty() => p,
        _ => Path::new("."),
    };
    let ignorable = |e: i32| {
        matches!(
            e,
            libc::EINVAL
                | libc::EROFS
                | libc::EBADF
                | libc::ENOTSUP
                | libc::EOPNOTSUPP
                | libc::ENOSYS
                | libc::EPERM
                | libc::EACCES
        )
    };
    let f = match OpenOptions::new()
        .read(true)
        .custom_flags(libc::O_DIRECTORY)
        .open(dir)
    {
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
pub fn write_file_atomic(path: &Path, data: &[u8], mode: u32, sync_dir: bool) -> Result<(), i32> {
    let parent = path.parent().unwrap_or(Path::new(""));
    let tmp = parent.join(format!(
        ".pion-fs-tmp.{}.{}",
        std::process::id(),
        rand_hex16()
    ));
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
        f.write_all(data)
            .map_err(|e| e.raw_os_error().unwrap_or(libc::EIO))?;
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

#[cfg(target_os = "macos")]
extern "C" {
    fn clonefile(
        src: *const libc::c_char,
        dst: *const libc::c_char,
        flags: libc::c_int,
    ) -> libc::c_int;
}

/// Same algorithm as `pion_fs_ops_clone_file(excl = 0, allow_copy_fallback = 1)`.
pub fn clone_file(src: &Path, dst: &Path) -> Result<i32, i32> {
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
    let tmp = parent.join(format!(
        ".pion-fs-clone.{}.{}",
        std::process::id(),
        rand_hex16()
    ));
    let tc = CString::new(tmp.as_os_str().as_bytes()).unwrap();
    #[cfg(target_os = "macos")]
    {
        let sc = CString::new(src.as_os_str().as_bytes()).unwrap();
        if unsafe {
            clonefile(sc.as_ptr(), tc.as_ptr(), 1 /* CLONE_NOFOLLOW */)
        } == 0
        {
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
    if unsafe {
        libc::ioctl(dfd, 0x4004_9409 /* FICLONE */, sfd)
    } == 0
    {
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
