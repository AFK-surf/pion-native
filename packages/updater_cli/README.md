# updater_cli

The helper program that updates an app beside it. The app downloads nothing over itself: it starts this program, ends,
and the helper checks the new build, puts it in place, starts it, watches it and goes back when it fails. The state
machine is [`updater`](https://github.com/AFK-surf/pion-packages/tree/main/packages/updater), what it asks of the system
[`updater_sys`](../updater_sys).

```sh
pionc build --release -o invar-updater packages/updater_cli
```

| Command | |
| --- | --- |
| `verify-manifest`, `stage` | Checks a signed manifest (Ed25519, newer build, system version, revoked and quarantined builds). An `expires` in it is ignored, and `--no-require-expiry` is still accepted; downloads or takes the artifact and checks its SHA-256 and size |
| `apply-mac` | macOS: exchanges the app bundle for the new one in one step (`RENAME_SWAP`). The app's path stays, and with it what macOS granted the app |
| `apply-win --root <dir>` | Windows: the fixed layout below |
| `apply-win --install-dir <dir>` | Windows: a portable folder, file by file, leaving the person's own files alone |
| `stage-slot`, `launch-slot` | Linux: one directory for each build, and a launcher that starts the current one. On Windows `stage-slot` is refused, `launch-slot` still opens an install made that way |
| `commit-health` | The app says that it is well |
| `migration-barrier` | The app asks before it changes its data in a way that older builds cannot read |
| `managed-env [--path <install>]` | Who manages the install, as JSON |
| `recover` | After a crash or a power cut: finishes or undoes what was under way. Can be run any number of times |
| `make-delta`, `sign-manifest` | For the release side |

## When a new build is kept, and when not

1. **It ends before it said it is well**: rolled back at once. The first time the build may be tried again. The second
   time it is quarantined. `stage-slot --clear-quarantine` takes that back.
2. **It asked for the `migration-barrier`**: never rolled back, whatever happens, nor to any build older than the one
   that asked. If it fails later, or says nothing for 300 s, it stays in place and is marked bad, so that a newer build
   replaces it. One that still runs is not ended.
3. **It runs and says nothing**: it has 300 s. A slow disk, a virus scanner or a long first start is no reason to end
   it. `--health-timeout-ms` is accepted and has no effect.
4. **It is well** only by a receipt with this trial's nonce, build and process. Where macOS did not tell the PID in
   time, the process has to run from the updated app, and its PID is written down before it is believed.

The new build finds `INVAR_UPDATER_NONCE`, `INVAR_UPDATER_BUILD` and `INVAR_UPDATER_STATE_DIR` in its environment, and
`commit-health` and `migration-barrier` read them. So the app runs:

```sh
invar-updater migration-barrier --pid <own pid>   # only before a change to the data; begin only when it ends with 0
invar-updater commit-health --pid <own pid>       # once the app works
```

`migration-barrier` ends with another status when a rollback may be under way or the barrier could not be written. The
app must leave its data alone then. A barrier is never lowered. No command puts an older build in place or opens one,
whatever the journal says. While a barrier cannot be read there is no rollback, and `launch-slot` opens the newest build
it knows.

## The fixed layout on Windows

```text
<root>\current\<App>.exe   the build that runs: shortcuts, pinned icons and firewall rules keep pointing at it
<root>\lkg\                the last good build
<root>\staged\             the next one, whole and checked, before the switch
<root>\state\              the updater's own (--state-dir)
```

A switch is two renames on one volume: `current` to `lkg`, `staged` to `current`. There are no links. If the second
rename fails, `lkg` goes back to `current`.

- Run the helper from a copy outside of `current`, `lkg` and `staged`. Windows renames no directory that a program runs
  from, so the helper refuses to start there.
- If the machine stops between the two renames there is no `current` until `recover` runs. Run it from that same outside
  copy, for example at logon.

## Before the switch

- `apply-mac`, `apply-win` and `stage-slot` leave an install alone that lies with a store or a package manager, or whose
  `INVAR_UPDATER_MANAGED_BY` names one or a container. A container alone, without that variable, is told by
  `managed-env`, which the app asks before it offers an update.
- `--preflight-version <v>` runs the new build with `--version` first, and nothing is switched unless it ends well and
  names `v`. `apply-mac` also takes `--preflight-exe <path in the bundle>`. It is off by default, because an app that
  does not know `--version` would open its window instead.

## Changed behaviour

| Version | Before | Now | What to change |
| --- | --- | --- | --- |
| 0.1.2 | It did not compile with Pion 0.3.0: `updater`, `crypto`, `flate` and `base64` still said `#verify`. | It takes `updater` 0.3.10 and the others from the same commit. | No action needed. |
| 0.1.1 | Recovery from an unreadable migration barrier could use an older journal or last-known-good build. | When the migration barrier is unreadable and the journal supplies no build, the newest executable release slot also sets the minimum build that may be opened. | No action needed. |
