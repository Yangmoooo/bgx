#include "bgx.h"

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#ifndef BGX_VERSION
#define BGX_VERSION "dev"
#endif

typedef enum {
    CMD_START, CMD_RESTART, CMD_STOP, CMD_RENAME, CMD_LIST, CMD_INFO, CMD_LOG,
    CMD_REMOVE, CMD_PRUNE, CMD_HELP, CMD_VERSION, CMD_COUNT
} Command;

static const struct {
    const char *name;
    const char *syntax;
    const char *description;
    const char *details;
    const char *aliases[3];
} commands[] = {
    [CMD_START] = {"start", "start [NAME] -- PROGRAM [ARGS...]", "Start a background command and print its name.",
     "Omit NAME to generate a program name plus a four-character random suffix.\n"
     "An explicit name can be reused only after its previous run has exited; reuse discards\n"
     "the previous record and log, even if the new command fails to start.\n"
     "The command inherits the current directory and environment.\n"
     "Output is logged; terminal input is disabled.\n", {"s"}},
    [CMD_RESTART] = {"restart", "restart NAME [NAME...]", "Restart recorded commands under the same names.",
     "Keep the name, command, and working directory; inherit the current environment.\n"
     "Check the directory before stopping. A stop failure prevents a new launch.\n"
     "Replace the old log when starting the new run; a launch failure does not restore it.\n"
     "Print each successful name. Stale, unknown, and invalid records are refused.\n"
     "Process names in order, continuing after errors; any failure makes the command exit nonzero.\n", {NULL}},
    [CMD_STOP] = {"stop", "stop {NAME [NAME...] | --all}", "Stop background commands and their process groups.",
     "Send TERM, wait up to 5 seconds, then KILL if needed. Keep records and logs.\n"
     "--all selects recorded runs and skips replacements. Use it without names.\n"
     "Already-exited runs are harmless; stale, unknown, or unreadable records report errors.\n"
     "Process names in order, continuing after errors; any failure makes the command exit nonzero.\n", {NULL}},
    [CMD_RENAME] = {"rename", "rename OLD NEW", "Rename a run, keeping its process and log.",
     "The new name must be unused. The old name stops working after a successful rename.\n"
     "Running and exited runs can be renamed; stale, unknown, and invalid records are refused.\n", {NULL}},
    [CMD_LIST] = {"list", "list [--running]", "List background commands and their status.",
     "Show name, status, leader PID, process group ID (PGID), uptime, and command.\n"
     "A running group with an exited leader shows '-' for PID.\n"
     "--running shows only tasks confirmed to be running.\n", {"ls"}},
    [CMD_INFO] = {"info", "info NAME", "Show a task's record and current status.",
     "Show recorded process IDs, leader status, start time, uptime, directory, command, and log path.\n"
     "Recorded IDs are historical metadata, not proof that a process is still running.\n"
     "Startup failures include their diagnostics; pending launches have unknown status.\n", {NULL}},
    [CMD_REMOVE] = {"remove", "remove NAME [NAME...] [--force]", "Remove run records and logs.",
     "Runs must have exited. --force applies to every name and deletes data without stopping processes.\n"
     "Process names in order, continuing after errors; any failure makes the command exit nonzero.\n", {"rm"}},
    [CMD_PRUNE] = {"prune", "prune [--dry-run]", "Remove records and logs for tasks that have exited.",
     "Only tasks assessed as exited qualify; running or replaced tasks are skipped and no\n"
     "processes are signalled. Stale or unknown identity, unreadable records, and failed\n"
     "deletions are reported by name and make the command exit nonzero after other\n"
     "eligible tasks are removed.\n"
     "--dry-run lists what would be removed without changing files or waiting on locks.\n", {NULL}},
    [CMD_LOG] = {"log", "log NAME [--clear | [--tail N] [-f|--follow]]", "Print, follow, or clear a command's log.",
     "Print the full log by default, or the last N lines with --tail N.\n"
     "N must be a nonnegative integer; 0 prints nothing.\n"
     "-f/--follow keeps printing appended output until interrupted or the output closes.\n"
     "A follow session stays with the log opened for this execution, even after the name is reused.\n"
     "--clear empties the log of a running or exited task. Use it without --tail or --follow.\n", {NULL}},
    [CMD_HELP] = {"help", "help [COMMAND]", "Show general or command-specific help.", "", {"-h", "--help"}},
    [CMD_VERSION] = {"version", "version", "Show the bgx version.", "", {"-V", "--version"}},
};

static void print_aliases(FILE *out, size_t index) {
    if (!commands[index].aliases[0]) return;
    fputs(" (aliases: ", out);
    for (size_t j = 0; commands[index].aliases[j]; ++j)
        fprintf(out, "%s%s", j ? ", " : "", commands[index].aliases[j]);
    fputc(')', out);
}

static void usage(FILE *out) {
    size_t width = 0;
    for (size_t i = 0; i < sizeof(commands) / sizeof(commands[0]); ++i) {
        size_t length = strlen(commands[i].syntax);
        if (length > width) width = length;
    }
    fputs("bgx - Run and manage background commands\n\n"
          "Usage:\n", out);
    for (size_t i = 0; i < sizeof(commands) / sizeof(commands[0]); ++i) {
        if (i == CMD_LIST || i == CMD_REMOVE || i == CMD_HELP) fputc('\n', out);
        fprintf(out, "  bgx %-*s  %s", (int)width, commands[i].syntax, commands[i].description);
        print_aliases(out, i);
        fputc('\n', out);
    }
}

static Command resolve_command(const char *cmd) {
    for (size_t i = 0; i < sizeof(commands) / sizeof(commands[0]); ++i) {
        if (!strcmp(cmd, commands[i].name)) return (Command)i;
        for (size_t j = 0; commands[i].aliases[j]; ++j)
            if (!strcmp(cmd, commands[i].aliases[j])) return (Command)i;
    }
    return CMD_COUNT;
}

static void command_help(FILE *out, const char *cmd) {
    for (size_t i = 0; i < sizeof(commands) / sizeof(commands[0]); ++i) {
        if (strcmp(cmd, commands[i].name)) continue;
        fprintf(out, "%s\n\nUsage:\n  bgx %s", commands[i].description, commands[i].syntax);
        print_aliases(out, i);
        fputc('\n', out);
        if (*commands[i].details) fprintf(out, "\n%s", commands[i].details);
        return;
    }
}

static bool is_help(const char *arg) { return !strcmp(arg, "--help") || !strcmp(arg, "-h"); }

/* Operation errors carry a reason; the reporting boundary adds task context. */
static void report_error(const char *name, const Error *err) {
    fputs("bgx: ", stderr);
    if (name) {
        print_arg(stderr, name);
        fputs(": ", stderr);
    }
    fprintf(stderr, "%s\n", err->text[0] ? err->text : "operation failed");
}

typedef struct {
    Command command;
    bool help, force, follow, clear_log, dry_run, has_tail, all, running_only;
    Command help_command;
    const char *name;
    const char *new_name;
    int names_argc;
    char **names_argv; /* Validated operands, possibly interspersed with --force. */
    uintmax_t tail_lines;
    int program_argc;
    char **program_argv;
} Arguments;

/* Parse only: borrow argv strings and never open state or execute a command.
   CMD_COUNT denotes general help (or an unrecognized command on error). */
static int parse_arguments(int argc, char **argv, Arguments *out, Error *err) {
    *out = (Arguments){.command = CMD_HELP, .help_command = CMD_COUNT};
    if (argc == 1) { out->help = true; return 0; }
    Command command = out->command = resolve_command(argv[1]);
    if (command == CMD_COUNT) return fail(err, "unknown command: %s", argv[1]);
    if (command == CMD_HELP) {
        if (argc > 3) return fail(err, "unexpected argument: %s", argv[3]);
        if (argc == 3) {
            out->help_command = resolve_command(argv[2]);
            if (out->help_command == CMD_COUNT) return fail(err, "unknown command: %s", argv[2]);
        }
        out->help = true;
        return 0;
    }
    /* Help takes precedence over other bgx arguments, but never crosses --. */
    for (int i = 2; i < argc && strcmp(argv[i], "--"); ++i) {
        if (is_help(argv[i])) {
            out->help = true;
            out->help_command = command;
            return 0;
        }
    }
    if (command == CMD_START) {
        int separator = 2;
        if (argc > 2 && strcmp(argv[2], "--")) {
            if (argv[2][0] == '-') return fail(err, "unknown option: %s", argv[2]);
            out->name = argv[2];
            if (valid_name(out->name, err)) return -1;
            separator++;
        }
        if (argc <= separator || strcmp(argv[separator], "--"))
            return fail(err, "expected '--' before program");
        if (argc <= separator + 1 || !*argv[separator + 1]) return fail(err, "missing program after '--'");
        out->program_argc = argc - separator - 1;
        out->program_argv = argv + separator + 1;
        return 0;
    }
    if (command == CMD_RENAME) {
        if (argc < 3) return fail(err, "missing old name");
        if (argc < 4) return fail(err, "missing new name");
        if (argc > 4) return fail(err, "unexpected argument: %s", argv[4]);
        out->name = argv[2];
        out->new_name = argv[3];
        return valid_name(out->name, err) || valid_name(out->new_name, err) ? -1 : 0;
    }
    bool multiple = command == CMD_RESTART || command == CMD_STOP || command == CMD_REMOVE;
    if (multiple) { out->names_argc = argc - 2; out->names_argv = argv + 2; }
    bool needs_name = command == CMD_RESTART || command == CMD_STOP || command == CMD_INFO ||
                      command == CMD_REMOVE || command == CMD_LOG;
    for (int i = 2; i < argc; ++i) {
        const char *arg = argv[i];
        bool *flag = NULL;
        if (command == CMD_REMOVE && !strcmp(arg, "--force")) flag = &out->force;
        else if (command == CMD_STOP && !strcmp(arg, "--all")) flag = &out->all;
        else if (command == CMD_LIST && !strcmp(arg, "--running")) flag = &out->running_only;
        else if (command == CMD_PRUNE && !strcmp(arg, "--dry-run")) flag = &out->dry_run;
        else if (command == CMD_LOG && !strcmp(arg, "--clear")) flag = &out->clear_log;
        else if (command == CMD_LOG && (!strcmp(arg, "-f") || !strcmp(arg, "--follow"))) flag = &out->follow;
        if (flag) {
            if (*flag) return fail(err, "duplicate option: %s", arg);
            *flag = true;
        } else if (command == CMD_LOG && !strcmp(arg, "--tail")) {
            if (out->has_tail) return fail(err, "duplicate option: --tail");
            if (++i == argc) return fail(err, "--tail requires a value");
            const char *number = argv[i];
            if (!*number || strspn(number, "0123456789") != strlen(number))
                return fail(err, "--tail requires a nonnegative integer");
            errno = 0;
            out->tail_lines = strtoumax(number, NULL, 10);
            if (errno == ERANGE) return fail(err, "--tail count is too large");
            out->has_tail = true;
        } else if (arg[0] == '-') return fail(err, "unknown option: %s", arg);
        else if (!needs_name || (out->name && !multiple)) return fail(err, "unexpected argument: %s", arg);
        else {
            if (valid_name(arg, err)) return -1;
            if (command == CMD_RESTART) {
                for (int j = 2; j < i; ++j)
                    if (!strcmp(argv[j], arg)) return fail(err, "duplicate task name: %s", arg);
            }
            out->name = arg;
        }
    }
    if (out->clear_log && (out->has_tail || out->follow))
        return fail(err, "--clear cannot be combined with --tail or --follow");
    if (out->all) {
        if (out->name) return fail(err, "--all cannot be combined with task names");
        return 0;
    }
    if (needs_name) {
        if (!out->name) return fail(err, "missing task name");
        return valid_name(out->name, err);
    }
    return 0;
}

static Status task_status(const Record *record, bool *leader_alive, Error *err) {
    if (record->launch == PENDING) {
        fail(err, "launch outcome has not been confirmed");
        return UNKNOWN;
    }
    if (record->exited) return EXITED;
    return process_inspect(&record->identity, leader_alive, err);
}

static int unsafe_status(const char *name, Status state, Error *err) {
    return fail(err, "has %s identity; inspect it or use bgx remove %s --force to delete data without stopping processes",
                status_name(state), name);
}

typedef struct {
    Store *store;
    Record *record;
} ReleaseContext;

/* The sole pending record must identify the child durably before it may exec. */
static int persist_release(void *context, const Identity *identity, Error *err) {
    ReleaseContext *release = context;
    release->record->has_identity = true;
    release->record->identity = *identity;
    if (bgx_test_fault("save_release")) return fail(err, "injected release identity write failure");
    return store_save(release->store, release->record, NULL, err);
}

/* There is no previous definition to restore. A failed launch retains only its
   own diagnostics. Unconfirmed execution or cleanup remains pending/unknown. */
static void save_launch_error(Store *s, Record *record, bool cleared, Error *err) {
    record->launch = cleared ? FAILED : PENDING;
    record->exited = cleared;
    snprintf(record->error, sizeof(record->error), "%s", err->text);
    Error stored = {0};
    int rc = bgx_test_fault("save_diagnostics")
                 ? fail(&stored, "injected diagnostics write failure")
                 : store_save(s, record, NULL, &stored);
    if (rc) append_error(err, "; could not save diagnostics: %.120s", stored.text);
}

static int launch_task(Store *s, const char *name, char **argv, int argc,
                       const char *cwd, Error *err) {
    Record record = {.launch = PENDING, .started = time(NULL)};
    record.name = strdup(name);
    record.cwd = strdup(cwd);
    record.argv = calloc((size_t)argc + 1, sizeof(*record.argv));
    if (!record.name || !record.cwd || !record.argv) {
        record_free(&record);
        return fail(err, "out of memory");
    }
    if (record.started < 0) { record_free(&record); return fail(err, "cannot read current time"); }
    for (int i = 0; i < argc; ++i) {
        record.argv[record.argc] = strdup(argv[i]);
        if (!record.argv[record.argc]) { record_free(&record); return fail(err, "out of memory"); }
        record.argc++;
    }
    int rc = -1;
    int logfd = store_create_log(s, name, err);
    if (logfd < 0) goto done;
    if (store_save(s, &record, NULL, err)) {
        close(logfd);
        save_launch_error(s, &record, true, err);
        goto done;
    }
    bgx_test_point("launch_prepared");
    ReleaseContext release = {s, &record};
    Identity identity = {0};
    LaunchResult launch = process_start(record.argv, logfd, persist_release, &release, &identity, err);
    close(logfd);
    if (identity.pid > 0) {
        record.has_identity = true;
        record.identity = identity;
    }
    if (launch != LAUNCH_OK) {
        save_launch_error(s, &record, launch == LAUNCH_FAILED, err);
        goto done;
    }
    bgx_test_point("before_commit");
    record.launch = STARTED;
    bool published = false;
    rc = bgx_test_fault("save_identity")
             ? fail(err, "injected metadata write failure")
             : store_save(s, &record, &published, err);
    if (rc && published) {
        /* Exec and publication are confirmed. Do not roll back a record readers
           may already have seen or kill its process on a directory sync error. */
        append_error(err, "; command started and is recorded; inspect it with bgx info %s", name);
    } else if (rc) {
        Error cleanup = {0};
        bool cleared = process_abort_launch(&identity, &cleanup) == 0;
        if (!cleared) append_error(err, "; cleanup failed: %.140s", cleanup.text);
        save_launch_error(s, &record, cleared, err);
    }
done:
    record_free(&record);
    return rc;
}

static int start_locked(Store *s, const char *name, Record *record, int argc, char **argv, Error *err) {
    if (record->name) {
        Status state = task_status(record, NULL, err);
        if (state == RUNNING) return fail(err, "is running; stop it before reusing its name");
        if (state != EXITED) return unsafe_status(name, state, err);
    }
    char *cwd = getcwd(NULL, 0);
    if (!cwd) return syserr(err, "get working directory");
    /* Validate arguments and the old run before retiring its directory. Readers
       with a pinned directory/log cannot accidentally bind to the new run. */
    int rc = record->name ? store_remove(s, name, err) : 0;
    if (!rc) rc = launch_task(s, name, argv, argc, cwd, err);
    free(cwd);
    return rc;
}

static int stop_locked(Store *s, const char *name, Record *record, Error *err) {
    Status state = task_status(record, NULL, err);
    if (state == RUNNING) {
        if (process_stop(&record->identity, err)) return -1;
    } else if (state != EXITED) return unsafe_status(name, state, err);
    if (record->exited) return 0;
    record->exited = true;
    return store_save(s, record, NULL, err);
}

static int remove_locked(Store *s, const char *name, Record *record, Error *err) {
    Status state = task_status(record, NULL, err);
    if (state == RUNNING) return fail(err, "is running; stop it before removing");
    if (state != EXITED) return unsafe_status(name, state, err);
    return store_remove(s, name, err);
}

static int restart_locked(Store *s, const char *name, Record *record, Error *err) {
    /* Enter each run's absolute directory before stopping it. The batch's
       store was opened relative to the invocation directory before any chdir. */
    if (chdir(record->cwd)) return syserr(err, "enter recorded working directory");
    if (stop_locked(s, name, record, err)) return -1;
    bgx_test_point("restart_stopped");
    return start_locked(s, name, record, (int)record->argc, record->argv, err);
}

static int seek_tail(int fd, off_t end, uintmax_t lines, off_t *start, Error *err) {
    *start = end;
    if (!lines) return 0;
    char buffer[32768];
    off_t position = end;
    while (position > 0) {
        size_t length = position < (off_t)sizeof(buffer) ? (size_t)position : sizeof(buffer);
        position -= (off_t)length;
        size_t used = 0;
        while (used < length) {
            ssize_t n = pread(fd, buffer + used, length - used, position + (off_t)used);
            if (n < 0 && errno == EINTR) continue;
            if (n < 0) return syserr(err, "read log");
            if (!n) return fail(err, "log was truncated while reading");
            used += (size_t)n;
        }
        for (size_t i = length; i > 0; --i) {
            off_t offset = position + (off_t)i - 1;
            /* A final newline terminates the last line; it does not add an empty line. */
            if (buffer[i - 1] == '\n' && offset != end - 1 && --lines == 0) {
                *start = offset + 1;
                return 0;
            }
        }
    }
    *start = 0;
    return 0;
}

static int print_log(int fd, const uintmax_t *tail, Error *err) {
    struct stat st;
    if (fstat(fd, &st)) return syserr(err, "inspect log");
    off_t start = 0;
    if (tail && seek_tail(fd, st.st_size, *tail, &start, err)) return -1;
    if (lseek(fd, start, SEEK_SET) < 0) return syserr(err, "seek log");
    off_t remaining = st.st_size - start;
    char buffer[32768];
    while (remaining > 0) {
        size_t length = remaining < (off_t)sizeof(buffer) ? (size_t)remaining : sizeof(buffer);
        ssize_t n = read(fd, buffer, length);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) return syserr(err, "read log");
        if (!n) break;
        if (write_all(STDOUT_FILENO, buffer, (size_t)n, err)) return -1;
        remaining -= n;
    }
    return 0;
}

static int follow_log(int fd, const uintmax_t *tail, Error *err) {
    struct stat st;
    if (fstat(fd, &st)) return syserr(err, "inspect log");
    off_t start = 0;
    if (tail && seek_tail(fd, st.st_size, *tail, &start, err)) return -1;
    if (lseek(fd, start, SEEK_SET) < 0) return syserr(err, "seek log");
    char buffer[32768];
    for (;;) {
        ssize_t n = read(fd, buffer, sizeof(buffer));
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) return syserr(err, "read log");
        if (n > 0) {
            /* A closed downstream pipe completes the view without a diagnostic. */
            if (write_all(STDOUT_FILENO, buffer, (size_t)n, err)) return errno == EPIPE ? 0 : -1;
            continue;
        }
        struct timespec delay = {.tv_nsec = 200000000};
        while (nanosleep(&delay, &delay) && errno == EINTR) {}
        struct stat now;
        if (fstat(fd, &now)) return syserr(err, "inspect log");
        off_t offset = lseek(fd, 0, SEEK_CUR);
        if (offset < 0) return syserr(err, "seek log");
        /* Observed shrinkage means this same file was truncated; restart it. */
        if (offset > now.st_size && lseek(fd, 0, SEEK_SET) < 0) return syserr(err, "seek log");
    }
}

static int clear_log(Store *s, const char *name, Error *err) {
    int lock;
    int locked = store_lock_existing(s, name, &lock, err);
    if (locked < 0) return -1;
    if (locked == 1) return fail(err, "instance not found");
    Record record;
    int fd = store_log(s, name, true, &record, err);
    int rc = -1;
    if (fd >= 0) {
        Status state = task_status(&record, NULL, err);
        if (state != RUNNING && state != EXITED)
            fail(err, "cannot clear log for %s task; inspect it with bgx info %s", status_name(state), name);
        else
            rc = ftruncate(fd, 0) ? syserr(err, "clear log") : 0;
        close(fd);
    }
    record_free(&record);
    close(lock);
    return rc;
}

static int log_instance(const Arguments *args, Error *err) {
    Store s;
    int opened = store_open(&s, false, err);
    if (opened < 0) return -1;
    if (opened == 1) return fail(err, "instance not found");
    if (args->clear_log) {
        int rc = clear_log(&s, args->name, err);
        store_close(&s);
        return rc;
    }
    Record record;
    int fd = store_log(&s, args->name, false, &record, err);
    record_free(&record);
    store_close(&s);
    if (fd < 0) return -1;
    const uintmax_t *tail = args->has_tail ? &args->tail_lines : NULL;
    int rc = args->follow ? follow_log(fd, tail, err) : print_log(fd, tail, err);
    close(fd);
    return rc;
}

static void info_value(const char *label, const char *value) {
    printf("%-14s ", label);
    if (value) print_arg(stdout, value);
    else fputc('-', stdout);
    fputc('\n', stdout);
}

static void info_argv(const char *label, const char *const *argv, size_t argc) {
    printf("%-14s ", label);
    for (size_t i = 0; i < argc; ++i) {
        if (i) fputc(' ', stdout);
        print_arg(stdout, argv[i]);
    }
    fputc('\n', stdout);
}

static void format_uptime(time_t started, char out[32]) {
    time_t now = time(NULL);
    long long seconds = now > started ? (long long)(now - started) : 0;
    long long days = seconds / 86400;
    long long hours = (seconds % 86400) / 3600;
    long long minutes = (seconds % 3600) / 60;
    if (days)
        snprintf(out, 32, "%lldd %02lld:%02lld:%02lld", days, hours, minutes, seconds % 60);
    else
        snprintf(out, 32, "%02lld:%02lld:%02lld", hours, minutes, seconds % 60);
}

static int print_info(const Record *record, const char *log_path, Error *err) {
    Error observation = {0};
    bool leader_alive = false;
    Status state = task_status(record, &leader_alive, &observation);
    char pid[32] = "-", pgid[32] = "-", uptime[32] = "-", started[64];
    struct tm local;
    if (!localtime_r(&record->started, &local) ||
        !strftime(started, sizeof(started), "%Y-%m-%d %H:%M:%S %z", &local))
        return fail(err, "cannot format local start time");
    if (record->has_identity) {
        snprintf(pid, sizeof(pid), "%ld", (long)record->identity.pid);
        snprintf(pgid, sizeof(pgid), "%ld", (long)record->identity.pgid);
    }
    if (state == RUNNING) format_uptime(record->started, uptime);
    printf("%-14s %s\n", "Name:", record->name);
    printf("%-14s %s\n", "Status:", status_name(state));
    printf("%-14s %s\n", "Launch:", launch_state_name(record->launch));
    if ((state == STALE || state == UNKNOWN) && observation.text[0])
        printf("%-14s %s\n", "Reason:", observation.text);
    printf("%-14s %s\n", "Recorded PID:", pid);
    printf("%-14s %s\n", "Recorded PGID:", pgid);
    if (state == RUNNING) printf("%-14s %s\n", "Leader:", leader_alive ? "running" : "exited");
    printf("%-14s %s\n", "Started:", started);
    printf("%-14s %s\n", "Uptime:", uptime);
    info_value("Directory:", record->cwd);
    info_argv("Command:", (const char *const *)record->argv, record->argc);
    info_value("Log:", log_path);
    if (*record->error) info_value("Error:", record->error);
    return fflush(stdout) ? syserr(err, "write output") : 0;
}

static int info_instance(const char *name, Error *err) {
    Store s;
    int opened = store_open(&s, false, err);
    if (opened < 0) return -1;
    if (opened == 1) return fail(err, "instance not found");
    Record record;
    int loaded = store_load(&s, name, &record, err);
    char *path = loaded == 0 ? store_log_path(&s, name, err) : NULL;
    int rc = -1;
    if (loaded == 1) fail(err, "instance not found");
    else if (!loaded && path) rc = print_info(&record, path, err);
    record_free(&record);
    free(path);
    store_close(&s);
    return rc;
}

static int mutate_name(Store *s, const Arguments *args, const char *name, Error *err) {
    Command command = args->command;
    int rc = -1, lock = -1;
    bool automatic = command == CMD_START && !name;
    char generated[30];
    for (unsigned tries = 0; tries < 100; ++tries) {
        if (automatic) {
            if (generate_name(args->program_argv[0], generated, err)) goto done;
            if (tries == 0 && bgx_test_fault("name_collision"))
                memcpy(generated + strlen(generated) - 4, "0000", 4);
            name = generated;
        }
        bgx_test_point("before_name_lock");
        if (command != CMD_START) {
            int locked = store_lock_existing(s, name, &lock, err);
            if (locked < 0) goto done;
            if (locked == 1) {
                rc = args->force ? 0 : fail(err, "instance not found");
                goto done;
            }
            break;
        }
        lock = store_lock(s, name, err);
        if (lock < 0) goto done;
        if (!automatic) break;
        int occupied = store_exists(s, name, err);
        if (occupied < 0) goto done;
        if (!occupied) break;
        close(lock);
        lock = -1;
    }
    if (lock < 0) { fail(err, "could not allocate an unused name"); goto done; }
    if (command == CMD_REMOVE && args->force) {
        rc = store_remove(s, name, err);
    } else {
        Record record;
        int loaded = store_load(s, name, &record, err);
        if (loaded < 0) rc = -1;
        else if (command == CMD_START)
            rc = start_locked(s, name, &record, args->program_argc, args->program_argv, err);
        else if (loaded == 1) fail(err, "instance not found");
        else if (command == CMD_RESTART) rc = restart_locked(s, name, &record, err);
        else if (command == CMD_STOP) rc = stop_locked(s, name, &record, err);
        else if (command == CMD_REMOVE) rc = remove_locked(s, name, &record, err);
        record_free(&record);
    }
    if (!rc && (command == CMD_START || command == CMD_RESTART)) {
        printf("%s\n", name);
        if (fflush(stdout)) {
            syserr(err, "write name");
            append_error(err, "; command started and is recorded");
            rc = -1;
        }
    }
done:
    if (rc) report_error(name, err);
    if (lock >= 0) close(lock);
    return rc;
}

static int mutate_instances(const Arguments *args) {
    if (args->force)
        fputs("bgx: --force deletes records and logs only; no processes will be stopped; old processes may still be running.\n", stderr);
    Store s;
    Error open_error = {0};
    int opened = store_open(&s, args->command == CMD_START, &open_error);
    if (opened == 1 && args->force) return 0;
    if (opened == 1) fail(&open_error, "instance not found");

    bool failed = false;
    int count = args->command == CMD_START ? 1 : args->names_argc;
    for (int i = 0; i < count; ++i) {
        const char *name = args->command == CMD_START ? args->name : args->names_argv[i];
        if (args->force && !strcmp(name, "--force")) continue;
        Error detail = {0};
        if (opened) {
            report_error(name, &open_error);
            failed = true;
        } else if (mutate_name(&s, args, name, &detail)) {
            failed = true;
        }
        if (args->command == CMD_RESTART && process_launch_interrupted()) {
            failed = true;
            break;
        }
    }
    store_close(&s);
    return failed ? 1 : 0;
}

static int rename_instance(const char *name, const char *new_name, Error *err) {
    Store s;
    int opened = store_open(&s, false, err);
    if (opened < 0) return -1;
    if (opened == 1) return fail(err, "instance not found");
    int first = -1, second = -1, rc = -1;
    Record record = {0};
    if (store_open_locks(&s, err)) goto done;
    /* Every rename takes the pair in the same order, including opposite moves. */
    bool ordered = strcmp(name, new_name) < 0;
    first = store_lock(&s, ordered ? name : new_name, err);
    if (first < 0) goto done;
    if (strcmp(name, new_name)) {
        second = store_lock(&s, ordered ? new_name : name, err);
        if (second < 0) goto done;
    }
    int loaded = store_load(&s, name, &record, err);
    if (loaded < 0) goto done;
    if (loaded == 1) { fail(err, "instance not found"); goto done; }
    Status state = task_status(&record, NULL, err);
    if (state != RUNNING && state != EXITED) { unsafe_status(name, state, err); goto done; }
    rc = !strcmp(name, new_name) ? 0 : store_rename(&s, name, new_name, err);
done:
    record_free(&record);
    if (second >= 0) close(second);
    if (first >= 0) close(first);
    store_close(&s);
    return rc;
}

/* Record only the identity of a selected run, never its full argv or log.
   The file also distinguishes failed launches that never acquired a PID. */
typedef struct {
    const char *name;
    Identity identity;
    dev_t device;
    ino_t inode;
} RunTarget;

static bool matches_target(const RunTarget *target, const Record *record) {
    const Identity *a = &target->identity, *b = &record->identity;
    return target->device == record->meta_device && target->inode == record->meta_inode &&
           a->pid == b->pid && a->pgid == b->pgid &&
           !strcmp(a->birth, b->birth) && !strcmp(a->boot, b->boot);
}

/* 1: eligible, 0: skip, -1: report an error for this name. */
static int can_prune(const Record *record, Error *err) {
    Status state = task_status(record, NULL, err);
    if (state == EXITED) return 1;
    if (state == RUNNING) return 0;
    if (!err->text[0]) fail(err, "%s", status_name(state));
    return -1;
}

/* Return 1 for a removal, 0 for a successful stop or skip, -1 on error. */
static int apply_target(Store *s, Command command, const RunTarget *target, Error *err) {
    const char *name = target->name;
    int lock = store_lock(s, name, err);
    if (lock < 0) return -1;
    Record record;
    int loaded = store_load(s, name, &record, err);
    int rc = loaded < 0 ? -1 : 0;
    if (!loaded && matches_target(target, &record)) {
        if (command == CMD_STOP) {
            rc = stop_locked(s, name, &record, err);
        } else {
            rc = can_prune(&record, err);
            if (rc == 1 && store_remove(s, name, err)) rc = -1;
        }
    }
    record_free(&record);
    close(lock);
    return rc;
}

static int mutate_all(Command command, bool dry_run, Error *err) {
    Store s;
    int opened = store_open(&s, false, err);
    if (opened < 0) return -1;
    char **names = NULL;
    size_t count = 0, selected = 0, removed = 0;
    bool failed = false;
    int rc = opened == 1 ? 0 : store_names(&s, &names, &count, NULL, err);
    RunTarget *targets = NULL;
    if (rc || !count) goto done;
    targets = calloc(count, sizeof(*targets));
    if (!targets) {
        rc = fail(err, "out of memory");
        goto done;
    }

    /* Finish selection before waiting on any name lock. A later start or
       restart under the same name must never become part of this batch. */
    for (size_t i = 0; i < count; ++i) {
        Record record;
        Error detail = {0};
        int loaded = store_load(&s, names[i], &record, &detail);
        if (loaded == 1) continue;
        int eligible = -1;
        if (!loaded) {
            if (command == CMD_PRUNE) eligible = can_prune(&record, &detail);
            else if (record.launch == PENDING) unsafe_status(names[i], UNKNOWN, &detail);
            else eligible = !record.exited;
        }
        if (eligible < 0) {
            report_error(names[i], &detail);
            failed = true;
        } else if (eligible) {
            targets[selected++] = (RunTarget){names[i], record.identity,
                                              record.meta_device, record.meta_inode};
        }
        record_free(&record);
    }
    if (selected && !dry_run) {
        rc = store_open_locks(&s, err);
        if (rc) goto done;
        bgx_test_point(command == CMD_STOP ? "stop_all_enumerated" : "prune_candidate");
    }
    for (size_t i = 0; i < selected; ++i) {
        const char *name = targets[i].name;
        Error detail = {0};
        int result = dry_run ? 1 : apply_target(&s, command, &targets[i], &detail);
        if (result < 0) {
            report_error(name, &detail);
            failed = true;
        } else if (result == 1) {
            printf(dry_run ? "Would remove %s\n" : "Removed %s\n", name);
            removed++;
        }
    }
done:
    free(targets);
    for (size_t i = 0; i < count; ++i) free(names[i]);
    free(names);
    store_close(&s);
    if (rc) return -1;
    if (command == CMD_STOP) return failed ? fail(err, "some runs could not be stopped") : 0;
    printf(dry_run ? "Would remove %zu task(s).\n" : "Removed %zu task(s).\n", removed);
    if (fflush(stdout)) return syserr(err, "write output");
    return failed ? fail(err, "some tasks could not be pruned") : 0;
}

static int list_instances(bool running_only, Error *err) {
    Store s;
    int opened = store_open(&s, false, err);
    if (opened < 0) return -1;
    printf("%-24s %-9s %-8s %-8s %-14s %s\n", "NAME", "STATUS", "PID", "PGID", "UPTIME", "COMMAND");
    if (opened == 1) return fflush(stdout) ? syserr(err, "write output") : 0;
    char **names = NULL;
    size_t count = 0;
    int rc = store_names(&s, &names, &count, report_error, err);
    bool incomplete = rc == 1;
    if (incomplete) rc = 0;
    for (size_t i = 0; !rc && i < count; ++i) {
        Record task;
        Error load_error = {0};
        int loaded = store_load(&s, names[i], &task, &load_error);
        if (loaded == 1) continue; /* Concurrent preparation/removal. */
        if (loaded < 0) {
            if (!running_only)
                printf("%-24s %-9s %-8s %-8s %-14s %s\n", names[i], status_name(UNKNOWN), "-", "-", "-", "-");
            report_error(names[i], &load_error);
            incomplete = true;
            continue;
        }
        Error inspect_error = {0};
        bool leader_alive = false;
        Status state = task_status(&task, &leader_alive, &inspect_error);
        if (running_only && state != RUNNING) {
            record_free(&task);
            continue;
        }
        char pid[32] = "-", pgid[32] = "-", uptime[32] = "-";
        if (state == RUNNING) {
            if (leader_alive) snprintf(pid, sizeof(pid), "%ld", (long)task.identity.pid);
            snprintf(pgid, sizeof(pgid), "%ld", (long)task.identity.pgid);
            format_uptime(task.started, uptime);
        }
        printf("%-24s %-9s %-8s %-8s %-14s ", names[i], status_name(state), pid, pgid, uptime);
        for (size_t j = 0; j < task.argc; ++j) {
            if (j) fputc(' ', stdout);
            print_arg(stdout, task.argv[j]);
        }
        fputc('\n', stdout);
        record_free(&task);
    }
    for (size_t i = 0; i < count; ++i) free(names[i]);
    free(names);
    store_close(&s);
    if (fflush(stdout) && !rc) rc = syserr(err, "write output");
    if (!rc && incomplete) rc = fail(err, "some instance records could not be read");
    return rc;
}

int main(int argc, char **argv) {
    /* Keep handshake descriptors above stderr even when invoked with closed stdio. */
    for (int fd = 0; fd < 3; ++fd) {
        if (fcntl(fd, F_GETFD) >= 0 || errno != EBADF) continue;
        int input = open("/dev/null", O_RDWR);
        if (input < 0) return 1;
        if (input != fd) { if (dup2(input, fd) < 0) { close(input); return 1; } close(input); }
    }
    signal(SIGPIPE, SIG_IGN);
    signal(SIGCHLD, SIG_DFL);
    Error err = {0};
    Arguments args;
    if (parse_arguments(argc, argv, &args, &err)) {
        fprintf(stderr, "bgx: %s\n\n", err.text);
        if (args.command == CMD_COUNT) usage(stderr);
        else fprintf(stderr, "Usage:\n  bgx %s\n", commands[args.command].syntax);
        return 2;
    }
    if (args.help) {
        if (args.help_command == CMD_COUNT) usage(stdout);
        else command_help(stdout, commands[args.help_command].name);
        return 0;
    }
    int rc;
    switch (args.command) {
    case CMD_VERSION: printf("bgx %s\n", BGX_VERSION); return 0;
    case CMD_LIST: rc = list_instances(args.running_only, &err); break;
    case CMD_PRUNE: rc = mutate_all(CMD_PRUNE, args.dry_run, &err); break;
    case CMD_INFO: rc = info_instance(args.name, &err); break;
    case CMD_LOG: rc = log_instance(&args, &err); break;
    case CMD_STOP:
        if (!args.all) return mutate_instances(&args);
        rc = mutate_all(CMD_STOP, false, &err);
        break;
    case CMD_RENAME: rc = rename_instance(args.name, args.new_name, &err); break;
    case CMD_START: case CMD_RESTART: case CMD_REMOVE:
        return mutate_instances(&args);
    default: return 2; /* Help and invalid commands are handled before execution. */
    }
    if (rc) report_error(args.name, &err);
    return rc ? 1 : 0;
}
