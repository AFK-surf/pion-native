//! Head-to-head benchmark twin of `../pion` for Rust `netwatch` (cargo --release).
//!
//! usage: netwatch_bench_rust snapshot <count>
//!        netwatch_bench_rust default_route <count>
//!        netwatch_bench_rust monitor <count>
//!
//! stdout carries only work-derived lines (interface / address counts, the default route
//! interface and the SHA-256 of a canonical dump of the observed state), so both implementations
//! must print identical bytes; timings go to stderr as one JSON object.

use std::time::Instant;

use n0_watcher::Watcher as _;
use netwatch::interfaces::{DefaultRouteDetails, IpNet, State};
use netwatch::netmon::Monitor;
use sha2::{Digest, Sha256};

fn net_line(n: &IpNet) -> String {
    match n {
        IpNet::V4(net) => format!("{}/{}", net.addr(), net.prefix_len()),
        IpNet::V6 { net, scope_id, flags } => format!(
            "{}/{}%{} d{}t{}T{}D{}p{}",
            net.addr(),
            net.prefix_len(),
            scope_id,
            flags.deprecated as u8,
            flags.temporary as u8,
            flags.tentative as u8,
            flags.duplicated as u8,
            flags.permanent as u8
        ),
    }
}

/// Canonical state dump: interfaces sorted by name, each with its up bit and addresses.
fn digest(st: &State) -> String {
    let mut names: Vec<&String> = st.interfaces.keys().collect();
    names.sort();
    let mut text = String::new();
    let mut naddrs = 0;
    for name in &names {
        let iface = &st.interfaces[*name];
        let addrs: Vec<String> = iface.addrs().map(|a| net_line(&a)).collect();
        naddrs += addrs.len();
        text.push_str(&format!("{} up={} [{}]\n", name, iface.is_up() as u8, addrs.join(" ")));
    }
    let def = st.default_route_interface.clone().unwrap_or_else(|| "-".to_string());
    text.push_str(&format!("v4={} v6={} default={}\n", st.have_v4 as u8, st.have_v6 as u8, def));
    if std::env::var_os("NETWATCH_BENCH_DUMP").is_some() {
        eprint!("{text}");
    }
    let sha = Sha256::digest(text.as_bytes());
    let hex: String = sha.iter().map(|b| format!("{b:02x}")).collect();
    format!("interfaces={} addrs={} default={} sha256={}", names.len(), naddrs, def, hex)
}

fn report(samples: &mut [u64], total_ns: u128) {
    samples.sort_unstable();
    let n = samples.len();
    let median = samples[n / 2];
    let p95 = samples[(n * 95 / 100).min(n - 1)];
    let mean = total_ns as f64 / n as f64;
    eprintln!(
        "{{\"impl\":\"rust\",\"count\":{n},\"median_ns\":{median},\"p95_ns\":{p95},\"mean_ns\":{mean:.0},\"total_ns\":{total_ns}}}"
    );
}

fn main() {
    let args: Vec<String> = std::env::args().collect();
    if args.len() != 3 {
        eprintln!("usage: netwatch_bench_rust <snapshot|default_route|monitor> <count>");
        std::process::exit(2);
    }
    let count: usize = args[2].parse().expect("count");
    let rt = tokio::runtime::Builder::new_current_thread().enable_all().build().unwrap();
    let mut samples = Vec::with_capacity(count);
    let start = Instant::now();
    let out = match args[1].as_str() {
        "snapshot" => {
            let mut last = None;
            for _ in 0..count {
                let t = Instant::now();
                let st = rt.block_on(State::new());
                samples.push(t.elapsed().as_nanos() as u64);
                last = Some(st);
            }
            digest(&last.unwrap())
        }
        "default_route" => {
            let mut last = None;
            for _ in 0..count {
                let t = Instant::now();
                let r = rt.block_on(DefaultRouteDetails::new());
                samples.push(t.elapsed().as_nanos() as u64);
                last = Some(r);
            }
            let name = last.unwrap().map(|r| r.interface_name).unwrap_or_else(|| "-".to_string());
            format!("default_route={name}")
        }
        "monitor" => {
            let mut ok = 0;
            for _ in 0..count {
                let t = Instant::now();
                rt.block_on(async {
                    let mon = Monitor::new().await.expect("monitor");
                    let st = mon.interface_state().get();
                    if !st.interfaces.is_empty() {
                        ok += 1;
                    }
                    drop(mon);
                });
                samples.push(t.elapsed().as_nanos() as u64);
            }
            format!("monitor_cycles={ok}")
        }
        other => {
            eprintln!("unknown workload {other}");
            std::process::exit(2);
        }
    };
    let total = start.elapsed().as_nanos();
    println!("{out}");
    report(&mut samples, total);
}
