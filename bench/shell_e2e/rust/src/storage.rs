//! Rust twin of `../../pion/src/storage.pion`: `netwatch` 0.19 (`State::new` on a current-thread
//! tokio runtime), `std::fs` + `libc` (atomic replace, `clonefile`, `flock`), `rusqlite` against
//! the same system SQLite (commit hook, progress-handler step budget) and `opus-rs` 0.1.42.

use std::os::unix::fs::OpenOptionsExt;
use std::path::Path;
use std::sync::atomic::{AtomicU64, Ordering};
use std::sync::Arc;
use std::time::Instant;

use netwatch::interfaces::{IpNet, State};
use rusqlite::types::ValueRef;
use rusqlite::{params, Connection, Statement};
use sha2::{Digest, Sha256};

use crate::fs_twin;
use crate::quic_e2e::{hex, log_corpus, window_offset};

fn b01(b: bool) -> u8 {
    b as u8
}

fn net_line(n: &IpNet) -> String {
    match n {
        IpNet::V4(net) => format!("{}/{}", net.addr(), net.prefix_len()),
        IpNet::V6 {
            net,
            scope_id,
            flags,
        } => format!(
            "{}/{}%{} d{}t{}T{}D{}p{}",
            net.addr(),
            net.prefix_len(),
            scope_id,
            b01(flags.deprecated),
            b01(flags.temporary),
            b01(flags.tentative),
            b01(flags.duplicated),
            b01(flags.permanent)
        ),
    }
}

fn net_digest(st: &State) -> String {
    let mut names: Vec<&String> = st.interfaces.keys().collect();
    names.sort();
    let mut text = String::new();
    let mut naddrs = 0;
    for name in &names {
        let iface = &st.interfaces[*name];
        let addrs: Vec<String> = iface.addrs().map(|a| net_line(&a)).collect();
        naddrs += addrs.len();
        text.push_str(&format!(
            "{} up={} [{}]\n",
            name,
            iface.is_up() as u8,
            addrs.join(" ")
        ));
    }
    let def = st
        .default_route_interface
        .clone()
        .unwrap_or_else(|| "-".to_string());
    text.push_str(&format!(
        "v4={} v6={} default={}\n",
        st.have_v4 as u8, st.have_v6 as u8, def
    ));
    format!(
        "interfaces={} addrs={} sha256={}",
        names.len(),
        naddrs,
        hex(&Sha256::digest(text.as_bytes()))
    )
}

/// The positional row frame cell encoding of the Pion package.
fn cell(out: &mut Vec<u8>, v: ValueRef<'_>) {
    match v {
        ValueRef::Integer(n) => {
            out.push(1);
            out.extend_from_slice(&n.to_le_bytes());
        }
        ValueRef::Real(x) if x.is_finite() => {
            out.push(2);
            out.extend_from_slice(&x.to_le_bytes());
        }
        ValueRef::Text(b) => {
            out.push(3);
            out.extend_from_slice(&(b.len() as u32).to_le_bytes());
            out.extend_from_slice(b);
        }
        ValueRef::Blob(b) => {
            out.push(4);
            out.extend_from_slice(&(b.len() as u32).to_le_bytes());
            out.extend_from_slice(b);
        }
        ValueRef::Null | ValueRef::Real(_) => out.push(0),
    }
}

fn frame(stmt: &mut Statement<'_>, out: &mut Vec<u8>) -> rusqlite::Result<u32> {
    let cols = stmt.column_count();
    out.push(0);
    out.extend_from_slice(&[0; 4]);
    out.extend_from_slice(&(cols as u32).to_le_bytes());
    let mut rows = 0u32;
    let mut q = stmt.query([])?;
    while let Some(row) = q.next()? {
        rows += 1;
        for i in 0..cols {
            cell(out, row.get_ref(i)?);
        }
    }
    out[1..5].copy_from_slice(&rows.to_le_bytes());
    Ok(rows)
}

/// `flock_try_exclusive(nofollow, create)`: `Ok(Some(file))` when taken, `Ok(None)` when busy.
fn flock_try_exclusive(path: &Path, create: bool) -> Result<Option<std::fs::File>, i32> {
    let f = std::fs::OpenOptions::new()
        .read(true)
        .append(true)
        .create(create)
        .mode(0o600)
        .custom_flags(libc::O_NOFOLLOW | libc::O_NONBLOCK | libc::O_CLOEXEC)
        .open(path)
        .map_err(|e| e.raw_os_error().unwrap_or(libc::EIO))?;
    let fd = std::os::fd::AsRawFd::as_raw_fd(&f);
    let mut st: libc::stat = unsafe { std::mem::zeroed() };
    if unsafe { libc::fstat(fd, &mut st) } != 0 || (st.st_mode & libc::S_IFMT) != libc::S_IFREG {
        return Err(libc::EINVAL);
    }
    if unsafe { libc::flock(fd, libc::LOCK_EX | libc::LOCK_NB) } != 0 {
        let e = fs_twin::errno();
        return if e == libc::EWOULDBLOCK {
            Ok(None)
        } else {
            Err(e)
        };
    }
    Ok(Some(f))
}

fn fail(msg: &str) -> i32 {
    eprintln!("storage: {msg}");
    1
}

pub fn storage_pipeline(root: &str, corpus_path: &str) -> i32 {
    let t0 = Instant::now();
    let root = Path::new(root);
    // 1. Network snapshot.
    let rt = tokio::runtime::Builder::new_current_thread()
        .enable_all()
        .build()
        .unwrap();
    let st = rt.block_on(State::new());
    println!("netwatch {}", net_digest(&st));
    let t_net = Instant::now();
    // 2. State directory.
    let lock = match flock_try_exclusive(&root.join("shell.lock"), true) {
        Ok(Some(f)) => f,
        _ => return fail("flock"),
    };
    if !matches!(
        flock_try_exclusive(&root.join("shell.lock"), false),
        Ok(None)
    ) {
        return fail("second flock was not refused");
    }
    let _ = std::fs::create_dir(root.join("blobs"));
    let _ = std::fs::create_dir(root.join("clones"));
    let corpus = log_corpus();
    for i in 0..64 {
        let off = window_offset(i);
        if fs_twin::write_file_atomic(
            &root.join(format!("blobs/{i:02}")),
            &corpus[off..off + 65536],
            0o644,
            true,
        )
        .is_err()
        {
            return fail("write_file_atomic");
        }
    }
    let mut cow = 0;
    for i in 0..64 {
        match fs_twin::clone_file(
            &root.join(format!("blobs/{i:02}")),
            &root.join(format!("clones/{i:02}")),
        ) {
            Ok(1) => cow += 1,
            Ok(_) => {}
            Err(_) => return fail("clone_file"),
        }
    }
    let mut h = Sha256::new();
    let mut bytes = 0;
    for i in 0..64 {
        let Ok(b) = std::fs::read(root.join(format!("clones/{i:02}"))) else {
            return fail("read clone");
        };
        h.update(&b);
        bytes += b.len();
    }
    println!(
        "fs files=64 bytes={bytes} sha256={} lock=exclusive",
        hex(&h.finalize())
    );
    let t_fs = Instant::now();
    // 3. SQLite.
    use rusqlite::OpenFlags as F;
    let Ok(c) = Connection::open_with_flags(
        root.join("shell.db"),
        F::SQLITE_OPEN_READ_WRITE
            | F::SQLITE_OPEN_CREATE
            | F::SQLITE_OPEN_FULL_MUTEX
            | F::SQLITE_OPEN_URI,
    ) else {
        return fail("open");
    };
    let _ = c.busy_timeout(std::time::Duration::from_millis(5000));
    if c.execute_batch("PRAGMA journal_mode = WAL; PRAGMA synchronous = NORMAL; CREATE TABLE t (id INTEGER PRIMARY KEY, name TEXT, score REAL, data BLOB, n INTEGER);").is_err() {
        return fail("schema");
    }
    let commits = Arc::new(AtomicU64::new(0));
    let hook = commits.clone();
    c.commit_hook(Some(move || {
        hook.fetch_add(1, Ordering::Relaxed);
        false
    }));
    {
        let Ok(mut ins) =
            c.prepare("INSERT INTO t (id, name, score, data, n) VALUES (?, ?, ?, ?, ?)")
        else {
            return fail("prepare");
        };
        let mut blob = [0u8; 32];
        let _ = c.execute_batch("BEGIN");
        for i in 1..=5000i64 {
            let bl = (i % 32) as usize;
            for (j, b) in blob.iter_mut().enumerate().take(bl) {
                *b = ((i as usize * 31 + j) & 0xFF) as u8;
            }
            if ins
                .execute(params![
                    i,
                    format!("w-{i}"),
                    i as f64 * 0.25,
                    &blob[..bl],
                    i * i
                ])
                .is_err()
            {
                return fail("insert");
            }
        }
        if c.execute_batch("COMMIT").is_err() {
            return fail("commit");
        }
    }
    let mut out = Vec::new();
    let rows = {
        let Ok(mut all) = c.prepare("SELECT id, name, score, data, n FROM t ORDER BY id") else {
            return fail("prepare all");
        };
        match frame(&mut all, &mut out) {
            Ok(n) => n,
            Err(_) => return fail("read back"),
        }
    };
    let steps = Arc::new(AtomicU64::new(0));
    let s2 = steps.clone();
    c.progress_handler(
        1000,
        Some(move || s2.fetch_add(1, Ordering::Relaxed) + 1 > 200),
    );
    let preempted = match c.query_row(
        "SELECT count(*) FROM t a, t b WHERE a.n + b.n = 7",
        [],
        |r| r.get::<_, i64>(0),
    ) {
        Ok(_) => false,
        Err(e) => e.sqlite_error_code() == Some(rusqlite::ErrorCode::OperationInterrupted),
    };
    c.progress_handler(0, None::<fn() -> bool>);
    println!(
        "sqlite rows={rows} commits={} sha256={} budget_preempted={}",
        commits.load(Ordering::Relaxed),
        hex(&Sha256::digest(&out)),
        b01(preempted)
    );
    drop(c);
    let t_db = Instant::now();
    // 4. Opus.
    let Ok(raw) = std::fs::read(corpus_path) else {
        return fail("corpus");
    };
    let Ok(mut dec) = opus_rs::OpusDecoder::new(48_000, 2) else {
        return fail("decoder");
    };
    let mut buf = vec![0f32; 960 * 2];
    let mut pcm = Sha256::new();
    let (mut packets, mut samples, mut at) = (0usize, 0usize, 0usize);
    while at + 2 <= raw.len() {
        let n = u16::from_le_bytes([raw[at], raw[at + 1]]) as usize;
        at += 2;
        let Ok(got) = dec.decode(&raw[at..at + n], 960, &mut buf) else {
            return fail("opus decode");
        };
        for v in &buf[..got * 2] {
            pcm.update(v.to_le_bytes());
        }
        samples += got;
        packets += 1;
        at += n;
    }
    println!("opus packets={packets} samples_per_channel={samples}");
    unsafe { libc::flock(std::os::fd::AsRawFd::as_raw_fd(&lock), libc::LOCK_UN) };
    drop(lock);
    let t_end = Instant::now();
    eprintln!(
        "{{\"total_ns\":{},\"net_ns\":{},\"fs_ns\":{},\"sqlite_ns\":{},\"opus_ns\":{},\"cow\":{cow},\"pcm_sha256\":\"{}\"}}",
        (t_end - t0).as_nanos(),
        (t_net - t0).as_nanos(),
        (t_fs - t_net).as_nanos(),
        (t_db - t_fs).as_nanos(),
        (t_end - t_db).as_nanos(),
        hex(&pcm.finalize())
    );
    0
}
