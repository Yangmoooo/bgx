#ifndef BGX_H
#define BGX_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/types.h>
#include <time.h>

#define BGX_SCHEMA 4
#define BGX_MAX_META (8u * 1024u * 1024u)
#define BGX_LOG_FILE "output.log"

typedef struct { char text[512]; } Error;
int fail(Error *err, const char *fmt, ...);
int syserr(Error *err, const char *what);
void append_error(Error *err, const char *fmt, ...);
char *join_path(const char *a, const char *b, Error *err);
int write_all(int fd, const void *data, size_t length, Error *err);
int read_all(int fd, size_t limit, char **out, size_t *length, Error *err);
int valid_name(const char *name, Error *err);
int generate_name(const char *program, char out[30], Error *err);
int format_time(time_t t, char out[32]);
int parse_time(const char *s, time_t *out);
void print_arg(FILE *out, const char *arg);
int64_t monotonic_ms(void);

typedef struct {
    pid_t pid;
    pid_t pgid;
    char birth[80];
    char boot[80];
} Identity;

typedef enum { PENDING, STARTED, FAILED } LaunchState;
const char *launch_state_name(LaunchState state);

typedef struct {
    char *name;
    char **argv;
    size_t argc;
    char *cwd;
    time_t started;
    bool exited; /* Confirmed completion; retained identity is historical. */
    bool has_identity;
    Identity identity;
    /* Source file of a loaded record. Even pre-fork failures have a log
       and metadata to protect against concurrent name reuse during prune. */
    dev_t meta_device;
    ino_t meta_inode;
    LaunchState launch;
    char error[512];
} Record;
void record_free(Record *record);

#ifdef BGX_TESTING
void bgx_test_point(const char *point);
int bgx_test_fault(const char *point);
void bgx_test_child(pid_t pid);
#else
#define bgx_test_point(point) ((void)0)
#define bgx_test_fault(point) 0
#define bgx_test_child(pid) ((void)0)
#endif

typedef struct {
    char *path;
    int root;
    int instances;
    int locks;
} Store;
int store_open(Store *s, bool create, Error *err); /* 1: absent */
int store_open_locks(Store *s, Error *err); /* existing store; creates the lock directory */
void store_close(Store *s);
int store_lock(Store *s, const char *name, Error *err); /* owned fd or -1 */
int store_lock_existing(Store *s, const char *name, int *lock, Error *err); /* 1: absent */
/* published is true once the atomic rename succeeds, even if directory sync fails. */
int store_save(Store *s, const Record *record, bool *published, Error *err);
int store_load(Store *s, const char *name, Record *record, Error *err); /* 1: absent */
int store_exists(Store *s, const char *name, Error *err); /* 1: any entry, 0: absent, -1: error */
int store_create_log(Store *s, const char *name, Error *err); /* owned fd or -1 */
int store_remove(Store *s, const char *name, Error *err);
/* Caller holds both name locks; target must be absent. */
int store_rename(Store *s, const char *name, const char *new_name, Error *err);
/* Open the log and load its record from the same directory. Caller owns both. */
int store_log(Store *s, const char *name, bool writable, Record *record, Error *err);
char *store_log_path(Store *s, const char *name, Error *err); /* owned absolute path */
/* With a reporter, skip invalid directory names and return 1 for a partial list.
   Without one, any invalid name aborts enumeration. */
int store_names(Store *s, char ***names, size_t *count,
                void (*report_invalid)(const char *, const Error *), Error *err);

typedef enum { RUNNING, EXITED, STALE, UNKNOWN } Status;
const char *status_name(Status status);
typedef enum { LAUNCH_OK, LAUNCH_FAILED, LAUNCH_UNCERTAIN } LaunchResult;
/* Guards candidate release: must persist the identity durably before the gate
   is written; a nonzero return refuses to release the candidate. */
typedef int (*ReleaseGuard)(void *context, const Identity *identity, Error *err);
LaunchResult process_start(char *const argv[], int logfd, ReleaseGuard guard, void *guard_context,
                           Identity *out, Error *err);
/* Whether the last launch handled an interrupt while the handshake was active. */
bool process_launch_interrupted(void);
int process_abort_launch(const Identity *id, Error *err);
Status process_inspect(const Identity *id, bool *leader_alive, Error *err);
int process_stop(const Identity *id, Error *err);

/* Native process observation; a zombie is not a live member of a scope. */
typedef struct { pid_t pgid, sid; uid_t uid; bool zombie; bool execed; char birth[80]; } ProcInfo;
int platform_process(pid_t pid, ProcInfo *out, Error *err); /* 1: absent */
int platform_boot(char out[80], Error *err);
int platform_group_member(pid_t pgid, ProcInfo *member, Error *err); /* 1: no live member */
/* False when platform_process reports an exited but unreaped child as absent;
   Darwin hides zombies from proc_pidinfo, Linux leaves them in /proc. */
extern const bool platform_process_sees_zombies;

#endif
