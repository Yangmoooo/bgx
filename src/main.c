#include "bgx.h"
#include "cJSON.h"

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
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
    const char *summary;
    const char *syntax;
    const char *description;
    const char *details;
    const char *aliases[3];
} commands[] = {
    [CMD_START] = {"start", "start [NAME] [OPTIONS] -- PROGRAM ...",
     "start [NAME] [-r|--replace] [-C|--cwd DIR] -- PROGRAM [ARGS...]",
     "Start a background command and print its name.",
     "Omit NAME to generate a program name plus a four-character random suffix.\n"
     "An explicit name can be reused after its previous run has exited; use -r/--replace\n"
     "to stop a running task with the same name first. Reuse discards the previous record\n"
     "and log, even if the new command fails to start.\n"
     "Use -C/--cwd DIR to run in DIR instead of the current directory.\n"
     "The command inherits the current environment. Output is logged; stdin is disabled.\n", {"s"}},
    [CMD_RESTART] = {"restart", NULL, "restart NAME [NAME...]", "Restart recorded commands under the same names.",
     "Keep the name, command, and working directory; inherit the current environment.\n"
     "Check the directory before stopping. A stop failure prevents a new launch.\n"
     "Replace the old log when starting the new run; a launch failure does not restore it.\n"
     "Print each successful name. Stale, unknown, and invalid records are refused.\n"
     "Process names in order, continuing after errors; any failure makes the command exit nonzero.\n", {NULL}},
    [CMD_STOP] = {"stop", NULL, "stop {NAME [NAME...] | --all}", "Stop background commands and their process groups.",
     "Send TERM, wait up to 5 seconds, then KILL if needed. Keep records and logs.\n"
     "--all stops all safely identifiable recorded runs. Use it without names.\n"
     "Already-exited runs are harmless; stale, unknown, or unreadable records report errors.\n"
     "Process names in order, continuing after errors; any failure makes the command exit nonzero.\n", {NULL}},
    [CMD_RENAME] = {"rename", NULL, "rename OLD NEW", "Rename a run, keeping its process and log.",
     "The new name must be unused. The old name stops working after a successful rename.\n"
     "Running and exited runs can be renamed; stale, unknown, and invalid records are refused.\n", {NULL}},
    [CMD_LIST] = {"list", "list [OPTIONS]", "list [--running] [--json | -q|--quiet]", "List background commands and their status.",
     "Show name, status, leader PID, process group ID (PGID), uptime, and command.\n"
     "A running group with an exited leader shows '-' for PID.\n"
     "--running shows only tasks confirmed to be running.\n"
     "--json outputs a JSON array; -q/--quiet prints only task names.\n", {"ls"}},
    [CMD_INFO] = {"info", NULL, "info NAME [--json]", "Show a task's record and current status.",
     "Show recorded process IDs, leader status, start time, uptime, directory, command, log path, and log size.\n"
     "Recorded IDs are historical metadata, not proof that a process is still running.\n"
     "Startup failures include their diagnostics. Use --json for machine-readable output.\n", {NULL}},
    [CMD_REMOVE] = {"remove", NULL, "remove NAME [NAME...] [--force]", "Remove run records and logs.",
     "Runs must have exited. --force applies to every name and deletes data without stopping processes.\n"
     "Process names in order, continuing after errors; any failure makes the command exit nonzero.\n", {"rm"}},
    [CMD_PRUNE] = {"prune", NULL, "prune [--dry-run]", "Remove records and logs for tasks that have exited.",
     "Only tasks assessed as exited qualify; running tasks are skipped and no\n"
     "processes are signalled. Stale or unknown identity, unreadable records, and failed\n"
     "deletions are reported by name and make the command exit nonzero after other\n"
     "eligible tasks are removed.\n"
     "--dry-run lists what would be removed without changing files.\n", {NULL}},
    [CMD_LOG] = {"log", "log NAME [OPTIONS]", "log NAME [--clear | -p|--path | [-n|--tail N] [-f|--follow]]", "Print, follow, locate, or clear a command's log.",
     "Print the full log by default, or the last N lines with -n/--tail N.\n"
     "N must be a nonnegative integer; 0 prints nothing.\n"
     "-f/--follow keeps printing appended output until interrupted or the output closes.\n"
     "A follow session stays with the log opened for this execution, even after the name is reused.\n"
     "-p/--path prints the log file's absolute path.\n"
     "--clear empties the log of a running or exited task. Use it without --path, -n/--tail, or --follow.\n", {NULL}},
    [CMD_HELP] = {"help", NULL, "help [COMMAND]", "Show general or command-specific help.", "", {"-h", "--help"}},
    [CMD_VERSION] = {"version", NULL, "version", "Show the bgx version.", "", {"-V", "--version"}},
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
        const char *text = commands[i].summary ? commands[i].summary : commands[i].syntax;
        size_t length = strlen(text);
        if (length > width) width = length;
    }
    fputs("bgx - Run and manage background commands\n\n"
          "Usage:\n", out);
    for (size_t i = 0; i < sizeof(commands) / sizeof(commands[0]); ++i) {
        const char *text = commands[i].summary ? commands[i].summary : commands[i].syntax;
        if (i == CMD_LIST || i == CMD_REMOVE || i == CMD_HELP) fputc('\n', out);
        fprintf(out, "  bgx %-*s  %s", (int)width, text, commands[i].description);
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
    bool help, force, follow, clear_log, log_path, dry_run, has_tail, all, running_only, replace, json, quiet;
    Command help_command;
    const char *name;
    const char *new_name;
    const char *cwd;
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
        int separator = -1;
        for (int i = 2; i < argc; ++i) {
            const char *arg = argv[i];
            if (!strcmp(arg, "--")) { separator = i; break; }
            if (!strcmp(arg, "-r") || !strcmp(arg, "--replace")) {
                if (out->replace) return fail(err, "duplicate option: %s", arg);
                out->replace = true;
            } else if (!strcmp(arg, "-C") || !strcmp(arg, "--cwd")) {
                if (out->cwd) return fail(err, "duplicate option: %s", arg);
                if (++i == argc || !strcmp(argv[i], "--") || !*argv[i])
                    return fail(err, "%s requires a directory", arg);
                out->cwd = argv[i];
            } else if (arg[0] == '-') {
                return fail(err, "unknown option: %s", arg);
            } else if (!out->name) {
                out->name = arg;
                if (valid_name(out->name, err)) return -1;
            } else {
                return fail(err, "expected '--' before program");
            }
        }
        if (separator < 0) return fail(err, "expected '--' before program");
        if (out->replace && !out->name) return fail(err, "--replace requires a task name");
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
        else if ((command == CMD_LIST || command == CMD_INFO) && !strcmp(arg, "--json")) flag = &out->json;
        else if (command == CMD_LIST && (!strcmp(arg, "-q") || !strcmp(arg, "--quiet"))) flag = &out->quiet;
        else if (command == CMD_PRUNE && !strcmp(arg, "--dry-run")) flag = &out->dry_run;
        else if (command == CMD_LOG && !strcmp(arg, "--clear")) flag = &out->clear_log;
        else if (command == CMD_LOG && (!strcmp(arg, "-p") || !strcmp(arg, "--path"))) flag = &out->log_path;
        else if (command == CMD_LOG && (!strcmp(arg, "-f") || !strcmp(arg, "--follow"))) flag = &out->follow;
        if (flag) {
            if (*flag) return fail(err, "duplicate option: %s", arg);
            *flag = true;
        } else if (command == CMD_LOG && (!strcmp(arg, "-n") || !strcmp(arg, "--tail"))) {
            if (out->has_tail) return fail(err, "duplicate option: %s", arg);
            if (++i == argc) return fail(err, "%s requires a value", arg);
            const char *number = argv[i];
            if (!*number || strspn(number, "0123456789") != strlen(number))
                return fail(err, "%s requires a nonnegative integer", arg);
            errno = 0;
            out->tail_lines = strtoumax(number, NULL, 10);
            if (errno == ERANGE) return fail(err, "%s count is too large", arg);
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
    if (out->json && out->quiet)
        return fail(err, "--json cannot be combined with --quiet");
    if (out->log_path && (out->clear_log || out->has_tail || out->follow))
        return fail(err, "--path cannot be combined with --clear, --tail, or --follow");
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
    if (record->state != REC_STARTED) return EXITED;
    return process_inspect(&record->identity, leader_alive, err);
}

static int unsafe_status(const char *name, Status state, Error *err) {
    return fail(err, "has %s identity; inspect it or use bgx remove %s --force to delete data without stopping processes",
                status_name(state), name);
}

static time_t realtime_now(void) {
    struct timespec ts;
    return clock_gettime(CLOCK_REALTIME, &ts) ? (time_t)-1 : ts.tv_sec;
}

static int launch_task(Store *s, const char *name, char **argv, int argc,
                       const char *cwd, Error *err) {
    Record record = {.state = REC_FAILED, .started = realtime_now()};
    record.name = strdup(name);
    record.cwd = strdup(cwd);
    record.argv = calloc((size_t)argc + 1, sizeof(*record.argv));
    if (!record.name || !record.cwd || !record.argv) {
        record_free(&record);
        return fail(err, "out of memory");
    }
    if (record.started < 0) { record_free(&record); return fail(err, "cannot read current time"); }
    if (generate_run_id(record.run_id, err)) { record_free(&record); return -1; }
    for (int i = 0; i < argc; ++i) {
        record.argv[record.argc] = strdup(argv[i]);
        if (!record.argv[record.argc]) { record_free(&record); return fail(err, "out of memory"); }
        record.argc++;
    }
    char tmp[80] = {0};
    int logfd = store_prepare_tmp(s, tmp, err);
    if (logfd < 0) { record_free(&record); return -1; }
    Identity identity = {0};
    bool exited_immediately = false;
    int started = process_start(record.argv, logfd, &identity, &exited_immediately, err);
    close(logfd);
    int rc = -1;
    if (!started) {
        record.state = exited_immediately ? REC_EXITED : REC_STARTED;
        record.has_identity = true;
        record.identity = identity;
        rc = store_publish_tmp(s, tmp, &record, err);
        if (rc) append_error(err, "; command started (PID %ld) but could not be recorded", (long)identity.pid);
    } else {
        record.state = REC_FAILED;
        snprintf(record.error, sizeof(record.error), "%s", err->text);
        Error save_err = {0};
        if (store_publish_tmp(s, tmp, &record, &save_err))
            append_error(err, "; could not save diagnostics: %.120s", save_err.text);
    }
    record_free(&record);
    return rc;
}

static int stop_locked(Store *s, const char *name, Record *record, Error *err) {
    Status state = task_status(record, NULL, err);
    if (state == RUNNING) {
        if (process_stop(&record->identity, err)) return -1;
    } else if (state != EXITED) return unsafe_status(name, state, err);
    if (record->state != REC_STARTED) return 0;
    record->state = REC_EXITED;
    return store_save(s, record, err);
}

static int sync_pwd(const char *cwd, Error *err) {
    const char *env_pwd = getenv("PWD");
    struct stat cur, env;
    if (env_pwd && env_pwd[0] == '/' && !stat(".", &cur) && !stat(env_pwd, &env) &&
        cur.st_dev == env.st_dev && cur.st_ino == env.st_ino)
        return 0;
    return setenv("PWD", cwd, 1) ? syserr(err, "update PWD") : 0;
}

static int start_locked(Store *s, const char *name, Record *record, bool replace,
                        const char *target_cwd, int argc, char **argv, Error *err) {
    if (record->name) {
        Status state = task_status(record, NULL, err);
        if (state == RUNNING) {
            if (!replace) return fail(err, "is running; stop it before reusing its name");
            if (target_cwd && chdir(target_cwd)) return syserr(err, "enter working directory");
            target_cwd = NULL;
            if (stop_locked(s, name, record, err)) return -1;
        } else if (state != EXITED) return unsafe_status(name, state, err);
    }
    if (target_cwd && chdir(target_cwd)) return syserr(err, "enter working directory");
    char *cwd = getcwd(NULL, 0);
    if (!cwd) return syserr(err, "get working directory");
    int rc = sync_pwd(cwd, err);
    if (!rc && record->name) rc = store_remove(s, name, err);
    if (!rc) rc = launch_task(s, name, argv, argc, cwd, err);
    free(cwd);
    return rc;
}

static int remove_locked(Store *s, const char *name, Record *record, Error *err) {
    Status state = task_status(record, NULL, err);
    if (state == RUNNING) return fail(err, "is running; stop it before removing");
    if (state != EXITED) return unsafe_status(name, state, err);
    return store_remove(s, name, err);
}

static int restart_locked(Store *s, const char *name, Record *record, Error *err) {
    if (chdir(record->cwd)) return syserr(err, "enter recorded working directory");
    if (stop_locked(s, name, record, err)) return -1;
    return start_locked(s, name, record, false, NULL, (int)record->argc, record->argv, err);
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
        if (write_all(STDOUT_FILENO, buffer, (size_t)n, err)) return errno == EPIPE ? 0 : -1;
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
    int exists = store_exists(s, name, err);
    if (exists < 0) return -1;
    if (!exists) return fail(err, "instance not found");
    if (store_ensure_write_lock(s, err)) return -1;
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
    return rc;
}

static int check_readonly_stdout(bool *broken_pipe, Error *err) {
    if (!ferror(stdout)) return 0;
    int saved = errno;
    clearerr(stdout);
    if (saved == EPIPE) { *broken_pipe = true; return 0; }
    errno = saved;
    return saved ? syserr(err, "write output") : fail(err, "write output");
}

static int flush_readonly_stdout(bool *broken_pipe, Error *err) {
    if (*broken_pipe) return 0;
    if (ferror(stdout)) return check_readonly_stdout(broken_pipe, err);
    if (fflush(stdout)) {
        int saved = errno;
        clearerr(stdout);
        if (saved == EPIPE) { *broken_pipe = true; return 0; }
        errno = saved;
        return syserr(err, "write output");
    }
    return 0;
}

static int log_instance(const Arguments *args, Error *err) {
    Store s;
    int opened = store_open(&s, args->clear_log ? STORE_WRITE : STORE_READ, err);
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
    char *path = fd >= 0 && args->log_path ? store_log_path(&s, args->name, err) : NULL;
    store_close(&s); /* Release shared lock before streaming/following. */
    if (fd < 0) return -1;
    if (args->log_path) {
        close(fd);
        if (!path) return -1;
        bool broken_pipe = false;
        printf("%s\n", path);
        free(path);
        return flush_readonly_stdout(&broken_pipe, err);
    }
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
    time_t now = realtime_now();
    long long seconds = now > started ? (long long)(now - started) : 0;
    long long days = seconds / 86400;
    long long hours = (seconds % 86400) / 3600;
    long long minutes = (seconds % 3600) / 60;
    if (days)
        snprintf(out, 32, "%lldd %02lld:%02lld:%02lld", days, hours, minutes, seconds % 60);
    else
        snprintf(out, 32, "%02lld:%02lld:%02lld", hours, minutes, seconds % 60);
}

static void format_size(off_t bytes, char out[32]) {
    if (bytes < 0) { strcpy(out, "-"); return; }
    if (bytes < 1024) { snprintf(out, 32, "%lld B", (long long)bytes); return; }
    static const char *const units[] = {"KiB", "MiB", "GiB", "TiB"};
    double value = (double)bytes / 1024.0;
    size_t unit = 0;
    while (value >= 1023.95 && unit + 1 < sizeof(units) / sizeof(units[0])) {
        value /= 1024.0;
        unit++;
    }
    snprintf(out, 32, "%.1f %s", value, units[unit]);
}

static size_t terminal_width(void) {
    if (!isatty(STDOUT_FILENO)) return 0;
    struct winsize ws = {0};
    return !ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) && ws.ws_col > 0 ? (size_t)ws.ws_col : 0;
}

static size_t col_width(size_t min_width, const char *s) {
    size_t len = strlen(s);
    return len > min_width ? len : min_width;
}

static bool use_color(void) {
    if (!isatty(STDOUT_FILENO)) return false;
    const char *no_color = getenv("NO_COLOR");
    if (no_color && *no_color) return false;
    const char *term = getenv("TERM");
    return term && *term && strcmp(term, "dumb") != 0;
}

static const char *status_color(Status state) {
    return state == RUNNING ? "\033[32m" : state == EXITED ? "\033[2m" : "\033[31m";
}

static void print_status_col(Status state, bool color) {
    const char *text = status_name(state);
    if (!color) { printf("%-9s", text); return; }
    printf("%s%-9s\033[0m", status_color(state), text);
}

static int print_info(const Record *record, const char *log_path, Error *err) {
    Error observation = {0};
    bool leader_alive = false;
    Status state = task_status(record, &leader_alive, &observation);
    char pid[32] = "-", pgid[32] = "-", uptime[32] = "-", log_size[32] = "-", started[64];
    struct tm local;
    if (!localtime_r(&record->started, &local) ||
        !strftime(started, sizeof(started), "%Y-%m-%d %H:%M:%S %z", &local))
        return fail(err, "cannot format local start time");
    if (record->has_identity) {
        snprintf(pid, sizeof(pid), "%ld", (long)record->identity.pid);
        snprintf(pgid, sizeof(pgid), "%ld", (long)record->identity.pgid);
    }
    if (state == RUNNING) format_uptime(record->started, uptime);
    struct stat log_st;
    if (!lstat(log_path, &log_st) && S_ISREG(log_st.st_mode))
        format_size(log_st.st_size, log_size);
    printf("%-14s %s\n", "Name:", record->name);
    if (use_color())
        printf("%-14s %s%s\033[0m\n", "Status:", status_color(state), status_name(state));
    else
        printf("%-14s %s\n", "Status:", status_name(state));
    printf("%-14s %s\n", "Launch:", record->state == REC_FAILED ? "failed" : "started");
    if ((state == STALE || state == UNKNOWN) && observation.text[0])
        printf("%-14s %s\n", "Reason:", observation.text);
    printf("%-14s %s\n", "Recorded PID:", pid);
    printf("%-14s %s\n", "Recorded PGID:", pgid);
    if (state == RUNNING) printf("%-14s %s\n", "Leader:", leader_alive ? "running" : "exited");
    printf("%-14s %s\n", "Started:", started);
    printf("%-14s %s\n", "Uptime:", uptime);
    bool broken_pipe = false;
    info_value("Directory:", record->cwd);
    info_argv("Command:", (const char *const *)record->argv, record->argc);
    if (check_readonly_stdout(&broken_pipe, err)) return -1;
    if (broken_pipe) return 0;
    info_value("Log:", log_path);
    printf("%-14s %s\n", "Log size:", log_size);
    if (*record->error) info_value("Error:", record->error);
    return flush_readonly_stdout(&broken_pipe, err);
}

static bool add_json_item(cJSON *obj, const char *key, cJSON *item) {
    if (!item) return false;
    if (!cJSON_AddItemToObject(obj, key, item)) { cJSON_Delete(item); return false; }
    return true;
}

static cJSON *json_string_or_null(const char *value) {
    return value && *value ? cJSON_CreateString(value) : cJSON_CreateNull();
}

static cJSON *build_task_json(const Record *record, const char *log_path,
                              Status state, bool leader_alive, const Error *observation) {
    cJSON *obj = cJSON_CreateObject();
    if (!obj) return NULL;
    char started[32];
    if (format_time(record->started, started)) { cJSON_Delete(obj); return NULL; }
    cJSON *argv = cJSON_CreateArray();
    if (!argv) { cJSON_Delete(obj); return NULL; }
    for (size_t i = 0; i < record->argc; ++i) {
        cJSON *item = cJSON_CreateString(record->argv[i]);
        if (!item || !cJSON_AddItemToArray(argv, item)) {
            cJSON_Delete(item);
            cJSON_Delete(argv);
            cJSON_Delete(obj);
            return NULL;
        }
    }
    cJSON *uptime = NULL;
    if (state == RUNNING) {
        time_t now = realtime_now();
        long long sec = now > record->started ? (long long)(now - record->started) : 0;
        uptime = cJSON_CreateNumber((double)sec);
    } else {
        uptime = cJSON_CreateNull();
    }
    struct stat log_st;
    cJSON *log_size = log_path && !lstat(log_path, &log_st) && S_ISREG(log_st.st_mode)
        ? cJSON_CreateNumber((double)log_st.st_size) : cJSON_CreateNull();
    cJSON *reason = (state == STALE || state == UNKNOWN) && observation && observation->text[0]
        ? cJSON_CreateString(observation->text) : cJSON_CreateNull();
    bool ok = cJSON_AddStringToObject(obj, "name", record->name) &&
              cJSON_AddStringToObject(obj, "status", status_name(state)) &&
              cJSON_AddStringToObject(obj, "launch", record->state == REC_FAILED ? "failed" : "started") &&
              cJSON_AddStringToObject(obj, "run_id", record->run_id) &&
              add_json_item(obj, "pid", state == RUNNING && leader_alive
                  ? cJSON_CreateNumber((double)record->identity.pid) : cJSON_CreateNull()) &&
              add_json_item(obj, "pgid", state == RUNNING
                  ? cJSON_CreateNumber((double)record->identity.pgid) : cJSON_CreateNull()) &&
              add_json_item(obj, "recorded_pid", record->has_identity
                  ? cJSON_CreateNumber((double)record->identity.pid) : cJSON_CreateNull()) &&
              add_json_item(obj, "recorded_pgid", record->has_identity
                  ? cJSON_CreateNumber((double)record->identity.pgid) : cJSON_CreateNull()) &&
              add_json_item(obj, "leader_alive", state == RUNNING
                  ? cJSON_CreateBool(leader_alive) : cJSON_CreateNull()) &&
              cJSON_AddStringToObject(obj, "started_at", started) &&
              add_json_item(obj, "uptime_seconds", uptime) &&
              cJSON_AddStringToObject(obj, "cwd", record->cwd) &&
              add_json_item(obj, "argv", argv) &&
              add_json_item(obj, "log", json_string_or_null(log_path)) &&
              add_json_item(obj, "log_size", log_size) &&
              add_json_item(obj, "error", json_string_or_null(record->error)) &&
              add_json_item(obj, "reason", reason);
    if (!ok) { cJSON_Delete(obj); return NULL; }
    return obj;
}

static cJSON *build_unknown_json(const char *name, const Error *load_error) {
    cJSON *obj = cJSON_CreateObject();
    if (!obj) return NULL;
    bool ok = cJSON_AddStringToObject(obj, "name", name) &&
              cJSON_AddStringToObject(obj, "status", status_name(UNKNOWN)) &&
              add_json_item(obj, "error", json_string_or_null(load_error->text));
    if (!ok) { cJSON_Delete(obj); return NULL; }
    return obj;
}

static int print_json(const cJSON *root, Error *err) {
    char *text = cJSON_Print(root);
    if (!text) return fail(err, "out of memory");
    size_t len = strlen(text);
    int rc = write_all(STDOUT_FILENO, text, len, err) || write_all(STDOUT_FILENO, "\n", 1, err)
        ? (errno == EPIPE ? 0 : -1) : 0;
    free(text);
    return rc;
}

static int info_instance(const char *name, bool json, Error *err) {
    Store s;
    int opened = store_open(&s, STORE_READ, err);
    if (opened < 0) return -1;
    if (opened == 1) return fail(err, "instance not found");
    Record record;
    int loaded = store_load(&s, name, &record, err);
    char *path = loaded == 0 ? store_log_path(&s, name, err) : NULL;
    store_close(&s); /* Release shared lock before inspecting the process. */
    int rc = -1;
    if (loaded == 1) fail(err, "instance not found");
    else if (!loaded && path) {
        if (json) {
            Error observation = {0};
            bool leader_alive = false;
            Status state = task_status(&record, &leader_alive, &observation);
            cJSON *obj = build_task_json(&record, path, state, leader_alive, &observation);
            if (!obj) fail(err, "out of memory");
            else { rc = print_json(obj, err); cJSON_Delete(obj); }
        } else {
            rc = print_info(&record, path, err);
        }
    }
    record_free(&record);
    free(path);
    return rc;
}

static int mutate_name(Store *s, const Arguments *args, const char *name, Error *err) {
    Command command = args->command;
    int rc = -1;
    char generated[30];
    if (command == CMD_START && !name) {
        bool allocated = false;
        for (unsigned tries = 0; tries < 100; ++tries) {
            if (generate_name(args->program_argv[0], generated, err)) goto done;
            int occupied = store_exists(s, generated, err);
            if (occupied < 0) goto done;
            if (!occupied) { name = generated; allocated = true; break; }
        }
        if (!allocated) { fail(err, "could not allocate an unused name"); goto done; }
    } else if (command != CMD_START) {
        int exists = store_exists(s, name, err);
        if (exists < 0) goto done;
        if (!exists) {
            rc = args->force ? 0 : fail(err, "instance not found");
            goto done;
        }
        if (store_ensure_write_lock(s, err)) goto done;
    }
    if (command == CMD_REMOVE && args->force) {
        rc = store_remove(s, name, err);
    } else {
        Record record;
        int loaded = store_load(s, name, &record, err);
        if (loaded < 0) rc = -1;
        else if (command == CMD_START)
            rc = start_locked(s, name, &record, args->replace, args->cwd,
                              args->program_argc, args->program_argv, err);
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
    return rc;
}

static int mutate_instances(const Arguments *args) {
    if (args->force)
        fputs("bgx: --force deletes records and logs only; no processes will be stopped; old processes may still be running.\n", stderr);
    if (args->command == CMD_START && args->cwd) {
        Error cwd_err = {0};
        struct stat st;
        if (stat(args->cwd, &st)) {
            syserr(&cwd_err, "enter working directory");
            report_error(args->name, &cwd_err);
            return 1;
        }
        if (!S_ISDIR(st.st_mode)) {
            errno = ENOTDIR;
            syserr(&cwd_err, "enter working directory");
            report_error(args->name, &cwd_err);
            return 1;
        }
        if (access(args->cwd, X_OK)) {
            syserr(&cwd_err, "enter working directory");
            report_error(args->name, &cwd_err);
            return 1;
        }
    }
    Store s;
    Error open_error = {0};
    int opened = store_open(&s, args->command == CMD_START ? STORE_CREATE : STORE_WRITE, &open_error);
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
    }
    store_close(&s);
    return failed ? 1 : 0;
}

static int rename_instance(const char *name, const char *new_name, Error *err) {
    Store s;
    int opened = store_open(&s, STORE_WRITE, err);
    if (opened < 0) return -1;
    if (opened == 1) return fail(err, "instance not found");
    int rc = -1;
    Record record = {0};
    int exists = store_exists(&s, name, err);
    if (exists < 0) goto done;
    if (!exists) { fail(err, "instance not found"); goto done; }
    if (store_ensure_write_lock(&s, err)) goto done;
    int loaded = store_load(&s, name, &record, err);
    if (loaded < 0) goto done;
    if (loaded == 1) { fail(err, "instance not found"); goto done; }
    Status state = task_status(&record, NULL, err);
    if (state != RUNNING && state != EXITED) { unsafe_status(name, state, err); goto done; }
    rc = !strcmp(name, new_name) ? 0 : store_rename(&s, name, new_name, err);
done:
    record_free(&record);
    store_close(&s);
    return rc;
}

typedef struct {
    char *name;
    char *log_path;
    Record record;
    bool loaded;
    Error load_error;
} SnapshotEntry;

static void free_snapshot(SnapshotEntry *entries, size_t count) {
    for (size_t i = 0; i < count; ++i) {
        free(entries[i].name);
        free(entries[i].log_path);
        record_free(&entries[i].record);
    }
    free(entries);
}

static int load_snapshot(Store *s, bool with_log_path,
                         void (*report_invalid)(const char *, const Error *),
                         SnapshotEntry **out_entries, size_t *out_count, bool *partial, Error *err) {
    *out_entries = NULL;
    *out_count = 0;
    if (partial) *partial = false;
    char **names = NULL;
    size_t count = 0;
    int rc = store_names(s, &names, &count, report_invalid, err);
    if (rc < 0) {
        for (size_t i = 0; i < count; ++i) free(names[i]);
        free(names);
        return -1;
    }
    if (rc == 1 && partial) *partial = true;
    SnapshotEntry *entries = count ? calloc(count, sizeof(*entries)) : NULL;
    if (count && !entries) {
        for (size_t i = 0; i < count; ++i) free(names[i]);
        free(names);
        return fail(err, "out of memory");
    }
    size_t used = 0;
    for (size_t i = 0; i < count; ++i) {
        SnapshotEntry entry = {.name = names[i]};
        int loaded = store_load(s, names[i], &entry.record, &entry.load_error);
        if (loaded == 1) { free(entry.name); continue; }
        entry.loaded = loaded == 0;
        if (entry.loaded && with_log_path) {
            entry.log_path = store_log_path(s, names[i], err);
            if (!entry.log_path) {
                free(entry.name);
                record_free(&entry.record);
                for (size_t j = i + 1; j < count; ++j) free(names[j]);
                free(names);
                free_snapshot(entries, used);
                return -1;
            }
        }
        entries[used++] = entry;
    }
    free(names);
    *out_entries = entries;
    *out_count = used;
    return 0;
}

static int prune_dry_run(Error *err) {
    Store s;
    int opened = store_open(&s, STORE_READ, err);
    if (opened < 0) return -1;
    SnapshotEntry *entries = NULL;
    size_t count = 0, removed = 0;
    bool failed = false;
    int rc = opened == 1 ? 0 : load_snapshot(&s, false, NULL, &entries, &count, NULL, err);
    store_close(&s); /* Release shared lock before inspecting processes. */
    bool broken_pipe = false;
    if (!rc) {
        for (size_t i = 0; !rc && i < count; ++i) {
            if (!entries[i].loaded) {
                report_error(entries[i].name, &entries[i].load_error);
                failed = true;
                continue;
            }
            Error detail = {0};
            Status state = task_status(&entries[i].record, NULL, &detail);
            if (state == EXITED) {
                if (!broken_pipe) {
                    printf("Would remove %s\n", entries[i].name);
                    if (check_readonly_stdout(&broken_pipe, err)) rc = -1;
                }
                removed++;
            } else if (state != RUNNING) {
                if (!detail.text[0]) fail(&detail, "%s", status_name(state));
                report_error(entries[i].name, &detail);
                failed = true;
            }
        }
        if (!rc && !broken_pipe) {
            printf("Would remove %zu task(s).\n", removed);
            rc = flush_readonly_stdout(&broken_pipe, err);
        }
    }
    free_snapshot(entries, count);
    if (rc) return -1;
    return failed ? fail(err, "some tasks could not be pruned") : 0;
}

static int mutate_all(Command command, bool dry_run, Error *err) {
    if (command == CMD_PRUNE && dry_run) return prune_dry_run(err);
    Store s;
    int opened = store_open(&s, STORE_WRITE, err);
    if (opened < 0) return -1;
    char **names = NULL;
    size_t count = 0, removed = 0;
    bool failed = false;
    int rc = opened == 1 ? 0 : store_names(&s, &names, &count, NULL, err);
    if (!rc && opened == 0) {
        bool had_lock = s.lock >= 0;
        if (count && store_ensure_write_lock(&s, err)) rc = -1;
        if (!rc && !had_lock && s.lock >= 0) {
            for (size_t i = 0; i < count; ++i) free(names[i]);
            free(names);
            names = NULL; count = 0;
            rc = store_names(&s, &names, &count, NULL, err);
        }
        if (!rc && command == CMD_PRUNE && s.lock >= 0) store_sweep_tmp(&s);
    }
    for (size_t i = 0; !rc && i < count; ++i) {
        Record record;
        Error detail = {0};
        int loaded = store_load(&s, names[i], &record, &detail);
        if (loaded == 1) continue;
        if (loaded < 0) {
            report_error(names[i], &detail);
            failed = true;
            continue;
        }
        if (command == CMD_STOP) {
            if (stop_locked(&s, names[i], &record, &detail)) {
                report_error(names[i], &detail);
                failed = true;
            }
        } else {
            Status state = task_status(&record, NULL, &detail);
            if (state == EXITED) {
                if (store_remove(&s, names[i], &detail)) {
                    report_error(names[i], &detail);
                    failed = true;
                } else {
                    printf("Removed %s\n", names[i]);
                    removed++;
                }
            } else if (state != RUNNING) {
                if (!detail.text[0]) fail(&detail, "%s", status_name(state));
                report_error(names[i], &detail);
                failed = true;
            }
        }
        record_free(&record);
    }
    for (size_t i = 0; i < count; ++i) free(names[i]);
    free(names);
    store_close(&s);
    if (rc) return -1;
    if (command == CMD_STOP) return failed ? fail(err, "some runs could not be stopped") : 0;
    printf("Removed %zu task(s).\n", removed);
    if (fflush(stdout)) return syserr(err, "write output");
    return failed ? fail(err, "some tasks could not be pruned") : 0;
}

static int list_instances(bool running_only, bool json, bool quiet, Error *err) {
    Store s;
    int opened = store_open(&s, STORE_READ, err);
    if (opened < 0) return -1;
    if (opened == 1) {
        bool broken_pipe = false;
        if (json) fputs("[]\n", stdout);
        else if (!quiet) printf("%-24s %-9s %-8s %-8s %-14s %s\n", "NAME", "STATUS", "PID", "PGID", "UPTIME", "COMMAND");
        return flush_readonly_stdout(&broken_pipe, err);
    }
    SnapshotEntry *entries = NULL;
    size_t count = 0;
    bool incomplete = false;
    bool broken_pipe = false;
    int rc = load_snapshot(&s, json, report_error, &entries, &count, &incomplete, err);
    store_close(&s); /* Release shared lock before inspecting processes. */
    cJSON *array = NULL;
    if (!rc && json) {
        array = cJSON_CreateArray();
        if (!array) rc = fail(err, "out of memory");
    }
    if (!rc && !json && !quiet) {
        printf("%-24s %-9s %-8s %-8s %-14s %s\n", "NAME", "STATUS", "PID", "PGID", "UPTIME", "COMMAND");
        if (check_readonly_stdout(&broken_pipe, err)) rc = -1;
    }
    bool color = !json && !quiet && use_color();
    size_t term_width = !json && !quiet ? terminal_width() : 0;
    for (size_t i = 0; !rc && i < count; ++i) {
        if (!entries[i].loaded) {
            if (!running_only && !broken_pipe) {
                if (json) {
                    cJSON *item = build_unknown_json(entries[i].name, &entries[i].load_error);
                    if (!item || !cJSON_AddItemToArray(array, item)) {
                        cJSON_Delete(item);
                        rc = fail(err, "out of memory");
                    }
                } else if (quiet) {
                    printf("%s\n", entries[i].name);
                    if (check_readonly_stdout(&broken_pipe, err)) rc = -1;
                } else {
                    printf("%-24s ", entries[i].name);
                    print_status_col(UNKNOWN, color);
                    printf(" %-8s %-8s %-14s %s\n", "-", "-", "-", "-");
                    if (check_readonly_stdout(&broken_pipe, err)) rc = -1;
                }
            }
            report_error(entries[i].name, &entries[i].load_error);
            incomplete = true;
            continue;
        }
        if (broken_pipe) continue;
        Record *task = &entries[i].record;
        Error inspect_error = {0};
        bool leader_alive = false;
        Status state = task_status(task, &leader_alive, &inspect_error);
        if (running_only && state != RUNNING) continue;
        if (json) {
            cJSON *item = build_task_json(task, entries[i].log_path, state, leader_alive, &inspect_error);
            if (!item || !cJSON_AddItemToArray(array, item)) {
                cJSON_Delete(item);
                rc = fail(err, "out of memory");
            }
            continue;
        }
        if (quiet) {
            printf("%s\n", entries[i].name);
            if (check_readonly_stdout(&broken_pipe, err)) rc = -1;
            continue;
        }
        char pid[32] = "-", pgid[32] = "-", uptime[32] = "-";
        if (state == RUNNING) {
            if (leader_alive) snprintf(pid, sizeof(pid), "%ld", (long)task->identity.pid);
            snprintf(pgid, sizeof(pgid), "%ld", (long)task->identity.pgid);
            format_uptime(task->started, uptime);
        }
        printf("%-24s ", entries[i].name);
        print_status_col(state, color);
        printf(" %-8s %-8s %-14s ", pid, pgid, uptime);
        size_t prefix = col_width(24, entries[i].name) + 1 + 9 + 1 +
                        col_width(8, pid) + 1 + col_width(8, pgid) + 1 +
                        col_width(14, uptime) + 1;
        size_t max_cmd = term_width >= prefix + 3 ? term_width - prefix : 0;
        print_command(stdout, (const char *const *)task->argv, task->argc, max_cmd);
        fputc('\n', stdout);
        if (check_readonly_stdout(&broken_pipe, err)) rc = -1;
    }
    if (!rc && json) rc = print_json(array, err);
    cJSON_Delete(array);
    free_snapshot(entries, count);
    if (!json && !rc) rc = flush_readonly_stdout(&broken_pipe, err);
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
    case CMD_LIST: rc = list_instances(args.running_only, args.json, args.quiet, &err); break;
    case CMD_PRUNE: rc = mutate_all(CMD_PRUNE, args.dry_run, &err); break;
    case CMD_INFO: rc = info_instance(args.name, args.json, &err); break;
    case CMD_LOG: rc = log_instance(&args, &err); break;
    case CMD_STOP:
        if (!args.all) return mutate_instances(&args);
        rc = mutate_all(CMD_STOP, false, &err);
        break;
    case CMD_RENAME: rc = rename_instance(args.name, args.new_name, &err); break;
    case CMD_START: case CMD_RESTART: case CMD_REMOVE:
        return mutate_instances(&args);
    default: return 2;
    }
    if (rc) report_error(args.name, &err);
    return rc ? 1 : 0;
}
