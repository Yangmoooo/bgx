# Changelog

Notable changes, following [Keep a Changelog](https://keepachangelog.com/en/1.1.0/)
and [Semantic Versioning](https://semver.org/spec/v2.0.0.html).

## [Unreleased]

## [0.7.2] - 2027-01-03

### Fixed

- Read-only commands (`list`, `info`, `log --path`, `prune --dry-run`) exit
  cleanly without `Broken pipe` errors when piped to a command that closes
  early.
- Concurrent first-time `start` calls on macOS no longer fail sporadically with
  `open state lock: No such file or directory`.
- `start -C/--cwd` and `restart` now update `PWD` to match the task's working
  directory instead of inheriting a stale caller `PWD`.
- Relative `XDG_STATE_HOME` values are now ignored per the XDG Base Directory
  specification, falling back to `$HOME/.local/state/bgx`.

## [0.7.1] - 2026-12-29

### Added

- `log -n N` as a short alias for `log --tail N`.

### Changed

- `list` truncates long `COMMAND` values with `...` to fit the terminal width
  when writing to a TTY (piped output, `info`, and `--json` remain untruncated).
- `info` highlights `Status` with ANSI colors when writing to a terminal
  (disabled for pipes, `TERM=dumb`, or `NO_COLOR`).
- Shortened general `bgx --help` command summaries to keep lines compact; run
  `bgx help COMMAND` for full option syntax.

## [0.7.0] - 2026-12-27

### Added

- `start -r` / `--replace` stops an active task with the same name before
  starting the new command.
- `start -C` / `--cwd DIR` runs the command in `DIR` instead of the current
  directory.
- `list --json`, `list -q` / `--quiet`, and `info --json` provide
  machine-readable and name-only output for scripts and automation.
- `log -p` / `--path NAME` prints the absolute path to a task's log file.

### Changed

- Shell completion suggests options only when the current word starts with `-`,
  and filters task names by status (`stop` completes running tasks; `remove`
  without `--force` completes exited tasks).
- `info` displays the task's `Log size`.
- `list` highlights task statuses with ANSI colors when writing to a terminal
  (disabled for pipes, `TERM=dumb`, or `NO_COLOR`).

## [0.6.0] - 2026-12-26

### Added

- `log NAME --clear` empties a task's log without stopping the task.
- `list --running` shows only tasks confirmed to be running.

### Changed

- `restart` accepts multiple task names and prints each successful restart.
- `list` shows both PID and PGID. PID becomes `-` when the group leader exits.
- **Existing state must be cleared before upgrading.** Schema 5 is incompatible
  with earlier formats. Stop runs with the old version, save any logs you need,
  and delete the old state directory (or switch to a fresh `BGX_STATE_HOME`);
  there is no automatic migration.

### Fixed

- macOS clock adjustments and sleep/wake no longer mark running tasks as exited.
- Concurrent `start`, `restart`, `stop`, `prune`, `rename`, and `list` commands
  no longer fail with spurious metadata or lock errors.
- Commands that exit or crash immediately after starting are recorded cleanly as
  exited instead of `unknown`.
- `log` exits cleanly when piped to a command that closes early (for example
  `head`).
- `log --clear` refuses to truncate logs for `stale` or `unknown` tasks.
- Failed starts no longer leave incomplete task directories behind, and `prune`
  cleans up leftover temporary directories from interrupted launches.
- Invalid task directory names no longer hide valid tasks from `list` or shell
  completion, and are named when they abort `stop --all` or `prune`.
- Missing task names no longer create state or lock files during `stop`,
  `remove`, or `rename`.
- Verify process-group session identity before stopping and handle reused PIDs
  more reliably.
- Include the project `LICENSE` file in release archives.

## [0.5.1] - 2026-11-13

### Changed

- `list` and `info` show uptime of a day or longer as `3d 04:05:06`.
- Local builds accept newer stable Zig releases than the minimum in `.zig-version`.

### Fixed

- New output appends correctly after a running task's log is cleared.

## [0.5.0] - 2026-11-02

### Added

- Local builds automatically include the Git version and a dirty-worktree marker.
- `restart NAME` reruns the recorded command in its recorded directory with the
  current environment, keeping its name and replacing its log. No failure rollback.
- `stop --all` stops recorded runs while keeping their records and logs.

### Fixed

- Avoid reporting exited process groups as unknown during macOS exit races.
- Clarify `stop` usage in help and avoid repeated run names in error messages.

## [0.4.0] - 2026-10-30

### Added

- Bash and zsh completion for commands, options, and run names.
- `rename OLD NEW` changes a run's name while keeping its process and log.
- `stop` and `remove` accept multiple names and continue after individual errors.

### Changed

- **Existing state must be cleared before upgrading.** Stop runs with the old
  version and save any logs you need; there is no automatic migration.

### Removed

- The `ps` and `logs` aliases; use `list`/`ls` and `log`.

### Fixed

- Align command descriptions and group related commands in help output.

## [0.3.0] - 2026-10-29

### Added

- Omit the name in `start -- PROGRAM` to generate a unique name for each run.

### Changed

- `start` prints the run's name and allows explicit reuse of exited names.
  Reuse discards the old record and log, including when the new launch fails.
- Startup failures retain their own diagnostics and log for inspection.
- **Existing state must be cleared before upgrading.** Stop runs with the old
  version and save any logs you need; there is no automatic migration.
- Argument errors explain the problem and show the relevant command's usage.
- Command help accepts `-h`/`--help` anywhere before `--`; program arguments after it remain unchanged.

### Removed

- `restart` and `replace`. Supply the command with `start` for each new run.

## [0.2.0] - 2026-10-11

### Added

- `restart NAME` reruns the recorded command in its recorded directory.
- `replace NAME -- PROGRAM [ARGS...]` adopts a new command and directory on
  successful launch. Both commands stop any running execution first.
- `prune [--dry-run]` removes exited tasks or previews the selection.
- `info NAME` shows task details, status diagnostics, and log paths.
- `log -f`/`--follow` streams the opened log across task exit and name replacement;
  `--tail N` selects initial output.

### Changed

- `start` rejects all existing names; use `restart` or `replace` instead.
- Tasks retain their last confirmed execution and at most one latest launch
  attempt. Failed restart/replace preserves the old definition and log; uncertain
  outcomes block further launches and ordinary removal. `info` shows attempt details.
- **Storage schema 2 is incompatible with earlier formats.** Stop tasks with the
  old version, verify exit, delete the selected state directory, and recreate them.
  No automatic migration is provided.
- `stop` preserves process identity and records confirmed completion separately.

### Fixed

- `list` reports invalid records by name and continues listing, returning nonzero.
- `log` reads without creating state, changing permissions, or acquiring name locks;
  concurrent name reuse cannot redirect a read to another execution's log.

## [0.1.0] - 2026-10-10

### Added

- Start, list, and stop named background tasks on macOS and Linux, even after closing the terminal.
- View task logs, remove task records, and reuse names after tasks exit.
