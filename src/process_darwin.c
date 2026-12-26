#include "bgx.h"

#include <errno.h>
#include <inttypes.h>
#include <libproc.h>
#include <stdlib.h>
#include <string.h>
#include <sys/proc.h>
#include <sys/proc_info.h>
#include <sys/sysctl.h>
#include <unistd.h>

int platform_boot(char out[80], Error *err) {
    char uuid[80];
    size_t length = sizeof(uuid);
    if (sysctlbyname("kern.bootsessionuuid", uuid, &length, NULL, 0))
        return syserr(err, "read boot session UUID");
    if (!length || length > sizeof(uuid))
        return fail(err, "empty boot session UUID");
    if (uuid[length - 1] == '\0') length--;
    while (length && (uuid[length - 1] == '\n' || uuid[length - 1] == '\r')) length--;
    if (!length || length >= sizeof(uuid))
        return fail(err, "invalid boot session UUID");
    memcpy(out, uuid, length);
    out[length] = '\0';
    return 0;
}

int platform_process(pid_t pid, ProcInfo *out, Error *err) {
    memset(out, 0, sizeof(*out));
    struct proc_bsdinfo info;
    errno = 0;
    int n = proc_pidinfo(pid, PROC_PIDTBSDINFO, 0, &info, sizeof(info));
    if (n != (int)sizeof(info)) {
        if (n == 0 && errno == ESRCH) return 1;
        return fail(err, "inspect PID %ld: %s", (long)pid, errno ? strerror(errno) : "incomplete process information");
    }
    out->pid = (pid_t)info.pbi_pid;
    out->pgid = (pid_t)info.pbi_pgid;
    out->sid = getsid(pid);
    if (out->sid < 0) return errno == ESRCH ? 1 : syserr(err, "inspect process session");
    out->uid = info.pbi_uid;
    out->zombie = info.pbi_status == SZOMB;
    snprintf(out->birth, sizeof(out->birth), "%" PRIu64 ":%06" PRIu64,
             info.pbi_start_tvsec, info.pbi_start_tvusec);
    return 0;
}

int platform_group_member(pid_t pgid, ProcInfo *member, Error *err) {
    int capacity = 4096;
    for (int attempt = 0; attempt < 6; ++attempt) {
        pid_t *pids = malloc((size_t)capacity);
        if (!pids) return fail(err, "out of memory");
        errno = 0;
        int bytes = proc_listpids(PROC_PGRP_ONLY, (uint32_t)pgid, pids, capacity);
        /* libproc returns zero both for an empty result and for syscall errors. */
        if (bytes < 0 || (!bytes && errno)) { free(pids); return syserr(err, "list process group"); }
        if (bytes >= capacity) { free(pids); capacity *= 2; continue; }
        int rc = 1;
        for (size_t i = 0; i < (size_t)bytes / sizeof(*pids); ++i) {
            if (pids[i] <= 0) continue;
            ProcInfo info;
            int found = platform_process(pids[i], &info, err);
            if (found < 0) { rc = -1; break; }
            if (!found && info.pgid == pgid && !info.zombie) {
                *member = info;
                rc = 0;
                break;
            }
        }
        free(pids);
        return rc;
    }
    return fail(err, "process group changed too quickly to inspect");
}
