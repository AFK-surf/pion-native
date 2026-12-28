# updater_sys

What a program needs of the system to replace itself with a newer build, on macOS, Linux and Windows. The program that
puts it together is [`updater_cli`](../updater_cli).

| Part | Functions |
| --- | --- |
| Putting a build in place | `atomic_swap` (macOS: `renamex_np(RENAME_SWAP)`, one step, so the bundle's path never goes away and what macOS granted the app at that path stays), `rename_retry`, `same_volume`, `link_or_copy`, `rm_rf` |
| Files that survive a crash | `write_file_atomic`, `file_write_open` / `file_write_chunk` / `file_write_close`, `file_sha256`, `read_file_range` |
| One updater at a time | `lock_try`, `lock_release` |
| Programs | `spawn_detached`, `spawn_wait`, `run_capture`, `pid_alive`, `pid_exe_path`, `wait_pid_gone`, `terminate_pid`, `set_cwd` |
| macOS apps | `mac_verify_bundle` (signature, designated requirement, build), `mac_open` (tells an app that crashed from one the system refused), `mac_terminate_bundle`, `resolve_translocated`, `strip_quarantine` |
| Before a switch | `detect_managed_env`, `install_owner`, `probe_version` |
| Download | `http_download` (HTTPS through the system: `NSURLSession`, WinHTTP; on Linux the `curl` program) |

```pion
import "updater_sys"

fn may_update(app_dir : String, new_exe : String, version : String) -> Result[Unit, String] {
  if !updater_sys::detect_managed_env().allows_self_update() { return Err("managed by someone else") }
  match updater_sys::install_owner(app_dir) {
    Some(owner) => return Err("managed by " + owner.name())
    None => ()
  }
  updater_sys::probe_version(new_exe, version)
}
```

## Who manages an install

`detect_managed_env()` looks at this process: a container, Kubernetes, Flatpak, Snap, the Mac App Store, the Microsoft
Store and Homebrew own the program, so it must not replace itself. systemd and launchd only start it again, so it may
replace itself but must not start itself a second time (`is_supervised`). `INVAR_UPDATER_MANAGED_BY` says it outright:
`self`, `docker`, `kubernetes`, `homebrew`, `systemd` or `launchd`.

An app that a Homebrew cask put into `/Applications` looks like any other there. Set the variable where that matters.

`probe_version(exe, version)` runs `exe --version` for at most 10 s. It has to end with status 0 and name the version as
a word of its own (`1.2.3` is not in `11.2.30`).

## Handles

A lock and a file writer are values whose handle is private. C keeps what the system gave in a table of 256 places and
hands out `generation << 16 | place`, so a stale or a forged handle, or one of the other kind, is refused. Text with a
NUL in it is refused, never cut short.

`mac_open` watches for the app's process by looking at the list of processes. On a busy Mac one that lives only a few
milliseconds can be missed: then the answer is that it did not open, without how it ended.

There is no iOS or Android part: apps there are updated by their store.

## Changed behaviour

| Version | Before | Now | What to change |
| --- | --- | --- | --- |
| 0.1.1 | macOS linked AppKit at startup. HTTPS redirects depended on the platform. | AppKit loads on demand for LaunchServices calls. HTTPS downloads refuse redirects to HTTP. A swapped or restored .app gets a fresh mtime and LaunchServices registration. | Keep redirects on HTTPS. |
