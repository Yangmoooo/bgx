#include "bgx.h"
#include "cJSON.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pwd.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

/* Lowercase filename plus an uppercase-position bitmap: Web -> web.1.
   No two names differ only by filename case, even on case-insensitive volumes.
   The longest key is 161 bytes. */
#define NAME_KEY_SIZE (128 + 1 + 32 + 1)
static const char hex_digits[] = "0123456789abcdef";

const char *record_state_name(RecordState state) {
    switch (state) {
    case REC_STARTED: return "started";
    case REC_EXITED: return "exited";
    case REC_FAILED: return "failed";
    }
    return "invalid";
}

static int name_key(const char *name, char key[NAME_KEY_SIZE], Error *err) {
    if (valid_name(name, err)) return -1;
    size_t length = strlen(name);
    unsigned char uppercase[32] = {0};
    bool has_uppercase = false;
    for (size_t i = 0; i < length; ++i) {
        char c = name[i];
        if (c >= 'A' && c <= 'Z') {
            c += 'a' - 'A';
            uppercase[i / 4] |= 1u << (i % 4);
            has_uppercase = true;
        }
        key[i] = c;
    }
    size_t used = length;
    if (has_uppercase) {
        key[used++] = '.';
        for (size_t i = 0; i < (length + 3) / 4; ++i)
            key[used++] = hex_digits[uppercase[i]];
    }
    key[used] = 0;
    return 0;
}

static int key_name(const char *key, char name[129], Error *err) {
    size_t length = strcspn(key, ".");
    if (!length || length > 128) return fail(err, "invalid instance directory name");
    memcpy(name, key, length);
    name[length] = 0;
    if (key[length]) {
        if (strlen(key + length + 1) != (length + 3) / 4)
            return fail(err, "invalid instance name encoding");
        for (size_t i = 0; i < length; ++i) {
            const char *digit = strchr(hex_digits, key[length + 1 + i / 4]);
            if (!digit) return fail(err, "invalid instance name encoding");
            if ((unsigned)(digit - hex_digits) & (1u << (i % 4))) {
                if (name[i] < 'a' || name[i] > 'z') return fail(err, "invalid instance name encoding");
                name[i] -= 'a' - 'A';
            }
        }
    }
    char canonical[NAME_KEY_SIZE];
    if (name_key(name, canonical, err)) return -1;
    if (strcmp(canonical, key)) return fail(err, "noncanonical instance directory name");
    return 0;
}

static int mkdir_parents(const char *path, Error *err) {
    char *copy = strdup(path);
    if (!copy) return fail(err, "out of memory");
    for (char *p = copy + 1; ; ++p) {
        if (*p && *p != '/') continue;
        char saved = *p;
        *p = 0;
        if (mkdir(copy, 0700) && errno != EEXIST) {
            free(copy);
            return syserr(err, "create state directory");
        }
        *p = saved;
        if (!saved) break;
    }
    free(copy);
    return 0;
}

static int open_dir(int parent, const char *name, bool create, Error *err) {
    if (create && mkdirat(parent, name, 0700) && errno != EEXIST)
        return syserr(err, "create directory");
    int fd = openat(parent, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return syserr(err, "open directory");
    struct stat st;
    if (fstat(fd, &st) || st.st_uid != geteuid()) {
        close(fd);
        return fail(err, "managed directory is not owned by current user");
    }
    if (create && fchmod(fd, 0700)) {
        close(fd);
        return syserr(err, "secure directory");
    }
    return fd;
}

static int open_instance(Store *s, const char *name, bool create, Error *err) {
    char key[NAME_KEY_SIZE];
    if (name_key(name, key, err)) return -1;
    return open_dir(s->instances, key, create, err);
}

static int acquire_state_lock(Store *s, int flock_op, bool create, Error *err) {
    int fd = -1;
    if (create) {
        /* Avoid macOS concurrent openat(..., O_CREAT) without O_EXCL returning spurious ENOENT. */
        for (int tries = 0; tries < 4; ++tries) {
            fd = openat(s->root, "state.lock", O_RDWR | O_NOFOLLOW | O_CLOEXEC);
            if (fd >= 0 || errno != ENOENT) break;
            fd = openat(s->root, "state.lock", O_RDWR | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
            if (fd >= 0 || errno != EEXIST) break;
        }
    } else {
        int flags = O_NOFOLLOW | O_CLOEXEC | (flock_op == LOCK_SH ? O_RDONLY : O_RDWR);
        fd = openat(s->root, "state.lock", flags);
    }
    if (fd < 0) {
        if (!create && errno == ENOENT) return 1;
        return syserr(err, "open state lock");
    }
    struct stat st;
    if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_uid != geteuid()) {
        close(fd);
        return fail(err, "invalid state lock file");
    }
    if (create && fchmod(fd, 0600)) {
        close(fd);
        return syserr(err, "secure state lock");
    }
    int rc;
    do { rc = flock(fd, flock_op); } while (rc < 0 && errno == EINTR);
    if (rc < 0) {
        close(fd);
        return syserr(err, "lock state");
    }
    s->lock = fd;
    return 0;
}

int store_open(Store *s, StoreMode mode, Error *err) {
    *s = (Store){.root = -1, .instances = -1, .lock = -1};
    bool create = mode == STORE_CREATE;
    const char *base = getenv("BGX_STATE_HOME");
    if (base && *base) s->path = strdup(base);
    else {
        base = getenv("XDG_STATE_HOME");
        if (base && base[0] == '/') s->path = join_path(base, "bgx", err);
        else {
            base = getenv("HOME");
            if (!base || !*base) {
                struct passwd *pw = getpwuid(getuid());
                base = pw ? pw->pw_dir : NULL;
            }
            if (!base || !*base) return fail(err, "cannot determine home directory");
            s->path = join_path(base, ".local/state/bgx", err);
        }
    }
    if (!s->path) return fail(err, "out of memory");
    if (s->path[0] != '/') {
        char *cwd = getcwd(NULL, 0);
        if (!cwd) { store_close(s); return syserr(err, "get working directory"); }
        char *absolute = join_path(cwd, s->path, err);
        free(cwd);
        free(s->path);
        s->path = absolute;
        if (!absolute) { store_close(s); return -1; }
    }
    if (create && mkdir_parents(s->path, err)) { store_close(s); return -1; }
    s->root = open(s->path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (s->root < 0) {
        int absent = errno == ENOENT;
        if (!absent) syserr(err, "open state directory");
        store_close(s);
        return absent && !create ? 1 : -1;
    }
    struct stat st;
    if (fstat(s->root, &st) || st.st_uid != geteuid()) {
        store_close(s);
        return fail(err, "state directory is not owned by current user");
    }
    if (create && fchmod(s->root, 0700)) {
        store_close(s);
        return syserr(err, "secure state directory");
    }
    s->instances = open_dir(s->root, "instances", create, err);
    if (s->instances < 0) {
        int absent = errno == ENOENT;
        store_close(s);
        return absent && !create ? 1 : -1;
    }
    int lock_op = mode == STORE_READ ? LOCK_SH : LOCK_EX;
    if (acquire_state_lock(s, lock_op, create, err) < 0) {
        store_close(s);
        return -1;
    }
    return 0;
}

int store_ensure_write_lock(Store *s, Error *err) {
    if (s->lock >= 0) return 0;
    if (s->root < 0) return fail(err, "state directory is not open");
    return acquire_state_lock(s, LOCK_EX, true, err) < 0 ? -1 : 0;
}

void store_unlock(Store *s) {
    if (s->lock >= 0) {
        close(s->lock);
        s->lock = -1;
    }
}

void store_close(Store *s) {
    store_unlock(s);
    if (s->instances >= 0) close(s->instances);
    if (s->root >= 0) close(s->root);
    free(s->path);
    *s = (Store){.root = -1, .instances = -1, .lock = -1};
}

static int regular_file(int dir, const char *name, int flags, Error *err) {
    int fd = openat(dir, name, flags | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC, 0600);
    if (fd < 0) return syserr(err, name);
    struct stat st;
    if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_uid != geteuid()) {
        close(fd);
        return fail(err, "%s must be a private regular file", name);
    }
    return fd;
}

static bool only_keys(const cJSON *obj, const char *const *keys) {
    if (!cJSON_IsObject(obj)) return false;
    for (const cJSON *item = obj->child; item; item = item->next) {
        bool known = false;
        for (size_t i = 0; keys[i]; ++i)
            if (item->string && !strcmp(keys[i], item->string)) known = true;
        if (!known) return false;
        for (const cJSON *prior = obj->child; prior != item; prior = prior->next)
            if (!strcmp(prior->string, item->string)) return false;
    }
    return true;
}

static const char *string_field(const cJSON *obj, const char *key) {
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(obj, key);
    return cJSON_IsString(v) ? v->valuestring : NULL;
}

static int pid_field(const cJSON *obj, const char *key, pid_t *out) {
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (!cJSON_IsNumber(v) || !(v->valuedouble >= 2 && v->valuedouble <= INT_MAX)) return -1;
    int n = (int)v->valuedouble;
    if ((double)n != v->valuedouble) return -1;
    *out = (pid_t)n;
    return 0;
}

static bool valid_run_id(const char *id) {
    if (!id || strlen(id) != BGX_RUN_ID_SIZE - 1) return false;
    for (size_t i = 0; i < BGX_RUN_ID_SIZE - 1; ++i) {
        char c = id[i];
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
    }
    return true;
}

static bool decode_identity(const cJSON *id, bool *has, Identity *out) {
    const char *const identity_keys[] = {"kind", "pid", "process_group", "start_marker", "boot_id", NULL};
    *has = false;
    if (!id || cJSON_IsNull(id)) return true;
    const char *kind = string_field(id, "kind");
    const char *birth = string_field(id, "start_marker");
    const char *boot = string_field(id, "boot_id");
    if (!only_keys(id, identity_keys) || !kind || strcmp(kind, "unix") ||
        !birth || strlen(birth) >= sizeof(out->birth) ||
        !boot || !*boot || strlen(boot) >= sizeof(out->boot) ||
        pid_field(id, "pid", &out->pid) || pid_field(id, "process_group", &out->pgid) ||
        out->pid != out->pgid) return false;
    strcpy(out->birth, birth);
    strcpy(out->boot, boot);
    *has = true;
    return true;
}

/* 0: ok, 1: invalid, 2: out of memory */
static int decode_argv(const cJSON *args, char ***out_argv, size_t *out_argc) {
    if (!cJSON_IsArray(args)) return 1;
    int count = cJSON_GetArraySize(args);
    if (count <= 0) return 1;
    char **argv = calloc((size_t)count + 1, sizeof(*argv));
    if (!argv) return 2;
    size_t argc = 0;
    const cJSON *item = args->child;
    for (int i = 0; i < count; ++i, item = item->next) {
        if (!cJSON_IsString(item) || (!i && !*item->valuestring)) {
            for (size_t j = 0; j < argc; ++j) free(argv[j]);
            free(argv);
            return 1;
        }
        argv[argc] = strdup(item->valuestring);
        if (!argv[argc]) {
            for (size_t j = 0; j < argc; ++j) free(argv[j]);
            free(argv);
            return 2;
        }
        argc++;
    }
    *out_argv = argv;
    *out_argc = argc;
    return 0;
}

/* Reject escaped NUL rather than silently accepting a truncated field/key. */
static int reject_nul(const char *data, size_t length, Error *err) {
    if (memchr(data, 0, length)) return fail(err, "NUL byte in metadata");
    for (size_t i = 0; i < length; ++i) {
        if (data[i] != '\\' || i + 1 == length) continue;
        if (i + 5 < length && !memcmp(data + i + 1, "u0000", 5))
            return fail(err, "NUL escape in metadata");
        ++i;
    }
    return 0;
}

static int decode_record_fields(const cJSON *json, const char *name, Record *r, Error *err) {
    const char *const keys[] = {"schema_version", "run_id", "argv", "cwd", "started_at",
                                "state", "process_identity", "error", NULL};
    int rc = -1;
    const cJSON *schema = cJSON_GetObjectItemCaseSensitive(json, "schema_version");
    if (cJSON_IsObject(json) && cJSON_IsNumber(schema) && schema->valuedouble != BGX_SCHEMA) {
        if (schema->valuedouble >= 1 && schema->valuedouble < BGX_SCHEMA) {
            int version = (int)schema->valuedouble;
            if ((double)version == schema->valuedouble) {
                return fail(err, "unsupported schema version %d (expected %d); stop old tasks and clear the state directory",
                            version, BGX_SCHEMA);
            }
        }
        return fail(err, "invalid, unsupported or incomplete record");
    }
    const char *run_id = string_field(json, "run_id");
    const char *cwd = string_field(json, "cwd");
    const char *started = string_field(json, "started_at");
    const char *state = string_field(json, "state");
    const char *error = string_field(json, "error");
    const cJSON *args = cJSON_GetObjectItemCaseSensitive(json, "argv");
    if (!only_keys(json, keys) || !cJSON_IsNumber(schema) || schema->valuedouble != BGX_SCHEMA ||
        !valid_run_id(run_id) || !cwd || cwd[0] != '/' ||
        !started || parse_time(started, &r->started) || !state ||
        !error || strlen(error) >= sizeof(r->error)) goto invalid;
    if (!strcmp(state, "started")) r->state = REC_STARTED;
    else if (!strcmp(state, "exited")) r->state = REC_EXITED;
    else if (!strcmp(state, "failed")) r->state = REC_FAILED;
    else goto invalid;
    if (!decode_identity(cJSON_GetObjectItemCaseSensitive(json, "process_identity"), &r->has_identity, &r->identity))
        goto invalid;
    if ((r->state == REC_STARTED && !r->has_identity) ||
        (r->state == REC_FAILED && (!*error || r->has_identity))) goto invalid;
    switch (decode_argv(args, &r->argv, &r->argc)) {
    case 0: break;
    case 1: goto invalid;
    default: goto oom;
    }
    r->name = strdup(name);
    r->cwd = strdup(cwd);
    if (!r->name || !r->cwd) goto oom;
    memcpy(r->run_id, run_id, BGX_RUN_ID_SIZE);
    strcpy(r->error, error);
    rc = 0;
    goto done;
invalid:
    fail(err, "invalid, unsupported or incomplete record");
    goto done;
oom:
    fail(err, "out of memory");
done:
    if (rc) record_free(r);
    return rc;
}

static int decode_record(const char *data, size_t length, const char *name, Record *r, Error *err) {
    if (reject_nul(data, length, err)) return -1;
    const char *end = NULL;
    cJSON *json = cJSON_ParseWithLengthOpts(data, length + 1, &end, 1);
    if (!json) return fail(err, "invalid JSON metadata");
    int rc = decode_record_fields(json, name, r, err);
    cJSON_Delete(json);
    return rc;
}

static cJSON *encode_argv(const char *const *argv, size_t argc) {
    cJSON *args = cJSON_CreateArray();
    if (!args) return NULL;
    for (size_t i = 0; i < argc; ++i) {
        cJSON *item = cJSON_CreateString(argv[i]);
        if (!item) { cJSON_Delete(args); return NULL; }
        if (!cJSON_AddItemToArray(args, item)) { cJSON_Delete(item); cJSON_Delete(args); return NULL; }
    }
    return args;
}

static bool add_identity(cJSON *obj, bool has_identity, const Identity *identity) {
    if (!has_identity) return true;
    cJSON *id = cJSON_AddObjectToObject(obj, "process_identity");
    return id && cJSON_AddStringToObject(id, "kind", "unix") &&
           cJSON_AddNumberToObject(id, "pid", identity->pid) &&
           cJSON_AddNumberToObject(id, "process_group", identity->pgid) &&
           cJSON_AddStringToObject(id, "start_marker", identity->birth) &&
           cJSON_AddStringToObject(id, "boot_id", identity->boot);
}

static cJSON *encode_record(const Record *r) {
    char started[32];
    if (!valid_run_id(r->run_id) || format_time(r->started, started)) return NULL;
    cJSON *obj = cJSON_CreateObject();
    if (!obj) return NULL;
    if (!cJSON_AddNumberToObject(obj, "schema_version", BGX_SCHEMA) ||
        !cJSON_AddStringToObject(obj, "run_id", r->run_id) ||
        !cJSON_AddStringToObject(obj, "cwd", r->cwd) ||
        !cJSON_AddStringToObject(obj, "started_at", started) ||
        !cJSON_AddStringToObject(obj, "state", record_state_name(r->state)) ||
        !cJSON_AddStringToObject(obj, "error", r->error)) goto error;
    cJSON *args = encode_argv((const char *const *)r->argv, r->argc);
    if (!args || !cJSON_AddItemToObject(obj, "argv", args)) { cJSON_Delete(args); goto error; }
    if (!add_identity(obj, r->has_identity, &r->identity)) goto error;
    return obj;
error:
    cJSON_Delete(obj);
    return NULL;
}

static char *serialize_record(const Record *record, size_t *length, Error *err) {
    cJSON *obj = encode_record(record);
    if (!obj) { fail(err, "encode record: out of memory"); return NULL; }
    char *json = cJSON_Print(obj);
    cJSON_Delete(obj);
    if (!json) { fail(err, "encode record: out of memory"); return NULL; }
    *length = strlen(json);
    /* The reader counts the trailing newline in the file size. */
    if (*length >= BGX_MAX_META) {
        free(json);
        fail(err, "record exceeds size limit");
        return NULL;
    }
    return json;
}

static int load_record(int dir, const char *name, Record *out, Error *err) {
    memset(out, 0, sizeof(*out));
    int fd = regular_file(dir, "meta.json", O_RDONLY, err);
    if (fd < 0) return errno == ENOENT ? 1 : -1;
    char *data = NULL;
    size_t length = 0;
    int rc = read_all(fd, BGX_MAX_META, &data, &length, err);
    close(fd);
    if (!rc) rc = decode_record(data, length, name, out, err);
    free(data);
    return rc;
}

static int write_record_atomic(int dir, const char *json, size_t length, Error *err) {
    char temp[80];
    int fd = -1;
    for (unsigned i = 0; i < 100; ++i) {
        snprintf(temp, sizeof(temp), ".meta-%ld-%u.tmp", (long)getpid(), i);
        fd = openat(dir, temp, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
        if (fd >= 0 || errno != EEXIST) break;
    }
    if (fd < 0) return syserr(err, "create temporary record");
    int rc = fchmod(fd, 0600) ? syserr(err, "secure record") : 0;
    if (!rc) rc = write_all(fd, json, length, err);
    if (!rc) rc = write_all(fd, "\n", 1, err);
    if (close(fd) && !rc) rc = syserr(err, "close record");
    if (!rc && renameat(dir, temp, dir, "meta.json")) rc = syserr(err, "replace record");
    if (rc) unlinkat(dir, temp, 0);
    return rc;
}

int store_save(Store *s, const Record *record, Error *err) {
    size_t length = 0;
    char *json = serialize_record(record, &length, err);
    if (!json) return -1;
    int dir = open_instance(s, record->name, true, err);
    if (dir < 0) { free(json); return -1; }
    int rc = write_record_atomic(dir, json, length, err);
    close(dir);
    free(json);
    return rc;
}

int store_load(Store *s, const char *name, Record *record, Error *err) {
    memset(record, 0, sizeof(*record));
    int dir = open_instance(s, name, false, err);
    if (dir < 0) return errno == ENOENT ? 1 : -1;
    int rc = load_record(dir, name, record, err);
    close(dir);
    if (rc == 1) return fail(err, "incomplete record; inspect or remove it with --force");
    return rc;
}

int store_exists(Store *s, const char *name, Error *err) {
    char key[NAME_KEY_SIZE];
    if (name_key(name, key, err)) return -1;
    struct stat st;
    if (!fstatat(s->instances, key, &st, AT_SYMLINK_NOFOLLOW)) return 1;
    return errno == ENOENT ? 0 : syserr(err, "inspect name");
}

/* dirfd traversal never follows links, even for force cleanup of damaged data. */
static int remove_entry(int parent, const char *name, unsigned depth, Error *err) {
    struct stat st;
    if (fstatat(parent, name, &st, AT_SYMLINK_NOFOLLOW)) {
        if (errno == ENOENT) return 0;
        return syserr(err, "inspect cleanup entry");
    }
    if (!S_ISDIR(st.st_mode)) {
        if (unlinkat(parent, name, 0)) return syserr(err, "remove file");
        return 0;
    }
    if (depth > 64) return fail(err, "cleanup directory nesting too deep");
    int fd = openat(parent, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return syserr(err, "open cleanup directory");
    DIR *dir = fdopendir(fd);
    if (!dir) { close(fd); return syserr(err, "read cleanup directory"); }
    int rc = 0;
    for (;;) {
        errno = 0;
        struct dirent *ent = readdir(dir);
        if (!ent) { if (errno) rc = syserr(err, "list cleanup directory"); break; }
        if (!strcmp(ent->d_name, ".") || !strcmp(ent->d_name, "..")) continue;
        if (remove_entry(fd, ent->d_name, depth + 1, err)) { rc = -1; break; }
    }
    closedir(dir);
    if (!rc && unlinkat(parent, name, AT_REMOVEDIR)) rc = syserr(err, "remove instance directory");
    return rc;
}

int store_prepare_tmp(Store *s, char tmp[80], Error *err) {
    int created = -1;
    for (unsigned i = 0; i < 100; ++i) {
        snprintf(tmp, 80, ".tmp-%ld-%u", (long)getpid(), i);
        created = mkdirat(s->instances, tmp, 0700);
        if (!created || errno != EEXIST) break;
    }
    if (created < 0) return syserr(err, "create temporary instance directory");
    int dir = open_dir(s->instances, tmp, true, err);
    if (dir < 0) { store_discard_tmp(s, tmp); return -1; }
    int logfd = regular_file(dir, BGX_LOG_FILE, O_CREAT | O_EXCL | O_WRONLY | O_APPEND, err);
    if (logfd >= 0 && fchmod(logfd, 0600)) {
        syserr(err, "secure log");
        close(logfd);
        logfd = -1;
    }
    close(dir);
    if (logfd < 0) store_discard_tmp(s, tmp);
    return logfd;
}

int store_publish_tmp(Store *s, const char *tmp, const Record *record, Error *err) {
    char key[NAME_KEY_SIZE];
    if (name_key(record->name, key, err)) { store_discard_tmp(s, tmp); return -1; }
    size_t length = 0;
    char *json = serialize_record(record, &length, err);
    if (!json) { store_discard_tmp(s, tmp); return -1; }
    int dir = open_dir(s->instances, tmp, false, err);
    int rc = dir < 0 ? -1 : 0;
    if (!rc) rc = write_record_atomic(dir, json, length, err);
    if (dir >= 0) close(dir);
    free(json);
    if (!rc && renameat(s->instances, tmp, s->instances, key))
        rc = syserr(err, "publish instance directory");
    if (rc) store_discard_tmp(s, tmp);
    return rc;
}

void store_discard_tmp(Store *s, const char *tmp) {
    if (!tmp || !*tmp) return;
    Error ignored = {0};
    (void)remove_entry(s->instances, tmp, 0, &ignored);
}

void store_sweep_tmp(Store *s) {
    int fd = dup(s->instances);
    if (fd < 0) return;
    DIR *dir = fdopendir(fd);
    if (!dir) { close(fd); return; }
    rewinddir(dir);
    for (;;) {
        struct dirent *ent = readdir(dir);
        if (!ent) break;
        if (strncmp(ent->d_name, ".tmp-", 5)) continue;
        Error ignored = {0};
        (void)remove_entry(s->instances, ent->d_name, 0, &ignored);
    }
    closedir(dir);
}

int store_remove(Store *s, const char *name, Error *err) {
    char key[NAME_KEY_SIZE];
    if (name_key(name, key, err)) return -1;
    return remove_entry(s->instances, key, 0, err);
}

int store_rename(Store *s, const char *name, const char *new_name, Error *err) {
    char source[NAME_KEY_SIZE], target[NAME_KEY_SIZE];
    if (name_key(name, source, err) || name_key(new_name, target, err)) return -1;
    int exists = store_exists(s, new_name, err);
    if (exists < 0) return -1;
    if (exists) return fail(err, "name already exists: %s", new_name);
    if (renameat(s->instances, source, s->instances, target)) return syserr(err, "rename instance");
    return 0;
}

int store_log(Store *s, const char *name, bool writable, Record *record, Error *err) {
    memset(record, 0, sizeof(*record));
    int dir = open_instance(s, name, false, err);
    if (dir < 0) return errno == ENOENT ? fail(err, "instance not found") : -1;
    int loaded = load_record(dir, name, record, err);
    int fd = -1;
    if (!loaded)
        fd = regular_file(dir, BGX_LOG_FILE, writable ? O_WRONLY : O_RDONLY, err);
    else if (loaded == 1)
        fail(err, "incomplete record");
    close(dir);
    return fd;
}

char *store_log_path(Store *s, const char *name, Error *err) {
    char key[NAME_KEY_SIZE], relative[NAME_KEY_SIZE + sizeof("instances/" BGX_LOG_FILE) + 1];
    if (name_key(name, key, err)) return NULL;
    snprintf(relative, sizeof(relative), "instances/%s/" BGX_LOG_FILE, key);
    return join_path(s->path, relative, err);
}

static int compare_names(const void *a, const void *b) {
    return strcmp(*(char *const *)a, *(char *const *)b);
}

int store_names(Store *s, char ***names, size_t *count,
                void (*report_invalid)(const char *, const Error *), Error *err) {
    *names = NULL; *count = 0;
    int fd = dup(s->instances);
    if (fd < 0) return syserr(err, "duplicate registry directory");
    DIR *dir = fdopendir(fd);
    if (!dir) { close(fd); return syserr(err, "read registry"); }
    rewinddir(dir);
    int rc = 0;
    for (;;) {
        errno = 0;
        struct dirent *ent = readdir(dir);
        if (!ent) { if (errno) rc = syserr(err, "list registry"); break; }
        if (ent->d_name[0] == '.') continue;
        struct stat st;
        if (fstatat(fd, ent->d_name, &st, AT_SYMLINK_NOFOLLOW)) {
            if (errno == ENOENT) continue;
            rc = syserr(err, "inspect registry entry"); break;
        }
        if (!S_ISDIR(st.st_mode)) continue;
        char decoded[129];
        Error detail = {0};
        if (key_name(ent->d_name, decoded, &detail)) {
            if (!report_invalid) {
                char quoted[256];
                format_arg(ent->d_name, quoted, sizeof(quoted));
                fail(err, "%s: %s", quoted, detail.text);
                rc = -1;
                break;
            }
            report_invalid(ent->d_name, &detail);
            rc = 1;
            continue;
        }
        char *name = strdup(decoded);
        char **grown = realloc(*names, (*count + 1) * sizeof(**names));
        if (!name || !grown) {
            free(name);
            if (grown) *names = grown;
            rc = fail(err, "out of memory"); break;
        }
        *names = grown;
        (*names)[(*count)++] = name;
    }
    closedir(dir);
    if (rc >= 0 && *count) qsort(*names, *count, sizeof(**names), compare_names);
    return rc;
}
