//! Rust twin of `../pion` (see `../pion/src/main.pion` for the commands): same arguments, same
//! stdout bytes, timings on stderr.

mod fixtures;
mod fs_twin;
mod quic_e2e;
mod relay;
mod storage;

fn arg<T: std::str::FromStr>(args: &[String], i: usize, default: T) -> T {
    args.get(i).and_then(|s| s.parse().ok()).unwrap_or(default)
}

fn main() {
    let args: Vec<String> = std::env::args().collect();
    let cmd = args.get(1).map(String::as_str).unwrap_or("");
    let group = args.get(2).cloned().unwrap_or_else(|| "x25519".into());
    let code = match cmd {
        "quic-stream" => quic_e2e::run_pair(
            &group,
            quic_e2e::Script {
                upload: arg(&args, 3, 16777216),
                datagrams: 0,
                rebind_at: -1,
                echo: 0,
            },
            cmd,
        ),
        "quic-dgram" => quic_e2e::run_pair(
            &group,
            quic_e2e::Script {
                upload: 0,
                datagrams: arg(&args, 3, 10000),
                rebind_at: arg(&args, 4, 5000),
                echo: arg(&args, 5, 262144),
            },
            cmd,
        ),
        "quic-hs" => quic_e2e::run_handshakes(
            &group,
            arg(&args, 3, 200),
            args.get(4).map(String::as_str).unwrap_or(""),
            cmd,
        ),
        "relay-pipeline" => relay::relay_pipeline(arg(&args, 2, 2048), arg(&args, 3, 16384)),
        "storage" => storage::storage_pipeline(
            args.get(2).map(String::as_str).unwrap_or("."),
            args.get(3).map(String::as_str).unwrap_or(""),
        ),
        "serve" => quic_e2e::run_server(arg(&args, 2, 0)),
        "connect" => quic_e2e::run_client(
            arg(&args, 2, 0),
            args.get(3).map(String::as_str).unwrap_or("x25519"),
            quic_e2e::Script {
                upload: arg(&args, 4, 0),
                datagrams: arg(&args, 5, 0),
                rebind_at: arg(&args, 6, -1),
                echo: arg(&args, 7, 0),
            },
        ),
        _ => {
            eprintln!("usage: shell_e2e_rust quic-stream|quic-dgram|quic-hs|serve|connect ...");
            2
        }
    };
    std::process::exit(code);
}
