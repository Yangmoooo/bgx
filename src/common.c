#include "bgx.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <locale.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <wchar.h>

int fail(Error *err, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(err->text, sizeof(err->text), fmt, ap);
    va_end(ap);
    errno = EINVAL;
    return -1;
}

int syserr(Error *err, const char *what) {
    int saved = errno;
    int rc = fail(err, "%s: %s", what, strerror(saved));
    errno = saved;
    return rc;
}

void append_error(Error *err, const char *fmt, ...) {
    size_t used = strlen(err->text);
    if (used >= sizeof(err->text) - 1) return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(err->text + used, sizeof(err->text) - used, fmt, ap);
    va_end(ap);
}

char *join_path(const char *a, const char *b, Error *err) {
    size_t na = strlen(a), nb = strlen(b);
    if (na > SIZE_MAX - nb - 2) { fail(err, "path too long"); return NULL; }
    char *out = malloc(na + nb + 2);
    if (!out) { fail(err, "out of memory"); return NULL; }
    snprintf(out, na + nb + 2, "%s/%s", a, b);
    return out;
}

int write_all(int fd, const void *data, size_t length, Error *err) {
    const char *p = data;
    while (length) {
        ssize_t n = write(fd, p, length);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return syserr(err, "write");
        p += n;
        length -= (size_t)n;
    }
    return 0;
}

int read_all(int fd, size_t limit, char **out, size_t *length, Error *err) {
    size_t cap = 4096, used = 0;
    if (cap > limit + 1) cap = limit + 1;
    char *data = malloc(cap + 1);
    if (!data) return fail(err, "out of memory");
    for (;;) {
        if (used == cap) {
            if (cap > limit) { free(data); return fail(err, "file exceeds size limit"); }
            size_t next = cap > (limit + 1) / 2 ? limit + 1 : cap * 2;
            char *grown = realloc(data, next + 1);
            if (!grown) { free(data); return fail(err, "out of memory"); }
            data = grown;
            cap = next;
        }
        ssize_t n = read(fd, data + used, cap - used);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) { free(data); return syserr(err, "read"); }
        if (n == 0) break;
        used += (size_t)n;
        if (used > limit) { free(data); return fail(err, "file exceeds size limit"); }
    }
    data[used] = 0;
    *out = data;
    *length = used;
    return 0;
}

int valid_name(const char *name, Error *err) {
    size_t len = strlen(name);
    if (!len || len > 128) return fail(err, "name must contain 1-128 characters");
    for (size_t i = 0; i < len; ++i) {
        unsigned char c = (unsigned char)name[i];
        bool alnum = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
        if (!alnum && (i == 0 || (c != '_' && c != '-')))
            return fail(err, "name must use ASCII letters, digits, '_' or '-', beginning with a letter or digit");
    }
    return 0;
}

int generate_name(const char *program, char out[30], Error *err) {
    const char *base = strrchr(program, '/');
    base = base ? base + 1 : program;
    size_t used = 0;
    for (const unsigned char *p = (const unsigned char *)base; *p && used < 24; ++p) {
        unsigned char c = *p;
        if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
        bool alnum = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9');
        if (!used && !alnum) continue;
        out[used++] = alnum || c == '_' || c == '-' ? (char)c : '-';
    }
    if (!used) { memcpy(out, "task", 4); used = 4; }
    out[used++] = '-';
    int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return syserr(err, "open random source");
    const char alphabet[] = "abcdefghijklmnopqrstuvwxyz0123456789";
    for (unsigned i = 0; i < 4;) {
        unsigned char byte;
        ssize_t n = read(fd, &byte, 1);
        if (n < 0 && errno == EINTR) continue;
        if (n != 1) {
            if (n < 0) syserr(err, "read random source");
            else fail(err, "random source ended unexpectedly");
            close(fd);
            return -1;
        }
        if (byte >= 252) continue; /* Rejection sampling avoids modulo bias. */
        out[used++] = alphabet[byte % 36];
        ++i;
    }
    close(fd);
    out[used] = 0;
    return 0;
}

int generate_run_id(char out[BGX_RUN_ID_SIZE], Error *err) {
    int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return syserr(err, "open random source");
    unsigned char raw[16];
    size_t used = 0;
    while (used < sizeof(raw)) {
        ssize_t n = read(fd, raw + used, sizeof(raw) - used);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) {
            if (n < 0) syserr(err, "read random source");
            else fail(err, "random source ended unexpectedly");
            close(fd);
            return -1;
        }
        used += (size_t)n;
    }
    close(fd);
    static const char hex[] = "0123456789abcdef";
    for (size_t i = 0; i < sizeof(raw); ++i) {
        out[i * 2] = hex[raw[i] >> 4];
        out[i * 2 + 1] = hex[raw[i] & 0x0f];
    }
    out[sizeof(raw) * 2] = 0;
    return 0;
}

int format_time(time_t t, char out[32]) {
    struct tm tm;
    return gmtime_r(&t, &tm) && strftime(out, 32, "%Y-%m-%dT%H:%M:%SZ", &tm) ? 0 : -1;
}

int parse_time(const char *s, time_t *out) {
    struct tm tm = {0};
    char *end = strptime(s, "%Y-%m-%dT%H:%M:%SZ", &tm);
    if (!end || *end) return -1;
    time_t t = timegm(&tm);
    char roundtrip[32];
    if (t < 0 || format_time(t, roundtrip) || strcmp(roundtrip, s)) return -1;
    *out = t;
    return 0;
}

static bool needs_quoting(const char *arg) {
    if (!*arg) return true;
    for (const unsigned char *p = (const unsigned char *)arg; *p; ++p)
        if (*p <= 32 || *p == 127 || *p == '"' || *p == '\\' || *p == '\'') return true;
    return false;
}

static size_t escape_byte(unsigned char c, char out[7]) {
    if (c == '"' || c == '\\') { out[0] = '\\'; out[1] = (char)c; return 2; }
    if (c < 32 || c == 127) return (size_t)snprintf(out, 7, "\\u%04x", (unsigned)c);
    out[0] = (char)c;
    return 1;
}

void print_arg(FILE *out, const char *arg) {
    if (!needs_quoting(arg)) { fputs(arg, out); return; }
    fputc('"', out);
    for (const unsigned char *p = (const unsigned char *)arg; *p; ++p) {
        char escaped[7];
        fwrite(escaped, 1, escape_byte(*p, escaped), out);
    }
    fputc('"', out);
}

static size_t utf8_next(const unsigned char *p, uint32_t *cp, bool *valid) {
    unsigned char c = p[0];
    *valid = true;
    if (c < 0x80) { *cp = c; return 1; }
    if ((c & 0xE0) == 0xC0 && (p[1] & 0xC0) == 0x80) {
        uint32_t v = ((uint32_t)(c & 0x1F) << 6) | (uint32_t)(p[1] & 0x3F);
        if (v >= 0x80) { *cp = v; return 2; }
    } else if ((c & 0xF0) == 0xE0 && (p[1] & 0xC0) == 0x80 && (p[2] & 0xC0) == 0x80) {
        uint32_t v = ((uint32_t)(c & 0x0F) << 12) | ((uint32_t)(p[1] & 0x3F) << 6) | (uint32_t)(p[2] & 0x3F);
        if (v >= 0x800 && !(v >= 0xD800 && v <= 0xDFFF)) { *cp = v; return 3; }
    } else if ((c & 0xF8) == 0xF0 && (p[1] & 0xC0) == 0x80 && (p[2] & 0xC0) == 0x80 && (p[3] & 0xC0) == 0x80) {
        uint32_t v = ((uint32_t)(c & 0x07) << 18) | ((uint32_t)(p[1] & 0x3F) << 12) |
                     ((uint32_t)(p[2] & 0x3F) << 6) | (uint32_t)(p[3] & 0x3F);
        if (v >= 0x10000 && v <= 0x10FFFF) { *cp = v; return 4; }
    }
    *valid = false;
    *cp = c;
    return 1;
}

static size_t codepoint_width(uint32_t cp, bool valid) {
    if (!valid || cp < 0x80) return 1;
    static bool locale_ready = false;
    if (!locale_ready) {
        if (!setlocale(LC_CTYPE, "C.UTF-8") && !setlocale(LC_CTYPE, "UTF-8"))
            (void)setlocale(LC_CTYPE, "");
        locale_ready = true;
    }
    int w = wcwidth((wchar_t)cp);
    return w < 0 ? 1 : (size_t)w;
}

typedef struct {
    char *buf;
    size_t len, cap, cols, max_cols, fit_len;
    bool overflow, oom;
} TruncBuf;

static void trunc_push(TruncBuf *t, const char *bytes, size_t n, size_t w) {
    if (t->overflow || t->oom) return;
    if (t->cols + w > t->max_cols) { t->overflow = true; return; }
    if (n > t->cap - t->len) {
        size_t next = t->cap ? t->cap : 128;
        while (next - t->len < n) {
            if (next > SIZE_MAX / 2) { t->oom = true; return; }
            next *= 2;
        }
        char *grown = realloc(t->buf, next);
        if (!grown) { t->oom = true; return; }
        t->buf = grown;
        t->cap = next;
    }
    memcpy(t->buf + t->len, bytes, n);
    t->len += n;
    t->cols += w;
    if (t->cols <= t->max_cols - 3) t->fit_len = t->len;
}

static void trunc_arg(TruncBuf *t, const char *arg) {
    bool quote = needs_quoting(arg);
    if (quote) trunc_push(t, "\"", 1, 1);
    for (const unsigned char *p = (const unsigned char *)arg; *p && !t->overflow && !t->oom; ) {
        if (quote && (*p == '"' || *p == '\\' || *p < 32 || *p == 127)) {
            char escaped[7];
            size_t len = escape_byte(*p, escaped);
            for (size_t i = 0; i < len && !t->overflow && !t->oom; ++i)
                trunc_push(t, escaped + i, 1, 1);
            p++;
        } else {
            uint32_t cp = 0;
            bool valid = false;
            size_t len = utf8_next(p, &cp, &valid);
            trunc_push(t, (const char *)p, len, codepoint_width(cp, valid));
            p += len;
        }
    }
    if (quote) trunc_push(t, "\"", 1, 1);
}

void print_command(FILE *out, const char *const *argv, size_t argc, size_t max_cols) {
    if (max_cols < 3) {
        for (size_t i = 0; i < argc; ++i) {
            if (i) fputc(' ', out);
            print_arg(out, argv[i]);
        }
        return;
    }
    TruncBuf t = {.max_cols = max_cols};
    for (size_t i = 0; i < argc && !t.overflow && !t.oom; ++i) {
        if (i) trunc_push(&t, " ", 1, 1);
        trunc_arg(&t, argv[i]);
    }
    if (t.oom) {
        free(t.buf);
        print_command(out, argv, argc, 0);
        return;
    }
    if (t.overflow) {
        if (t.fit_len) fwrite(t.buf, 1, t.fit_len, out);
        fputs("...", out);
    } else if (t.len) {
        fwrite(t.buf, 1, t.len, out);
    }
    free(t.buf);
}

void format_arg(const char *arg, char *out, size_t size) {
    if (!size) return;
    if (!needs_quoting(arg)) { snprintf(out, size, "%s", arg); return; }
    if (size < 3) { out[0] = 0; return; }
    size_t used = 0;
    out[used++] = '"';
    for (const unsigned char *p = (const unsigned char *)arg; *p; ++p) {
        char escaped[7];
        size_t len = escape_byte(*p, escaped);
        if (used + len + 2 > size) break; /* Reserve room for closing '"' and NUL. */
        memcpy(out + used, escaped, len);
        used += len;
    }
    out[used++] = '"';
    out[used] = 0;
}

int64_t monotonic_ms(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts)) return -1;
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

void record_free(Record *r) {
    free(r->name);
    free(r->cwd);
    for (size_t i = 0; i < r->argc; ++i) free(r->argv[i]);
    free(r->argv);
    memset(r, 0, sizeof(*r));
}
