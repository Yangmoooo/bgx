# bgx

Run non-interactive commands in the background, then inspect and stop them by
name from any terminal—even after closing the original one. No daemon required.

```sh
bgx start web -- python3 -m http.server 8000
bgx list --running
bgx log web --tail 20 -f
bgx restart web
bgx stop web
bgx remove web
```

Or let `bgx` pick a unique name:

```sh
name=$(bgx start -- python3 worker.py)
bgx rename "$name" worker
bgx stop --all
bgx prune
```

## Installation

### Prebuilt binary

Download an archive from [Releases](https://github.com/Yangmoooo/bgx/releases)
(`darwin` or `linux`, `arm64` or `amd64`), extract it, and install `bgx` onto
your `PATH`:

```sh
install -Dm755 bgx "$HOME/.local/bin/bgx"   # Linux
# macOS: mkdir -p "$HOME/.local/bin" && install -m 755 bgx "$HOME/.local/bin/bgx"
```

### Build from source

Requires Make, a stable Zig release at least as new as
[.zig-version](.zig-version), and Command Line Tools on macOS:

```sh
make
make install PREFIX="$HOME/.local"          # installs binary + bash/zsh completions
```

Use `make uninstall PREFIX="$HOME/.local"` to remove installed files (task data
is left untouched).

### Shell completion

Completion files live in `completions/` (both in release archives and after
`make install`):

- **Bash (3.2+)**: copy `completions/bgx.bash` (e.g. to
  `~/.local/share/bash-completion/completions/bgx`) and `source` it in
  `~/.bashrc`.
- **Zsh**: copy `completions/_bgx` to a directory on `fpath` (e.g.
  `~/.local/share/zsh/site-functions/_bgx`) and add
  `fpath=("$HOME/.local/share/zsh/site-functions" $fpath)` before `compinit` in
  `~/.zshrc`.

## Commands

| Command | Alias | Description |
| --- | --- | --- |
| `bgx start [NAME] [-r] [-C DIR] -- PROGRAM [ARGS...]` | `s` | Start a command (`-r`/`--replace` stops an active task first; `-C`/`--cwd` sets working dir) |
| `bgx restart NAME [NAME...]` | | Rerun recorded command(s) in their recorded working directory |
| `bgx list [--running] [--json \| -q]` | `ls` | Show status, PID, PGID, uptime, and command (`--json` or `-q`/`--quiet` for scripting) |
| `bgx info NAME [--json]` | | Show full metadata, process IDs, diagnostics, and log path |
| `bgx log NAME [-n N] [-f]` | | Print all or the last `N` lines (`-n`/`--tail`); `-f`/`--follow` streams new output |
| `bgx log NAME [--clear \| -p]` | | Truncate a task's log in place (`--clear`) or print its path (`-p`/`--path`) |
| `bgx stop NAME [NAME...]` | | Stop tasks while keeping their records and logs |
| `bgx stop --all` | | Stop all safely identifiable tasks in the state directory |
| `bgx rename OLD NEW` | | Rename a running or exited task without restarting it |
| `bgx remove NAME [NAME...] [--force]` | `rm` | Delete exited task data (`--force` deletes data only; **never stops processes**) |
| `bgx prune [--dry-run]` | | Delete all exited tasks (or preview with `--dry-run`) |
| `bgx help [COMMAND]` / `bgx version` | `-h` / `-V` | Show detailed help or version |

Run `bgx help COMMAND` for full command details and options.

### Shell syntax & environment variables

`bgx` executes `PROGRAM` directly without an implicit shell. Wrap pipelines,
redirections, or command chains in `sh -c '...'`, and pass environment variables
either from your shell or via `env` (only `env` arguments are saved in `argv`
and reapplied on `restart`):

```sh
bgx start build -- sh -c 'make && ./app'
MODE=prod bgx start worker -- python3 worker.py          # current run only
bgx start worker -- env MODE=prod python3 worker.py      # persisted for restart
```

## Notes & Limits

- **Lightweight, no daemon**: no automatic restarts, reboot recovery, exit-code
  tracking, or interactive terminals. `start` succeeding confirms execution, not
  service readiness.
- **Names & reuse**: names are case-sensitive (1–128 ASCII letters, digits, `_`,
  `-`). Omitting `NAME` generates one like `python3-k7m2`. Reusing an exited
  name, passing `-r`/`--replace`, or running `restart` discards the old record
  and log.
- **Process stopping**: `stop` sends `SIGTERM` to the task's process group
  (escalating to `SIGKILL` after 5s) after verifying boot ID, session, and user.
  Processes that leave the group are outside `bgx`'s control.
- **Status**: `running`, `exited`, `stale` (process identity mismatch), or
  `unknown` (unreadable metadata / inspection error). If `bgx` itself is
  interrupted or killed mid-launch (`SIGINT`/`SIGTERM`/`SIGKILL`), a started
  process may remain unrecorded; `prune` cleans up any leftover `.tmp-*`
  staging directories.
- **State directory**: `BGX_STATE_HOME` → `$XDG_STATE_HOME/bgx` →
  `~/.local/state/bgx`, containing `state.lock` and
  `instances/<encoded-name>/{meta.json,output.log}`. Read-only commands fall
  back to unlocked reads if `state.lock` is absent.
- **Upgrading to v0.6 / Schema 5**: incompatible with earlier formats. Stop
  tasks with the old `bgx`, save any logs you need, and delete the old state
  directory (or set a new `BGX_STATE_HOME`) before upgrading.

## Development

C17 built with Zig (Linux binaries statically link musl). Tests require Python
3; sanitizer checks require Clang.

```sh
make              # Release binary: build/bgx
make debug        # Debug binary: build/debug/bgx
make test         # Integration tests
make check        # Release + ASan/UBSan test suites
make linux-check  # Full Linux check suite (via Apple container on macOS, native on Linux)
make release TAG=dev
```
