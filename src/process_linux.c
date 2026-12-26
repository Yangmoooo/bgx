#include "bgx.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

int platform_boot(char out[80], Error *err) {
    int fd = open("/proc/sys/kernel/random/boot_id", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return syserr(err, "read boot ID");
    char *data = NULL;
    size_t length = 0;
    int rc = read_all(fd, 79, &data, &length, err);
    close(fd);
    if (rc) return rc;
    while (length && (data[length - 1] == '\n' || data[length - 1] == '\r')) data[--length] = 0;
    if (!length) rc = fail(err, "empty boot ID");
    else memcpy(out, data, length + 1);
    free(data);
    return rc;
}

static int read_process_file(int dir, const char *name, char **data, Error *err) {
    int fd = openat(dir, name, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        if (errno == ENOENT || errno == ESRCH) return 1;
        syserr(err, "open process information");
        return -1;
    }
    size_t length = 0;
    int rc = read_all(fd, 1024 * 1024, data, &length, err);
    int saved_errno = errno;
    close(fd);
    if (rc && saved_errno == ESRCH) return 1;
    return rc;
}

static int effective_uid(char *status, uid_t *uid, Error *err) {
    char *save = NULL;
    for (char *line = strtok_r(status, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
        if (strncmp(line, "Uid:", 4)) continue;
        unsigned long real, effective, saved, filesystem;
        char extra;
        if (sscanf(line + 4, "%lu %lu %lu %lu %c", &real, &effective, &saved, &filesystem, &extra) != 4 ||
            (unsigned long)(uid_t)effective != effective)
            return fail(err, "malformed process UID");
        *uid = (uid_t)effective;
        return 0;
    }
    return fail(err, "missing process UID");
}

int platform_process(pid_t pid, ProcInfo *out, Error *err) {
    memset(out, 0, sizeof(*out));
    char path[80];
    snprintf(path, sizeof(path), "/proc/%ld", (long)pid);
    int dir = open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dir < 0) {
        if (errno == ENOENT || errno == ESRCH) return 1;
        return syserr(err, "open process directory");
    }
    char *data = NULL, *status = NULL;
    int rc = read_process_file(dir, "stat", &data, err);
    if (!rc) rc = read_process_file(dir, "status", &status, err);
    close(dir);
    if (!rc) rc = status ? effective_uid(status, &out->uid, err) : fail(err, "missing process status");
    free(status);
    if (rc || !data) { free(data); return rc ? rc : fail(err, "missing process stat"); }
    char *end = strrchr(data, ')');
    if (!end || end[1] != ' ') { free(data); return fail(err, "malformed process stat"); }
    char *save = NULL, *field = strtok_r(end + 2, " ", &save);
    bool have_session = false, have_birth = false;
    for (int index = 0; field; ++index, field = strtok_r(NULL, " ", &save)) {
        if (index == 0) out->zombie = field[0] == 'Z' || field[0] == 'X';
        if (index == 2 || index == 3) {
            char *tail;
            errno = 0;
            long n = strtol(field, &tail, 10);
            if (errno || *tail || n < 0 || n > INT_MAX) break;
            if (index == 2) out->pgid = (pid_t)n;
            else {
                out->sid = (pid_t)n;
                have_session = true;
            }
        }
        if (index == 19) {
            size_t n = strspn(field, "0123456789");
            if (!n || field[n] || n >= sizeof(out->birth)) break;
            memcpy(out->birth, field, n + 1);
            have_birth = true;
            break;
        }
    }
    free(data);
    if (!have_session || !have_birth) return fail(err, "incomplete process stat");
    out->pid = pid;
    return 0;
}

int platform_group_member(pid_t pgid, ProcInfo *member, Error *err) {
    if (kill(-pgid, 0) < 0 && errno == ESRCH) return 1;
    DIR *dir = opendir("/proc");
    if (!dir) return syserr(err, "open process table");
    int rc = 1;
    int denied_errno = 0;
    for (;;) {
        errno = 0;
        struct dirent *ent = readdir(dir);
        if (!ent) { if (errno) rc = syserr(err, "list processes"); break; }
        if (ent->d_name[0] < '0' || ent->d_name[0] > '9') continue;
        char *end;
        long pid = strtol(ent->d_name, &end, 10);
        if (*end || pid <= 1 || pid > INT_MAX) continue;
        pid_t group = getpgid((pid_t)pid);
        if (group < 0) {
            if (errno == ESRCH) continue;
            if (errno == EPERM || errno == EACCES) {
                if (!denied_errno) denied_errno = errno;
                continue;
            }
            rc = syserr(err, "inspect process group");
            break;
        }
        if (group != pgid) continue;
        ProcInfo info;
        int found = platform_process((pid_t)pid, &info, err);
        if (found < 0) { rc = -1; break; }
        if (!found && info.pgid == pgid && !info.zombie) {
            *member = info;
            rc = 0;
            break;
        }
    }
    closedir(dir);
    if (rc == 1 && denied_errno) {
        errno = denied_errno;
        return syserr(err, "inspect process group");
    }
    return rc;
}
