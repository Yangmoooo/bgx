#include "bgx.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

const char *status_name(Status status) {
    switch (status) {
    case RUNNING: return "running";
    case EXITED: return "exited";
    case STALE: return "stale";
    default: return "unknown";
    }
}

typedef struct { int stage; int error; } LaunchMessage;
enum { MSG_EXECING = 1, MSG_ERROR = 2 };

#define BGX_LAUNCH_TIMEOUT_MS 5000
#define BGX_CLEANUP_TIMEOUT_MS 2000

static void free_candidates(char **paths) {
    if (!paths) return;
    for (size_t i = 0; paths[i]; ++i) free(paths[i]);
    free(paths);
}

/* Resolve search candidates before fork. Use execve, not execvp: execvp can
   silently reinterpret an executable text file as a shell script on ENOEXEC. */
static char **exec_candidates(const char *program, Error *err) {
    if (strchr(program, '/')) {
        char **paths = calloc(2, sizeof(*paths));
        if (paths) paths[0] = strdup(program);
        if (!paths || !paths[0]) { free_candidates(paths); fail(err, "out of memory"); return NULL; }
        return paths;
    }
    const char *env = getenv("PATH");
    char *search = NULL;
    if (env) search = strdup(env);
    else {
        size_t size = confstr(_CS_PATH, NULL, 0);
        if (!size) { fail(err, "cannot determine default executable path"); return NULL; }
        search = malloc(size);
        if (search) confstr(_CS_PATH, search, size);
    }
    if (!search) { fail(err, "out of memory"); return NULL; }
    size_t count = 1;
    for (const char *p = search; *p; ++p) if (*p == ':') count++;
    char **paths = calloc(count + 1, sizeof(*paths));
    if (!paths) { free(search); fail(err, "out of memory"); return NULL; }
    char *part = search;
    for (size_t i = 0; i < count; ++i) {
        char *end = strchr(part, ':');
        if (end) *end = 0;
        paths[i] = *part ? join_path(part, program, err) : strdup(program);
        if (!paths[i]) { free(search); free_candidates(paths); fail(err, "out of memory"); return NULL; }
        if (end) part = end + 1;
    }
    free(search);
    return paths;
}

static void child_report(int fd, int stage, int error) {
    LaunchMessage message = {stage, error};
    const char *p = (const char *)&message;
    size_t remaining = sizeof(message);
    while (remaining) {
        ssize_t n = write(fd, p, remaining);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        p += n;
        remaining -= (size_t)n;
    }
}

/* 0: message read, 1: clean EOF, -1: error/timeout */
static int read_message(int fd, LaunchMessage *message, int64_t deadline, Error *err) {
    memset(message, 0, sizeof(*message));
    char *p = (char *)message;
    size_t used = 0;
    while (used < sizeof(*message)) {
        int64_t now = monotonic_ms();
        if (now < 0) return syserr(err, "read launch clock");
        if (now >= deadline) return fail(err, "launch handshake timed out");
        struct pollfd pollfd = {.fd = fd, .events = POLLIN};
        int ready = poll(&pollfd, 1, (int)(deadline - now));
        if (ready < 0 && errno == EINTR) continue;
        if (ready < 0) return syserr(err, "poll launch handshake");
        if (!ready) return fail(err, "launch handshake timed out");
        ssize_t n = read(fd, p + used, sizeof(*message) - used);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) continue;
        if (n < 0) return syserr(err, "read launch handshake");
        if (!n) return used ? fail(err, "incomplete launch handshake") : 1;
        used += (size_t)n;
    }
    return 0;
}

typedef struct {
    int *fds;
    size_t count;
} OpenFds;

static int collect_open_fds(OpenFds *out, Error *err) {
    *out = (OpenFds){0};
#ifdef __linux__
    DIR *dir = opendir("/proc/self/fd");
    if (!dir) dir = opendir("/dev/fd");
#else
    DIR *dir = opendir("/dev/fd");
#endif
    if (!dir) return syserr(err, "inspect inherited descriptors");
    int dir_fd = dirfd(dir);
    if (dir_fd < 0) {
        syserr(err, "inspect inherited descriptors");
        closedir(dir);
        return -1;
    }
    size_t cap = 0;
    int rc = 0;
    for (;;) {
        errno = 0;
        struct dirent *ent = readdir(dir);
        if (!ent) {
            if (errno) rc = syserr(err, "inspect inherited descriptors");
            break;
        }
        if (ent->d_name[0] < '0' || ent->d_name[0] > '9') continue;
        char *end;
        long fd = strtol(ent->d_name, &end, 10);
        if (*end || fd < 3 || fd > INT_MAX || (int)fd == dir_fd) continue;
        if (out->count == cap) {
            size_t next = cap ? cap * 2 : 32;
            int *grown = realloc(out->fds, next * sizeof(*grown));
            if (!grown) { rc = fail(err, "out of memory"); break; }
            out->fds = grown;
            cap = next;
        }
        out->fds[out->count++] = (int)fd;
    }
    closedir(dir);
    if (rc) {
        free(out->fds);
        *out = (OpenFds){0};
    }
    return rc;
}

static void cleanup_failed_child(pid_t pid, bool kill_group) {
    if (kill_group) (void)kill(-pid, SIGKILL);
    (void)kill(pid, SIGKILL);
    int64_t start = monotonic_ms();
    int64_t deadline = start >= 0 ? start + BGX_CLEANUP_TIMEOUT_MS : 0;
    for (;;) {
        pid_t rc;
        do { rc = waitpid(pid, NULL, WNOHANG); } while (rc < 0 && errno == EINTR);
        if (rc == pid || (rc < 0 && errno == ECHILD)) return;
        int64_t now = monotonic_ms();
        if (start < 0 || now < 0 || now >= deadline) return;
        struct timespec delay = {.tv_nsec = 10000000};
        while (nanosleep(&delay, &delay) && errno == EINTR) {}
    }
}

static bool group_has_live_member(pid_t pgid) {
    int probe = kill(-pgid, 0);
    if (probe < 0 && errno == ESRCH) return false;
    ProcInfo member;
    Error ignored = {0};
    return platform_group_member(pgid, &member, &ignored) != 1;
}

int process_start(char *const argv[], int logfd, Identity *out, bool *exited_immediately, Error *err) {
    memset(out, 0, sizeof(*out));
    *exited_immediately = false;
    int status_pipe[2] = {-1, -1};
    int input = -1;
    pid_t pid = -1;
    bool in_own_group = false;
    OpenFds open_fds = {0};
    char **candidates = exec_candidates(argv[0], err);
    if (!candidates) return -1;
    input = open("/dev/null", O_RDONLY | O_CLOEXEC);
    if (input < 0) { syserr(err, "open detached input"); goto failed; }
    if (pipe(status_pipe)) { syserr(err, "create launch pipe"); goto failed; }
    for (int i = 0; i < 2; ++i) {
        if (fcntl(status_pipe[i], F_SETFD, FD_CLOEXEC)) {
            syserr(err, "secure launch pipe"); goto failed;
        }
    }
    if (fcntl(status_pipe[0], F_SETFL, O_NONBLOCK)) { syserr(err, "configure launch pipe"); goto failed; }
    char boot[80];
    if (platform_boot(boot, err)) goto failed;
    if (collect_open_fds(&open_fds, err)) goto failed;
    int64_t now = monotonic_ms();
    if (now < 0) { syserr(err, "read launch clock"); goto failed; }
    int64_t deadline = now + BGX_LAUNCH_TIMEOUT_MS;
    pid = fork();
    if (pid < 0) { syserr(err, "fork"); goto failed; }
    if (pid == 0) {
        close(status_pipe[0]);
        if (setsid() < 0) { child_report(status_pipe[1], MSG_ERROR, errno); _exit(127); }
        if (dup2(input, STDIN_FILENO) < 0 || dup2(logfd, STDOUT_FILENO) < 0 || dup2(logfd, STDERR_FILENO) < 0) {
            child_report(status_pipe[1], MSG_ERROR, errno); _exit(127);
        }
        for (size_t i = 0; i < open_fds.count; ++i) {
            int fd = open_fds.fds[i];
            if (fd != status_pipe[1]) close(fd);
        }
        struct sigaction action = {0};
        action.sa_handler = SIG_DFL;
        sigemptyset(&action.sa_mask);
        const int signals[] = {SIGPIPE, SIGHUP, SIGINT, SIGQUIT, SIGTERM, SIGCHLD};
        for (size_t i = 0; i < sizeof(signals) / sizeof(signals[0]); ++i) sigaction(signals[i], &action, NULL);
        sigset_t empty;
        sigemptyset(&empty);
        sigprocmask(SIG_SETMASK, &empty, NULL);
        child_report(status_pipe[1], MSG_EXECING, 0);
        bool denied = false;
        for (size_t i = 0; candidates[i]; ++i) {
            execve(candidates[i], argv, environ);
            int error = errno;
            if (error == EACCES) { denied = true; continue; }
            if (error == ENOENT || error == ENOTDIR) continue;
            child_report(status_pipe[1], MSG_ERROR, error);
            _exit(127);
        }
        child_report(status_pipe[1], MSG_ERROR, denied ? EACCES : ENOENT);
        _exit(127);
    }
    close(input); input = -1;
    close(status_pipe[1]); status_pipe[1] = -1;
    LaunchMessage message;
    int result = read_message(status_pipe[0], &message, deadline, err);
    if (result != 0 || message.stage != MSG_EXECING) {
        if (result == 1) fail(err, "child exited before exec");
        else if (!result && message.stage == MSG_ERROR)
            fail(err, "child setup failed: %s", strerror(message.error));
        else if (!result) fail(err, "unexpected launch message");
        goto failed;
    }
    in_own_group = true;
    result = read_message(status_pipe[0], &message, deadline, err);
    close(status_pipe[0]); status_pipe[0] = -1;
    if (result == 1) {
        /* EOF after MSG_EXECING proves execve succeeded and closed the pipe. */
        out->pid = pid;
        out->pgid = pid;
        strcpy(out->boot, boot);
        pid_t reaped;
        do { reaped = waitpid(pid, NULL, WNOHANG); } while (reaped < 0 && errno == EINTR);
        if (reaped == pid) {
            /* Leader already exited; keep running if descendants remain in the group. */
            *exited_immediately = !group_has_live_member(pid);
        } else {
            ProcInfo info;
            Error ignored = {0};
            int found = platform_process(pid, &info, &ignored);
            if (!found && !info.zombie) {
                strcpy(out->birth, info.birth);
            } else {
                if (!found) strcpy(out->birth, info.birth);
                *exited_immediately = !group_has_live_member(pid);
                do { reaped = waitpid(pid, NULL, WNOHANG); } while (reaped < 0 && errno == EINTR);
            }
        }
        free(open_fds.fds);
        free_candidates(candidates);
        return 0;
    }
    if (!result && message.stage == MSG_ERROR && message.error > 0)
        fail(err, "execute %s: %s", argv[0], strerror(message.error));
    else if (!result)
        fail(err, "unexpected exec result");
failed:
    if (input >= 0) close(input);
    for (int i = 0; i < 2; ++i)
        if (status_pipe[i] >= 0) close(status_pipe[i]);
    if (pid > 0) cleanup_failed_child(pid, in_own_group);
    free(open_fds.fds);
    free_candidates(candidates);
    return -1;
}

Status process_inspect(const Identity *id, bool *leader_alive, Error *err) {
    if (id->pid <= 1 || id->pgid != id->pid || !*id->boot) {
        fail(err, "invalid process identity"); return UNKNOWN;
    }
    char boot[80];
    if (platform_boot(boot, err)) return UNKNOWN;
    /* A different boot cannot contain this run. Do not inspect or signal its
       old PID/PGID: those numbers may now belong to unrelated processes. */
    if (strcmp(boot, id->boot)) return EXITED;
    int probe = kill(-id->pgid, 0);
    bool denied = false;
#ifdef __APPLE__
    denied = probe < 0 && errno == EPERM;
#endif
    if (probe < 0 && !denied) {
        if (errno == ESRCH) return EXITED;
        syserr(err, "inspect process group"); return UNKNOWN;
    }
    /* Check the group leader directly first when we have its start marker. */
    if (!denied && *id->birth) {
        ProcInfo leader;
        int found = platform_process(id->pid, &leader, err);
        if (found < 0) return UNKNOWN;
        if (!found) {
            if (strcmp(leader.birth, id->birth)) {
                fail(err, "process start marker does not match recorded identity"); return STALE;
            }
            if (leader.pgid != id->pgid || leader.sid != id->pgid) {
                fail(err, "process group or session does not match recorded identity"); return STALE;
            }
            if (!leader.zombie) {
                if (leader.uid != geteuid()) {
                    fail(err, "effective user differs (expected %lu, found %lu)",
                         (unsigned long)geteuid(), (unsigned long)leader.uid);
                    return STALE;
                }
                if (leader_alive) *leader_alive = true;
                return RUNNING;
            }
        }
    }
    ProcInfo member;
    int found = platform_group_member(id->pgid, &member, err);
    if (found < 0) return UNKNOWN;
    /* Darwin can deny signal-zero probes on exiting/zombie-only groups.
       Successful enumeration with no live members proves completion. */
    if (found == 1) return EXITED;
    if (denied) { errno = EPERM; syserr(err, "inspect process group"); return UNKNOWN; }
    /* setsid made the original SID equal to the PGID. All members of a
       group share that session, including after the leader has exited. */
    if (member.sid != id->pgid) {
        fail(err, "process session does not match recorded identity");
        return STALE;
    }
    if (member.pid == id->pid) {
        if (!*id->birth) {
            fail(err, "process leader PID does not match exited leader");
            return STALE;
        }
        if (strcmp(member.birth, id->birth)) {
            fail(err, "process start marker does not match recorded identity");
            return STALE;
        }
    }
    if (member.uid != geteuid()) {
        fail(err, "effective user differs (expected %lu, found %lu)",
             (unsigned long)geteuid(), (unsigned long)member.uid);
        return STALE;
    }
    if (leader_alive) *leader_alive = member.pid == id->pid;
    return RUNNING;
}

static int wait_exit(const Identity *id, int milliseconds, Error *err) {
    int64_t start = monotonic_ms();
    if (start < 0) return syserr(err, "read monotonic clock");
    for (;;) {
        Error observation = {0};
        Status state = process_inspect(id, NULL, &observation);
        if (state == EXITED) return 0;
        if (state == STALE) return fail(err, "process identity became stale while stopping");
        int64_t now = monotonic_ms();
        if (now < 0) return syserr(err, "read monotonic clock");
        if (now - start >= milliseconds) {
            if (state == UNKNOWN) return fail(err, "cannot confirm scope exit: %s", observation.text);
            return 1;
        }
        struct timespec delay = {.tv_sec = 0, .tv_nsec = 50000000};
        while (nanosleep(&delay, &delay) && errno == EINTR) {}
    }
}

int process_stop(const Identity *id, Error *err) {
    const int signals[] = {SIGTERM, SIGKILL};
    const int waits[] = {5000, 2000};
    for (int step = 0; step < 2; ++step) {
        Status state = process_inspect(id, NULL, err);
        if (state == EXITED) return 0;
        if (state != RUNNING) return fail(err, "refuse to signal %s identity", status_name(state));
        if (kill(-id->pgid, signals[step]) && errno != ESRCH) return syserr(err, "signal process group");
        int rc = wait_exit(id, waits[step], err);
        if (rc <= 0) return rc;
    }
    return fail(err, "process scope did not exit after SIGKILL");
}
