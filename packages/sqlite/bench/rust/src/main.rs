//! Rust `rusqlite` twin of `../pion` (see its header for the modes). Same SQL, same data, same
//! row frame encoding, so stdout (counts + SHA-256 of every frame) must be byte-identical; timings
//! go to stderr as one JSON object.

use std::sync::atomic::{AtomicBool, AtomicU64, AtomicU8, Ordering};
use std::sync::Arc;
use std::time::{Duration, Instant};

use rusqlite::backup::{Backup, StepResult};
use rusqlite::types::ValueRef;
use rusqlite::{params, Connection, Statement};
use sha2::{Digest, Sha256};

const ROWS: i64 = 10000;
const PRAGMAS: &str = "PRAGMA journal_mode = WAL; PRAGMA synchronous = NORMAL; PRAGMA secure_delete = OFF;";
const SCHEMA: &str = "CREATE TABLE t (id INTEGER PRIMARY KEY, name TEXT, score REAL, data BLOB, n INTEGER);";
const FILL: &str = "INSERT INTO t (id, name, score, data, n) WITH RECURSIVE r(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM r WHERE i < 10000) SELECT i, 'name-' || i || '-名', CASE WHEN i % 13 = 0 THEN NULL ELSE i * 0.5 END, CASE WHEN i % 9 = 0 THEN NULL ELSE CAST(printf('%0*d', i % 48, i) AS BLOB) END, i * 1000003 - 5000000000 FROM r;";
const BIG: &str = "CREATE TABLE big AS WITH RECURSIVE r(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM r WHERE i < 30000) SELECT i AS id, printf('%0400d', i) AS pad FROM r;";
const LOOKUP: &str = "SELECT id, name, score, data, n FROM t WHERE id = ?";
const ALL: &str = "SELECT id, name, score, data, n FROM t ORDER BY id";

fn die(msg: impl std::fmt::Display) -> ! {
    eprintln!("sqlite_bench_rust: {msg}");
    std::process::exit(2)
}

fn hex(d: &[u8]) -> String {
    d.iter().map(|b| format!("{b:02x}")).collect()
}

/// The positional row frame cell encoding (identical to the Pion package's).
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
            let s = String::from_utf8_lossy(b);
            out.push(3);
            out.extend_from_slice(&(s.len() as u32).to_le_bytes());
            out.extend_from_slice(s.as_bytes());
        }
        ValueRef::Blob(b) => {
            out.push(4);
            out.extend_from_slice(&(b.len() as u32).to_le_bytes());
            out.extend_from_slice(b);
        }
        ValueRef::Null | ValueRef::Real(_) => out.push(0),
    }
}

/// Runs `stmt` with `p` and appends one frame (header + every cell) to `out`.
fn frame<P: rusqlite::Params>(stmt: &mut Statement<'_>, p: P, out: &mut Vec<u8>) -> rusqlite::Result<()> {
    let cols = stmt.column_count();
    let start = out.len();
    out.push(0);
    out.extend_from_slice(&[0; 4]);
    out.extend_from_slice(&(cols as u32).to_le_bytes());
    let mut rows = 0u32;
    let mut q = stmt.query(p)?;
    while let Some(row) = q.next()? {
        rows += 1;
        for i in 0..cols {
            cell(out, row.get_ref(i)?);
        }
    }
    out[start + 1..start + 5].copy_from_slice(&rows.to_le_bytes());
    Ok(())
}

/// `FULL_MUTEX`: the serialized threading mode the Pion bridge always opens with (rusqlite's
/// default is `NO_MUTEX`); selected by the `-fm` mode suffix.
static FULL_MUTEX: AtomicBool = AtomicBool::new(false);

fn open(path: &str, fill: bool) -> Connection {
    let c = if FULL_MUTEX.load(Ordering::Relaxed) {
        use rusqlite::OpenFlags as F;
        Connection::open_with_flags(path, F::SQLITE_OPEN_READ_WRITE | F::SQLITE_OPEN_CREATE | F::SQLITE_OPEN_URI | F::SQLITE_OPEN_FULL_MUTEX)
    } else {
        Connection::open(path)
    }
    .unwrap_or_else(|e| die(e));
    c.execute_batch(PRAGMAS).unwrap_or_else(|e| die(e));
    c.execute_batch(SCHEMA).unwrap_or_else(|e| die(e));
    if fill {
        c.execute_batch(FILL).unwrap_or_else(|e| die(e));
    }
    c
}

fn timing(total_ns: u128, ops: usize, extra: &str) {
    eprintln!("{{\"total_ns\":{total_ns},\"ops\":{ops},\"ns_per_op\":{}{extra}}}", total_ns / ops as u128);
}

/// The budget gate the way a rusqlite program builds it: one progress handler per connection,
/// armed and disarmed per statement through atomics.
struct Gate {
    armed: AtomicBool,
    looks: AtomicU64,
    max_steps: AtomicU64,
    by: AtomicU8,
}

fn point(path: &str, count: usize, budget: bool) {
    let c = open(path, true);
    let gate = Arc::new(Gate { armed: AtomicBool::new(false), looks: AtomicU64::new(0), max_steps: AtomicU64::new(u64::MAX), by: AtomicU8::new(0) });
    if budget {
        let g = gate.clone();
        c.progress_handler(
            1000,
            Some(move || {
                if !g.armed.load(Ordering::Acquire) {
                    return false;
                }
                let looks = g.looks.fetch_add(1, Ordering::Relaxed) + 1;
                if looks.saturating_mul(1000) > g.max_steps.load(Ordering::Relaxed) {
                    g.by.store(1, Ordering::Relaxed);
                    return true;
                }
                false
            }),
        );
    }
    let mut stmt = c.prepare(LOOKUP).unwrap_or_else(|e| die(e));
    let mut out = Vec::with_capacity(count * 64);
    let t0 = Instant::now();
    for i in 0..count {
        let id = (i as i64 * 7919) % ROWS + 1;
        if budget {
            gate.max_steps.store(1_000_000, Ordering::Relaxed);
            gate.looks.store(0, Ordering::Relaxed);
            gate.by.store(0, Ordering::Relaxed);
            gate.armed.store(true, Ordering::Release);
        }
        frame(&mut stmt, [id], &mut out).unwrap_or_else(|e| die(e));
        if budget {
            gate.armed.store(false, Ordering::Release);
        }
    }
    let total = t0.elapsed().as_nanos();
    println!("point lookups={count} bytes={} sha256={}", out.len(), hex(&Sha256::digest(&out)));
    timing(total, count, "");
}

fn write(path: &str, rows: usize, txns: usize) {
    let c = open(path, false);
    let commits = Arc::new(AtomicU64::new(0));
    let hook = commits.clone();
    c.commit_hook(Some(move || {
        hook.fetch_add(1, Ordering::Relaxed);
        false
    }));
    let per = rows / txns;
    let mut blob = [0u8; 32];
    {
        let mut ins = c.prepare("INSERT INTO t (id, name, score, data, n) VALUES (?, ?, ?, ?, ?)").unwrap_or_else(|e| die(e));
        let t0 = Instant::now();
        for t in 0..txns {
            c.execute_batch("BEGIN").unwrap_or_else(|e| die(e));
            for k in 0..per {
                let i = (t * per + k + 1) as i64;
                let bl = (i % 32) as usize;
                for (j, b) in blob.iter_mut().enumerate().take(bl) {
                    *b = ((i as usize * 31 + j) & 0xFF) as u8;
                }
                ins.execute(params![i, format!("w-{i}"), i as f64 * 0.25, &blob[..bl], i * i]).unwrap_or_else(|e| die(e));
            }
            c.execute_batch("COMMIT").unwrap_or_else(|e| die(e));
        }
        let total = t0.elapsed().as_nanos();
        let mut all = c.prepare(ALL).unwrap_or_else(|e| die(e));
        let mut out = Vec::new();
        frame(&mut all, [], &mut out).unwrap_or_else(|e| die(e));
        let n = u32::from_le_bytes(out[1..5].try_into().unwrap());
        println!("write rows={n} txns={txns} commits={} sha256={}", commits.load(Ordering::Relaxed), hex(&Sha256::digest(&out)));
        timing(total, per * txns, "");
    }
}

fn bulk(path: &str, iters: usize) {
    let c = open(path, true);
    let mut stmt = c.prepare(ALL).unwrap_or_else(|e| die(e));
    let mut samples = Vec::with_capacity(iters);
    let mut first = String::new();
    let (mut rows, mut bytes) = (0u32, 0usize);
    let mut out: Vec<u8> = Vec::with_capacity(4096);
    for it in 0..iters {
        let t0 = Instant::now();
        out.clear();
        // query_map + the positional binary encoding, row by row.
        let cols = stmt.column_count();
        out.push(0);
        out.extend_from_slice(&[0; 4]);
        out.extend_from_slice(&(cols as u32).to_le_bytes());
        let mut n = 0u32;
        {
            let buf = &mut out;
            let mapped = stmt
                .query_map([], |row| {
                    for i in 0..cols {
                        cell(buf, row.get_ref(i)?);
                    }
                    Ok(())
                })
                .unwrap_or_else(|e| die(e));
            for r in mapped {
                r.unwrap_or_else(|e| die(e));
                n += 1;
            }
        }
        out[1..5].copy_from_slice(&n.to_le_bytes());
        samples.push(t0.elapsed().as_nanos());
        if it == 0 {
            first = hex(&Sha256::digest(&out));
            rows = n;
            bytes = out.len();
        }
    }
    let total: u128 = samples.iter().sum();
    samples.sort();
    println!("bulk rows={rows} cols=5 bytes={bytes} sha256={first}");
    timing(total, iters, &format!(",\"median_iter_ns\":{}", samples[iters / 2]));
}

fn open_memory() -> Connection {
    if FULL_MUTEX.load(Ordering::Relaxed) {
        use rusqlite::OpenFlags as F;
        Connection::open_with_flags(":memory:", F::SQLITE_OPEN_READ_WRITE | F::SQLITE_OPEN_CREATE | F::SQLITE_OPEN_URI | F::SQLITE_OPEN_FULL_MUTEX)
    } else {
        Connection::open_in_memory()
    }
    .unwrap_or_else(|e| die(e))
}

/// `rusqlite::backup::Backup` into a fresh in-memory connection per iteration: 100 pages per step
/// through `run_to_completion` (no pause), or every page in one `step(-1)`.
fn backup(path: &str, iters: usize, all_at_once: bool) {
    let c = open(path, true);
    c.execute_batch(BIG).unwrap_or_else(|e| die(e));
    let mut samples = Vec::with_capacity(iters);
    let mut line = String::new();
    for it in 0..iters {
        let mut dst = open_memory();
        let t0 = Instant::now();
        let pagecount = {
            let b = Backup::new(&c, &mut dst).unwrap_or_else(|e| die(e));
            if all_at_once {
                match b.step(-1).unwrap_or_else(|e| die(e)) {
                    StepResult::Done => {}
                    _ => die("backup step(-1) did not finish"),
                }
            } else {
                b.run_to_completion(100, Duration::ZERO, None).unwrap_or_else(|e| die(e));
            }
            b.progress().pagecount
        };
        samples.push(t0.elapsed().as_nanos());
        if it == iters - 1 {
            let mut all = dst.prepare(ALL).unwrap_or_else(|e| die(e));
            let mut out = Vec::new();
            frame(&mut all, [], &mut out).unwrap_or_else(|e| die(e));
            let n = u32::from_le_bytes(out[1..5].try_into().unwrap());
            let (bn, bl): (i64, i64) = dst
                .query_row("SELECT count(*), sum(length(pad)) FROM big", [], |r| Ok((r.get(0)?, r.get(1)?)))
                .unwrap_or_else(|e| die(e));
            line = format!("backup pages={pagecount} rows={n} big={bn}/{bl} sha256={}", hex(&Sha256::digest(&out)));
        }
    }
    let total: u128 = samples.iter().sum();
    samples.sort();
    println!("{line}");
    timing(total, iters, &format!(",\"median_iter_ns\":{}", samples[iters / 2]));
}

fn arg(args: &[String], i: usize, d: usize) -> usize {
    args.get(i).and_then(|s| s.parse().ok()).unwrap_or(d)
}

fn main() {
    let args: Vec<String> = std::env::args().collect();
    if args.len() < 3 {
        die("usage: sqlite_bench_rust point|budget|write|bulk|backup|backup-all[-fm] <db> ...");
    }
    let path = &args[2];
    let mode = match args[1].strip_suffix("-fm") {
        Some(m) => {
            FULL_MUTEX.store(true, Ordering::Relaxed);
            m
        }
        None => args[1].as_str(),
    };
    match mode {
        "point" => point(path, arg(&args, 3, 50000), false),
        "budget" => point(path, arg(&args, 3, 50000), true),
        "write" => write(path, arg(&args, 3, 10000), arg(&args, 4, 100)),
        "bulk" => bulk(path, arg(&args, 3, 30)),
        "backup" => backup(path, arg(&args, 3, 15), false),
        "backup-all" => backup(path, arg(&args, 3, 15), true),
        m => die(format!("unknown mode {m}")),
    }
}
