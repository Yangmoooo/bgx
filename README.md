# bgx

Run non-interactive commands in the background, then find and stop them by name
from any terminal—even after closing the original one.

```sh
bgx start web -- python3 -m http.server 8000
bgx list --running
bgx log web --tail 20
bgx restart web
bgx stop web
bgx start web -- python3 -m http.server 9000
bgx stop web
bgx remove web
```

Or let bgx choose a name for each run:

```sh
name=$(bgx start -- python3 worker.py)
bgx log "$name" --tail 20 -f
bgx stop "$name"
```

## Installation

Download an archive from [Releases](https://github.com/Yangmoooo/bgx/releases)
for your system: `darwin` for macOS or `linux`, and `arm64` for Apple Silicon /
AArch64 or `amd64` for Intel / x86-64. Extract it and open a terminal in the
extracted directory. Install the binary without cloning the repository or
installing build tools:

```sh
mkdir -p "$HOME/.local/bin"
install -m 755 bgx "$HOME/.local/bin/bgx"
```

Add `export PATH="$HOME/.local/bin:$PATH"` to your shell startup file if that
directory is not already on `PATH`.

### Shell completion

The archive includes both completion files. Install the one for your shell from
the extracted directory; no `make` command is needed.

**Bash 3.2 or later**

```sh
mkdir -p "$HOME/.local/share/bash-completion/completions"
install -m 644 completions/bgx.bash "$HOME/.local/share/bash-completion/completions/bgx"
```

Add this to `~/.bashrc`, and run the same line to enable completion immediately:

```sh
source "$HOME/.local/share/bash-completion/completions/bgx"
```

For a bash login shell, ensure `~/.bash_profile` sources `~/.bashrc`.

**Zsh**

```sh
mkdir -p "$HOME/.local/share/zsh/site-functions"
install -m 644 completions/_bgx "$HOME/.local/share/zsh/site-functions/_bgx"
```

Add this to `~/.zshrc`, **before** your existing `compinit` or shell framework
initialization:

```zsh
fpath=("$HOME/.local/share/zsh/site-functions" $fpath)
```

If you do not already initialize completion, add these lines after it:

```zsh
autoload -Uz compinit
compinit
```

Open a new zsh terminal to activate completion.

Tab completes commands, options, and current run names, including exited runs.
`restart`, `stop`, and `remove` omit names already entered; `rename` completes
only the old name. Names are refreshed from the selected state directory on each completion.
Completion stops after `--`; the launched program's arguments are not completed.

### Build from source

In a repository checkout, building requires Make and a stable Zig release at
least as new as [.zig-version](.zig-version), plus Command Line Tools on macOS:

```sh
make
make install PREFIX="$HOME/.local"
```

This installs the binary and both completion files at the paths above. Follow
the shell configuration steps to enable completion.

CI uses the exact version in `.zig-version`, including for release packages.
Newer local toolchains are allowed; compiler, linker, and libc changes can still
affect builds. Use `ZIG=/path/to/zig make` to select a toolchain.

Local builds derive their version from Git: a clean `v0.4.0` tag becomes
`0.4.0`, and later commits produce versions such as `0.4.0-2-g21f850e`.
Uncommitted changes to tracked files append `-dirty`; untracked files are not
included. Without a matching tag the version is `dev-g<commit>`, and without
Git metadata it falls back to `dev`. Override it with `make VERSION=custom`.

To uninstall a manual installation, delete the installed binary and completion
files and remove the corresponding shell configuration. From a checkout, you
can instead use `make uninstall PREFIX="$HOME/.local"` to delete the installed
files. Neither method stops runs or removes their state directory.

## Usage

| Command | Description |
| --- | --- |
| `bgx start [NAME] -- PROGRAM [ARGS...]` | Start a command and print its name |
| `bgx restart NAME [NAME...]` | Restart recorded commands under the same names |
| `bgx list [--running]` | Show status, PID, PGID, uptime, and command. Use `--running` for active tasks |
| `bgx info NAME` | Show task details, launch diagnostics, and log paths |
| `bgx log NAME [--tail N] [-f]` | Print all or the last N lines; `-f`/`--follow` streams new output |
| `bgx log NAME --clear` | Clear a task's log while letting the task continue |
| `bgx stop NAME [NAME...]` | Stop runs, keeping their records and logs |
| `bgx stop --all` | Stop all safely identifiable runs in the current state directory |
| `bgx rename OLD NEW` | Change a run's name without restarting it or replacing its log |
| `bgx remove NAME [NAME...]` | Delete exited runs' records and logs |
| `bgx remove NAME [NAME...] --force` | Delete data only; **does not stop processes** |
| `bgx prune [--dry-run]` | Delete all exited tasks, or preview the selection |
| `bgx help [COMMAND]` / `bgx version` | Show help or version |

Use `bgx help COMMAND` or add `-h`/`--help` anywhere in a command's arguments
before `--`. Arguments after `--` in `start` are passed to the launched program;
your shell still interprets unquoted shell syntax before bgx receives them.

Names are case-sensitive, unique within a state directory, and contain 1–128 ASCII
letters, digits, `_`, or `-`, beginning with a letter or digit. Without a name,
bgx uses the program's basename (normalized to lowercase ASCII, up to 24
characters, falling back to `task`) plus four random letters/digits, such as
`python3-k7m2`. Generated names avoid all existing entries, including exited runs.
Wrappers keep their own name: `env ...` produces `env-xxxx`.

An explicit name can be reused after its run has exited. **Reuse discards the
previous record and log, even if the new command fails to start.** Running,
stale, unknown, or unreadable records block reuse. Each name retains only its
latest run; there is no run history or automatic supervision.

Every start uses the current directory and environment, disables terminal input,
and combines stdout and stderr in one log. Success prints only the name to
stdout. Errors go to stderr; launch errors include the name so retained records
can be inspected. `s` is an alias for `start`.

`restart` reuses each run's recorded argv and working directory, keeping the same
name (including automatically generated names). It inherits the environment of
the current invocation, including `PATH`. The working directory is checked
before stopping the old run; if stopping fails, no new process is launched.
Already-exited runs can be restarted too.

```sh
bgx restart web worker
```

A state lock serializes mutations across stop and start. Starting the new run
discards the old record and log, just like explicit name reuse; failure does not
revive the old process or restore its output. Launch failures retain the command
and diagnostics, so they can be retried. Existing `log -f` viewers stay on the
old log; open a new viewer to follow the restarted run. `restart` prints one
name per successful restart and rejects duplicate names before restarting
anything.

Use `rename` to give an automatically named run a memorable name, or change an
explicit name. Running and exited runs can be renamed. The destination must be
unused, even by an exited run; stale, unknown, or invalid source records are
refused. The old name stops working immediately, while existing `log -f` viewers
continue following the same file. Renaming a valid run to its current name is a no-op.

```sh
bgx rename python3-k7m2 worker
bgx stop web worker
bgx remove web worker
```

`restart`, `stop`, and `remove` process names in order and continue after
individual errors. Any failure produces a nonzero exit status and leaves
completed operations in effect. Syntax errors are rejected before any operation.
`remove --force` applies to every supplied name and succeeds for missing names.
`ls` and `rm` are aliases for `list` and `remove`.

A single state lock coordinates concurrent commands: read-only metadata queries
(`list`, `info`, `log`, `prune --dry-run`) take a shared lock and release it
before inspecting processes or streaming logs, while mutating commands take an
exclusive lock.

`stop --all` keeps records and logs and succeeds if there is nothing to stop.
Stale, unknown, or unreadable records are reported and skipped. The command
continues after errors and exits nonzero if any occurred. Use `--all` without
explicit names.

### Shell commands

bgx executes a program directly. For pipelines, redirection, or command chains,
use an explicit shell or a script:

```sh
bgx start pipeline -- sh -c 'producer | filter | consumer'
bgx start build -- sh -c 'make && ./app'
bgx start import -- sh -c 'processor < input.txt > output.txt'
```

In `bgx start -- producer | consumer`, only `producer` runs under bgx;
`consumer` receives the name printed by bgx, not the producer's output.
Likewise, an outer `> file` redirects bgx's name output, and an outer `< file`
does not replace the background command's disabled stdin. Put these operators
inside the shell command when they belong to the background work.

Your current shell expands unquoted wildcards, variables, and command
substitutions first. Single quotes around a `sh -c` command defer those
expansions to that shell. For values containing spaces or shell characters,
pass arguments instead of inserting them into shell code:

```sh
bgx start -- sh -c 'processor < "$1"' sh "$input_file"
```

Shell aliases, functions, and builtins are not standalone executables. Use a
script or explicitly load their definitions in the appropriate shell; `sh -c`
does not automatically inherit them. Keep commands in the foreground inside
that shell; bgx already detaches them. `stop` targets the process group, normally
including pipeline members; programs that detach themselves can escape it.
When starting a shell, launch success confirms the shell executed, not that its
pipeline or later commands succeeded. Check the log for their errors.

### Environment variables

Background commands inherit bgx's environment. To set variables for a command,
use `env`, or set them before invoking bgx in your shell:

```sh
bgx start worker -- env MODE=prod TOKEN="$TOKEN" python3 worker.py
MODE=prod bgx start worker -- python3 worker.py
```

Run these as alternatives. The first sets variables for the launched command;
the second also sets them for bgx itself. Exported variables are inherited
automatically; unexported shell variables are not.

`bgx start worker -- MODE=prod python3 worker.py` does not work: bgx treats
`MODE=prod` as the program name. For shell syntax, assignments can go inside the
shell command instead:

```sh
bgx start worker -- sh -c 'MODE=prod python3 worker.py'
```

bgx records argv, but does not save a separate environment snapshot. Values
passed through `env KEY=value` are part of argv and appear in saved metadata and
command listings. Prefer inherited environment variables for sensitive values.
On restart, inherited values come from the new invocation: `MODE=prod bgx start
worker -- PROGRAM` does not save `MODE` for later. To repeat the same assignment,
use `bgx start worker -- env MODE=prod PROGRAM`, or supply it again when calling
`restart`.

## Behavior and limits

- Successful launch confirms execution, not service readiness or eventual success.
- Launch failures retain the failed run's command, diagnostics, and empty log;
  `info` explains the failure and its name can be reused. If saving the record
  itself fails (for example, disk full or metadata too large), no record is left
  behind. There is no rollback to an older run.
- Status is `running`, `exited`, `stale` (identity mismatch), or `unknown`
  (unreadable metadata or process inspection error). If `bgx` itself is
  interrupted or killed mid-launch (for example by `SIGINT`, `SIGTERM`, or
  `SIGKILL`), a started process may remain unrecorded; inspect and stop any
  remaining processes before clearing damaged records with `remove --force`.
- `list` shows the live group leader's process ID (PID) and the process group
  ID (PGID) that `stop` targets. They start out equal. If a wrapper exits while
  its workers keep running in the group, PID becomes `-` and PGID stays visible.
  `info` keeps the recorded IDs and shows whether a running group still has a
  live leader. bgx checks the group's session and user before sending signals.
- `stop` refuses `stale`/`unknown` tasks. It sends TERM to the process group, waits
  up to 5 seconds, then sends KILL and waits up to 2 more. Processes that leave
  the group are outside bgx's control; commands using `sudo` may need manual stopping.
- `list` reports invalid entries on stderr, continues listing other tasks, and
  returns nonzero. It skips directories whose names cannot be decoded. A task
  with unreadable metadata appears as `unknown` unless you use `--running`.
  An invalid directory name aborts `stop --all` and `prune` before either acts.
- `info` is read-only and returns success for readable records regardless of status.
  Recorded PIDs are historical information, not proof of a live process.
- `log -f` follows the opened log even after task exit or name replacement; run it
  again to view a new execution. `--tail 0 -f` shows only new output. Observed
  truncation restarts reading at the beginning; Ctrl-C stops only the viewer.
- Logs grow without an automatic size limit. `bgx log NAME --clear` discards
  existing output from a running or exited task. For `stale` or `unknown` tasks,
  you can still read the log, but bgx refuses to clear it. Use `--clear` without
  `--tail` or `--follow`. Running tasks keep appending to the same file after
  clearing.
  If a log grows back to its previous size between checks, an existing `log -f`
  can miss the first new bytes. Open a new follower after clearing to read them.
- `prune` deletes only tasks assessed as `exited` and sweeps any leftover
  temporary staging directories (`.tmp-*`). It preserves running, stale, unknown,
  and unreadable tasks; errors are reported without blocking other candidates
  and cause a nonzero exit. `--dry-run` changes nothing.
- No automatic restarts, reboot recovery, interactive terminals, or final exit codes.

## Data

State directory, in priority order: `BGX_STATE_HOME`, `$XDG_STATE_HOME/bgx`,
`~/.local/state/bgx`.

```text
state.lock        # Shared/exclusive flock coordinating concurrent commands
instances/<encoded-name>/
  meta.json       # This run's command, directory, process identity, and state
  output.log      # Combined stdout and stderr
```

Names are encoded to stay distinct on case-insensitive filesystems. The directory
is the sole source of the name; `meta.json` does not duplicate it. Records and
logs remain until removal or explicit name reuse; `prune --dry-run` previews
cleanup of exited runs. `state.lock` stays in place to coordinate concurrent
commands; its presence does not mean a run is active or the lock is held. If
`state.lock` is absent (for example in a read-only state directory), read-only
commands (`list`, `info`, `log`, `prune --dry-run`) fall back to unlocked reads
without creating it. If a `bgx` process is interrupted or killed mid-launch, a
hidden `.tmp-*` directory may remain under `instances/`; `bgx` ignores it and
`prune` removes it automatically.

**Upgrading to Schema 5 (incompatible with earlier formats).** Schema 5 replaces
the per-task `locks/` directory with a single `state.lock` and simplifies
`meta.json`. Before installing the new binary:

1. Stop running tasks with the old version (`bgx stop --all`) and verify their processes exited.
2. Copy any logs you want to keep from the state directory.
3. Delete the old state directory (or set a fresh `BGX_STATE_HOME`).
4. Install the new binary and start your tasks again.

If you upgrade in place without clearing old records, `bgx` refuses to mutate
them and reports an unsupported schema version instead of reinterpreting them.

## Development

C17, built with Zig; Linux binaries statically link musl. Tests require Python 3;
ASan/UBSan checks also require Clang. Completion tests use bash and zsh; an absent
shell is skipped locally, and CI checks both.

```sh
make            # Release binary: build/bgx
make debug      # Debug binary: build/debug/bgx
make test       # Integration tests
make sanitize   # ASan/UBSan checks
make check      # Release and ASan/UBSan test suites
make linux-test # Run Linux test suite via Apple container on macOS (native on Linux)
make linux-check # Run full Linux check suite via Apple container on macOS (native on Linux)
make clean      # Remove build/ and dist/, not task data
make TARGET_OS=linux TARGET_ARCH=arm64 BUILD=build/linux-arm64
make release TAG=vX.Y.Z
```

Use `make MODE=debug test` to test a debug build.
CI runs `make check`, builds both architectures, and verifies the packages on every
push and pull request. It checks that the native packaged binary matches the one
tested. CI explicitly injects the release version for tags and `dev` for other
builds, so local Git version detection does not affect release packages.
After a successful tag build, CI calls the Release workflow to publish those exact
packages. Release does not rebuild or run tests. `make release TAG=dev` can be used
to check packaging locally without preparing release notes.
