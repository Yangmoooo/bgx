#ifndef BGX_H
#define BGX_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/types.h>
#include <time.h>

#define BGX_SCHEMA 5
#define BGX_MAX_META (8u * 1024u * 1024u)
#define BGX_LOG_FILE "output.log"
#define BGX_RUN_ID_SIZE 33

typedef struct { char text[512]; } Error;
int fail(Error *err, const char *fmt, ...);
int syserr(Error *err, const char *what);
void append_error(Error *err, const char *fmt, ...);
char *join_path(const char *a, const char *b, Error *err);
int write_all(int fd, const void *data, size_t length, Error *err);
int read_all(int fd, size_t limit, char **out, size_t *length, Error *err);
int valid_name(const char *name, Error *err);
int generate_name(const char *program, char out[30], Error *err);
int generate_run_id(char out[BGX_RUN_ID_SIZE], Error *err);
int format_time(time_t t, char out[32]);
int parse_time(const char *s, time_t *out);
void print_arg(FILE *out, const char *arg);
void print_command(FILE *out, const char *const *argv, size_t argc, size_t max_cols);
void format_arg(const char *arg, char *out, size_t size);
int64_t monotonic_ms(void);

typedef struct {
    pid_t pid;
    pid_t pgid;
    char birth[80]; /* Empty when the leader exited before launch inspection. */
    char boot[80];
} Identity;

typedef enum { REC_STARTED, REC_EXITED, REC_FAILED } RecordState;
const char *record_state_name(RecordState state);

typedef struct {
    char *name;
    char run_id[BGX_RUN_ID_SIZE];
    char **argv;
    size_t argc;
    char *cwd;
    time_t started;
    RecordState state;
    bool has_identity;
    Identity identity;
    char error[512];
} Record;
void record_free(Record *record);

typedef enum { STORE_READ, STORE_WRITE, STORE_CREATE } StoreMode;
typedef struct {
    char *path;
    int root;
    int instances;
    int lock; /* state.lock held in LOCK_SH or LOCK_EX, or -1 */
} Store;
int store_open(Store *s, StoreMode mode, Error *err); /* 1: absent */
int store_ensure_write_lock(Store *s, Error *err);
void store_unlock(Store *s);
void store_close(Store *s);
int store_save(Store *s, const Record *record, Error *err);
int store_load(Store *s, const char *name, Record *record, Error *err); /* 1: absent */
int store_exists(Store *s, const char *name, Error *err); /* 1: any entry, 0: absent, -1: error */
int store_prepare_tmp(Store *s, char tmp[80], Error *err); /* owned log fd or -1 */
int store_publish_tmp(Store *s, const char *tmp, const Record *record, Error *err);
void store_discard_tmp(Store *s, const char *tmp);
void store_sweep_tmp(Store *s);
int store_remove(Store *s, const char *name, Error *err);
int store_rename(Store *s, const char *name, const char *new_name, Error *err);
int store_log(Store *s, const char *name, bool writable, Record *record, Error *err);
char *store_log_path(Store *s, const char *name, Error *err); /* owned absolute path */
/* With a reporter, skip invalid directory names and return 1 for a partial list.
   Without one, any invalid name aborts enumeration. */
int store_names(Store *s, char ***names, size_t *count,
                void (*report_invalid)(const char *, const Error *), Error *err);

typedef enum { RUNNING, EXITED, STALE, UNKNOWN } Status;
const char *status_name(Status status);
int process_start(char *const argv[], int logfd, Identity *out, bool *exited_immediately, Error *err);
Status process_inspect(const Identity *id, bool *leader_alive, Error *err);
int process_stop(const Identity *id, Error *err);

/* Native process observation; a zombie is not a live member of a scope. */
typedef struct { pid_t pid, pgid, sid; uid_t uid; bool zombie; char birth[80]; } ProcInfo;
int platform_process(pid_t pid, ProcInfo *out, Error *err); /* 1: absent */
int platform_boot(char out[80], Error *err);
int platform_group_member(pid_t pgid, ProcInfo *member, Error *err); /* 1: no live member */

#endif
