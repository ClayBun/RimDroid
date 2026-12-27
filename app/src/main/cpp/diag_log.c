/*
 * diag_log.c — Unified native diagnostic logger for RimDroid.
 *
 * Shared by all RimDroid native libraries through libdiaglog.so:
 *   - canonical line format: ts | LVL | sid=... | MODULE | pid=... tid=... | message
 *   - credentials/tokens/emails redacted before anything is written
 *   - bounded lock-free queue + low-priority writer thread (no caller-thread I/O)
 *   - size/count rotation (4 MB x 5 files) and async-signal-safe crash capture
 *
 * Every failure is swallowed: logging must never take the game or app down.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "diag_log.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#ifdef __linux__
#include <sys/syscall.h>
#endif
#if defined(__aarch64__) && defined(__linux__)
#include <ucontext.h>
#endif

#ifndef RD_DIAG_MAX_BYTES
#define RD_DIAG_MAX_BYTES (4u * 1024u * 1024u)
#endif
#ifndef RD_DIAG_MAX_FILES
#define RD_DIAG_MAX_FILES 5
#endif

#define RD_DIAG_QUEUE_SLOTS 64u
#define RD_DIAG_LINE_MAX 1024u
#define RD_DIAG_QUEUE_MASK (RD_DIAG_QUEUE_SLOTS - 1u)

typedef struct {
    volatile unsigned seq;
    unsigned len;
    char data[RD_DIAG_LINE_MAX];
} RdDiagSlot;

static RdDiagSlot g_diag_q[RD_DIAG_QUEUE_SLOTS];
static volatile unsigned g_diag_enq_pos;
static volatile unsigned g_diag_deq_pos;
static volatile unsigned g_diag_dropped;
static volatile int g_diag_async_ok = 1;
static volatile long g_diag_writer_pid;

static pthread_mutex_t g_diag_cfg_mu = PTHREAD_MUTEX_INITIALIZER;
static volatile int g_diag_cfg_init;
/* Double-buffered config behind a seqlock: reload writes the inactive slot
 * and flips g_diag_cfg_active between two sequence bumps, readers copy the
 * active slot and retry if the sequence moved. The previous code rewrote the
 * path/sid buffers in place while the writer thread and the crash handler
 * read them unsynchronised, so a reload could hand out a torn path. The
 * seqlock copy is also what the signal handler uses (bounded retries, no
 * mutex, no allocation). */
typedef struct {
    char path[512];
    char crash_path[512];
    char sid[64];
    int has_path;
    int has_crash_path;
    int verbose;
} RdDiagCfg;
static RdDiagCfg g_diag_cfg[2] = { { "", "", "unknown", 0, 0, 0 }, { "", "", "unknown", 0, 0, 0 } };
static volatile int g_diag_cfg_active;
static volatile unsigned g_diag_cfg_seq;
static volatile long long g_diag_last_reload_ms;

static const char* g_diag_handler_module = "NATIVE";
static char g_diag_handler_mod_buf[48] = "NATIVE";
static struct sigaction g_diag_prev_sa[32];
static unsigned char g_diag_altstack[65536];

static long rd_diag_tid(void) {
#if defined(__linux__) && defined(SYS_gettid)
    return (long)syscall(SYS_gettid);
#else
    return (long)getpid();
#endif
}

/* ---- configuration ------------------------------------------------------------------------- */

static long long rd_diag_now_ms(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
    return (long long)ts.tv_sec * 1000LL + ts.tv_nsec / 1000000LL;
}

/* Caller holds g_diag_cfg_mu. */
static void rd_diag_load_config_locked(void) {
    const char* p = getenv("RIMDROID_DIAG_LOG");
    const char* cp = getenv("RIMDROID_DIAG_CRASH_LOG");
    const char* sid = getenv("RIMDROID_DIAG_SESSION");
    const char* v = getenv("RIMDROID_DIAG_VERBOSE");
    int next = __atomic_load_n(&g_diag_cfg_active, __ATOMIC_RELAXED) ^ 1;
    RdDiagCfg* c = &g_diag_cfg[next];
    c->has_path = (p && p[0]) ? 1 : 0;
    c->has_crash_path = (cp && cp[0]) ? 1 : 0;
    snprintf(c->path, sizeof(c->path), "%s", c->has_path ? p : "");
    snprintf(c->crash_path, sizeof(c->crash_path), "%s", c->has_crash_path ? cp : "");
    snprintf(c->sid, sizeof(c->sid), "%s", (sid && sid[0]) ? sid : "unknown");
    c->verbose = (v && (v[0] == '1' || v[0] == 't' || v[0] == 'T')) ? 1 : 0;
    __atomic_add_fetch(&g_diag_cfg_seq, 1, __ATOMIC_ACQ_REL);   /* odd: publishing */
    __atomic_store_n(&g_diag_cfg_active, next, __ATOMIC_RELEASE);
    __atomic_add_fetch(&g_diag_cfg_seq, 1, __ATOMIC_ACQ_REL);   /* even: stable */
    __atomic_store_n(&g_diag_last_reload_ms, rd_diag_now_ms(), __ATOMIC_RELAXED);
}

/* Copy the active config. Bounded retries so the crash handler can use it;
 * returns 0 only if a reload kept racing for the whole retry budget. */
static int rd_diag_snapshot_cfg(RdDiagCfg* out) {
    for (int i = 0; i < 10000; i++) {
        unsigned s1 = __atomic_load_n(&g_diag_cfg_seq, __ATOMIC_ACQUIRE);
        if (s1 & 1u) continue;
        int active = __atomic_load_n(&g_diag_cfg_active, __ATOMIC_ACQUIRE);
        *out = g_diag_cfg[active];
        unsigned s2 = __atomic_load_n(&g_diag_cfg_seq, __ATOMIC_ACQUIRE);
        if (s1 == s2) return 1;
    }
    return 0;
}

static void rd_diag_init_cfg(void) {
    if (__atomic_load_n(&g_diag_cfg_init, __ATOMIC_ACQUIRE)) return;
    pthread_mutex_lock(&g_diag_cfg_mu);
    if (!g_diag_cfg_init) {
        rd_diag_load_config_locked();
        __atomic_store_n(&g_diag_cfg_init, 1, __ATOMIC_RELEASE);
    }
    pthread_mutex_unlock(&g_diag_cfg_mu);
}

void rd_diag_reload_config(void) {
    pthread_mutex_lock(&g_diag_cfg_mu);
    rd_diag_load_config_locked();
    __atomic_store_n(&g_diag_cfg_init, 1, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&g_diag_cfg_mu);
}

int rd_diag_is_verbose(void) {
    rd_diag_init_cfg();
    RdDiagCfg cfg;
    return rd_diag_snapshot_cfg(&cfg) ? cfg.verbose : 0;
}

/* ---- redaction (stack-only, never logs credentials/tokens/emails) ---------------------------- */

static int rd_diag_fold(int c) {
    return (c >= 'A' && c <= 'Z') ? c + ('a' - 'A') : c;
}

static int rd_diag_word_char(unsigned char c) {
    return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') ||
           (c >= 'a' && c <= 'z') || c == '_';
}

static int rd_diag_key_char(unsigned char c) {
    return rd_diag_word_char(c) || c == '-' || c == '.';
}

static int rd_diag_email_char(unsigned char c) {
    return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') ||
           (c >= 'a' && c <= 'z') || c == '.' || c == '_' || c == '%' ||
           c == '+' || c == '-' || c == '@';
}

static int rd_diag_ci_prefix(const char* s, size_t n, const char* word) {
    size_t i = 0;
    while (word[i]) {
        if (i >= n || rd_diag_fold((unsigned char)s[i]) != word[i]) return 0;
        i++;
    }
    return 1;
}

static int rd_diag_ci_contains(const char* s, size_t n, const char* needle) {
    size_t m = strlen(needle);
    if (m == 0 || m > n) return 0;
    for (size_t i = 0; i + m <= n; i++) {
        if (rd_diag_ci_prefix(s + i, n - i, needle)) return 1;
    }
    return 0;
}

static int rd_diag_key_sensitive(const char* key, size_t n) {
    static const char* const words[] = {
        "password", "passwd", "pwd", "secret", "token", "apikey", "api_key",
        "authorization", "auth", "bearer", "cookie", "session_key", "sessionkey",
        "private_key", "privatekey", "access_key", "accesskey", "credential",
        "sentry_key", "sentrykey"
    };
    for (size_t i = 0; i < sizeof(words) / sizeof(words[0]); i++) {
        if (rd_diag_ci_contains(key, n, words[i])) return 1;
    }
    return 0;
}

static size_t rd_diag_mask_value(char* s, size_t n, size_t k) {
    if (k >= n) return k;
    if (s[k] == '"' || s[k] == '\'') {
        char q = s[k];
        size_t m = k + 1;
        while (m < n && s[m] != q) { s[m] = '*'; m++; }
        return m < n ? m + 1 : m;
    }
    size_t m = k;
    while (m < n && s[m] != ' ' && s[m] != '\t' && s[m] != ',' &&
           s[m] != ';' && s[m] != '&' && s[m] != ']' && s[m] != '}') {
        s[m] = '*';
        m++;
    }
    return m;
}

static void rd_diag_redact(char* s) {
    if (!s) return;
    size_t n = strlen(s);

    /* Bearer/Basic credentials */
    for (size_t i = 0; i + 6 < n; i++) {
        if (i > 0 && rd_diag_word_char((unsigned char)s[i - 1])) continue;
        size_t wlen = 0;
        if (rd_diag_ci_prefix(s + i, n - i, "bearer")) wlen = 6;
        else if (rd_diag_ci_prefix(s + i, n - i, "basic")) wlen = 5;
        if (wlen == 0) continue;
        size_t j = i + wlen;
        if (j >= n || (s[j] != ' ' && s[j] != '\t')) continue;
        while (j < n && (s[j] == ' ' || s[j] == '\t')) j++;
        if (j < n) {
            size_t end = rd_diag_mask_value(s, n, j);
            i = end;
        }
    }

    /* key=value / key: value secrets */
    {
        size_t i = 0;
        while (i < n) {
            if (rd_diag_key_char((unsigned char)s[i]) &&
                !(s[i] >= '0' && s[i] <= '9') &&
                (i == 0 || !rd_diag_key_char((unsigned char)s[i - 1]))) {
                size_t ks = i;
                while (i < n && rd_diag_key_char((unsigned char)s[i])) i++;
                size_t ke = i;
                size_t j = ke;
                if (j < n && (s[j] == '"' || s[j] == '\'')) j++;
                while (j < n && (s[j] == ' ' || s[j] == '\t')) j++;
                if (j < n && (s[j] == '=' || s[j] == ':')) {
                    size_t k = j + 1;
                    while (k < n && (s[k] == ' ' || s[k] == '\t')) k++;
                    if (rd_diag_key_sensitive(s + ks, ke - ks)) {
                        size_t end = rd_diag_mask_value(s, n, k);
                        i = end;
                    }
                }
                continue;
            }
            i++;
        }
    }

    /* email addresses */
    for (size_t i = 0; i < n; i++) {
        if (s[i] != '@') continue;
        size_t left = i;
        while (left > 0 && rd_diag_email_char((unsigned char)s[left - 1])) left--;
        size_t right = i + 1;
        while (right < n && rd_diag_email_char((unsigned char)s[right])) right++;
        int dot = 0;
        for (size_t k = i + 1; k < right; k++) if (s[k] == '.') dot = 1;
        if (left < i && dot && right > i + 1) {
            for (size_t k = left; k < right; k++) s[k] = '*';
            i = right;
        }
    }
}

/* ---- formatting / writing ------------------------------------------------------------------- */

static void rd_diag_format_ts(char* out, size_t cap) {
    struct timespec ts;
    if (clock_gettime(CLOCK_REALTIME, &ts) != 0) {
        snprintf(out, cap, "1970-01-01T00:00:00.000Z");
        return;
    }
    struct tm tm_utc;
    if (!gmtime_r(&ts.tv_sec, &tm_utc)) {
        snprintf(out, cap, "1970-01-01T00:00:00.000Z");
        return;
    }
    int n = (int)strftime(out, cap, "%Y-%m-%dT%H:%M:%S", &tm_utc);
    if (n > 0 && (size_t)n + 6 < cap) {
        snprintf(out + n, cap - (size_t)n, ".%03ldZ", ts.tv_nsec / 1000000L);
    }
}

static void rd_diag_safe_module(char* out, size_t cap, const char* module) {
    if (!module || !module[0]) module = "NATIVE";
    size_t n = 0;
    for (const char* p = module; *p && n + 1 < cap; p++) {
        unsigned char c = (unsigned char)*p;
        if ((c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') ||
            (c >= 'a' && c <= 'z') || c == '_' || c == '-' || c == '.') {
            out[n++] = (char)c;
        } else {
            out[n++] = '_';
        }
    }
    if (n == 0 && cap > 1) out[n++] = 'X';
    out[n] = '\0';
}

static size_t rd_diag_build_line(char* out, size_t cap, char level,
                                 const char* module, const char* msg, const char* sid) {
    char ts[40];
    char mod[48];
    rd_diag_format_ts(ts, sizeof(ts));
    rd_diag_safe_module(mod, sizeof(mod), module);
    int n = snprintf(out, cap, "%s | %c | sid=%s | %s | pid=%ld tid=%ld | %s",
                     ts, level, (sid && sid[0]) ? sid : "unknown",
                     mod, (long)getpid(), rd_diag_tid(), msg ? msg : "");
    if (n < 0) n = 0;
    size_t len = (size_t)n;
    if (len >= cap) len = cap - 1;
    for (size_t i = 0; i < len; i++) {
        if (out[i] == '\r' || out[i] == '\n') out[i] = ' ';
    }
    rd_diag_redact(out);
    if (len > cap - 2) len = cap - 2;
    if (len > 0) out[len++] = '\n';
    out[len] = '\0';
    return len;
}

static void rd_diag_rotate_path(const char* path) {
    size_t plen = strlen(path);
    if (plen < 5 || plen > 460 || strcmp(path + plen - 4, ".log") != 0) return;
    char base[480];
    size_t blen = plen - 4;
    memcpy(base, path, blen);
    base[blen] = '\0';
    char src[512], dst[512];
    for (int i = RD_DIAG_MAX_FILES - 1; i >= 1; i--) {
        if (i == 1) snprintf(src, sizeof(src), "%s", path);
        else snprintf(src, sizeof(src), "%s.%d.log", base, i - 1);
        snprintf(dst, sizeof(dst), "%s.%d.log", base, i);
        unlink(dst);
        rename(src, dst);
    }
}

static void rd_diag_write_bytes(int fd, const char* data, size_t len) {
    size_t off = 0;
    while (off < len) {
        ssize_t w = write(fd, data + off, len - off);
        if (w > 0) {
            off += (size_t)w;
        } else if (w < 0 && errno == EINTR) {
            continue;
        } else {
            break;
        }
    }
}

/* Cross-writer rotation lock: rimdroid_diag.lock beside the log, held with
 * flock() around size-check + rotate + append. Java takes the same flock via
 * JNI into this library (FileChannel locks are fcntl/POSIX: per-process, so
 * they would not exclude the native/.NET writers in the same process, and
 * flock and fcntl locks do not interact on Linux), .NET via FileShare.None
 * (flock on Unix). Bounded retries: if the lock cannot be taken, the batch
 * is appended without rotating rather than blocking the caller. The crash
 * path (allow_rotate == 0) stays lock-free O_APPEND for signal safety. */
static int rd_diag_try_lock_file(const char* log_path) {
    size_t plen = strlen(log_path);
    if (plen < 5 || plen > 500 || strcmp(log_path + plen - 4, ".log") != 0) return -1;
    char lock_path[512];
    size_t blen = plen - 4;
    memcpy(lock_path, log_path, blen);
    memcpy(lock_path + blen, ".lock", 6);   /* includes the NUL */
    int fd = open(lock_path, O_WRONLY | O_CREAT | O_CLOEXEC, 0600);
    if (fd < 0) return -1;
    for (int i = 0; i < 50; i++) {
        if (flock(fd, LOCK_EX | LOCK_NB) == 0) return fd;
        if (errno != EWOULDBLOCK && errno != EAGAIN) break;
        usleep(2000);   /* at most ~100 ms, on a writer thread */
    }
    close(fd);
    return -1;
}

static void rd_diag_write_record(const char* path, const char* line, size_t len, int allow_rotate) {
    if (!path || !path[0] || !line || len == 0) return;
    int saved_errno = errno;
    int lock_fd = allow_rotate ? rd_diag_try_lock_file(path) : -1;
    if (allow_rotate && lock_fd >= 0) {
        struct stat st;
        if (stat(path, &st) == 0 && st.st_size >= 0 &&
            (unsigned long long)st.st_size + (unsigned long long)len > (unsigned long long)RD_DIAG_MAX_BYTES) {
            rd_diag_rotate_path(path);
        }
    }
    int fd = open(path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
    if (fd >= 0) {
        rd_diag_write_bytes(fd, line, len);
        close(fd);
    }
    if (lock_fd >= 0) {
        flock(lock_fd, LOCK_UN);
        close(lock_fd);
    }
    errno = saved_errno;
}

/* ---- async writer thread / lock-free queue --------------------------------------------------- */

static void rd_diag_reset_queue(void) {
    __atomic_store_n(&g_diag_enq_pos, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&g_diag_deq_pos, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&g_diag_dropped, 0, __ATOMIC_RELAXED);
    for (unsigned i = 0; i < RD_DIAG_QUEUE_SLOTS; i++) {
        __atomic_store_n(&g_diag_q[i].seq, i, __ATOMIC_RELAXED);
        g_diag_q[i].len = 0;
    }
}

static int rd_diag_enqueue(const char* line, unsigned len) {
    if (len >= RD_DIAG_LINE_MAX) len = RD_DIAG_LINE_MAX - 1;
    unsigned pos = __atomic_load_n(&g_diag_enq_pos, __ATOMIC_RELAXED);
    for (;;) {
        RdDiagSlot* slot = &g_diag_q[pos & RD_DIAG_QUEUE_MASK];
        unsigned seq = __atomic_load_n(&slot->seq, __ATOMIC_ACQUIRE);
        if (seq == pos) {
            unsigned expected = pos;
            if (__atomic_compare_exchange_n(&g_diag_enq_pos, &expected, pos + 1, 0,
                                            __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
                memcpy(slot->data, line, len);
                slot->len = len;
                __atomic_store_n(&slot->seq, pos + 1, __ATOMIC_RELEASE);
                return 1;
            }
            pos = expected;
        } else if ((int)(seq - pos) < 0) {
            return 0;   /* full: caller counts the drop instead of blocking */
        } else {
            pos = __atomic_load_n(&g_diag_enq_pos, __ATOMIC_RELAXED);
        }
    }
}

static int rd_diag_dequeue(char* out, unsigned* out_len) {
    unsigned pos = __atomic_load_n(&g_diag_deq_pos, __ATOMIC_RELAXED);
    RdDiagSlot* slot = &g_diag_q[pos & RD_DIAG_QUEUE_MASK];
    if (__atomic_load_n(&slot->seq, __ATOMIC_ACQUIRE) != pos + 1) return 0;
    unsigned len = slot->len;
    if (len > 0) memcpy(out, slot->data, len);
    __atomic_store_n(&slot->seq, pos + RD_DIAG_QUEUE_SLOTS, __ATOMIC_RELEASE);
    __atomic_store_n(&g_diag_deq_pos, pos + 1, __ATOMIC_RELAXED);
    *out_len = len;
    return 1;
}

static void* rd_diag_writer_main(void* arg) {
    (void)arg;
    char line[RD_DIAG_LINE_MAX];
    for (;;) {
        int did_work = 0;
        RdDiagCfg cfg;
        const char* path = rd_diag_snapshot_cfg(&cfg) && cfg.has_path ? cfg.path : NULL;
        unsigned dropped = __atomic_exchange_n(&g_diag_dropped, 0, __ATOMIC_ACQ_REL);
        if (dropped > 0 && path) {
            char warn[192];
            snprintf(warn, sizeof(warn),
                     "dropped %u queued diagnostic line(s) (backpressure)", dropped);
            size_t wlen = rd_diag_build_line(line, sizeof(line), 'W', "DIAG", warn, cfg.sid);
            rd_diag_write_record(path, line, wlen, 1);
            did_work = 1;
        }
        unsigned len = 0;
        while (rd_diag_dequeue(line, &len)) {
            if (len > 0 && path) rd_diag_write_record(path, line, len, 1);
            did_work = 1;
        }
        if (!did_work) usleep(5000);
    }
    return NULL;
}

static void rd_diag_ensure_writer(void) {
    long pid = (long)getpid();
    if (__atomic_load_n(&g_diag_writer_pid, __ATOMIC_ACQUIRE) == pid) return;
    pthread_mutex_lock(&g_diag_cfg_mu);
    if (__atomic_load_n(&g_diag_writer_pid, __ATOMIC_RELAXED) != pid) {
        rd_diag_reset_queue();
        __atomic_store_n(&g_diag_async_ok, 1, __ATOMIC_RELEASE);
        pthread_t t;
        if (pthread_create(&t, NULL, rd_diag_writer_main, NULL) == 0) {
            pthread_detach(t);
            __atomic_store_n(&g_diag_writer_pid, pid, __ATOMIC_RELEASE);
        } else {
            __atomic_store_n(&g_diag_async_ok, 0, __ATOMIC_RELEASE);
            __atomic_store_n(&g_diag_writer_pid, pid, __ATOMIC_RELEASE);
        }
    }
    pthread_mutex_unlock(&g_diag_cfg_mu);
}

/* After fork(), inherited writer thread is gone; reset queue/mutex and let the next log restart it. */
static void rd_diag_atfork_child(void) {
    pthread_mutex_init(&g_diag_cfg_mu, NULL);
    __atomic_store_n(&g_diag_writer_pid, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&g_diag_async_ok, 1, __ATOMIC_RELAXED);
    rd_diag_reset_queue();
}

__attribute__((constructor))
static void rd_diag_constructor(void) {
    pthread_atfork(NULL, NULL, rd_diag_atfork_child);
}

/* ---- public logging API ---------------------------------------------------------------------- */

void rd_diag_log(char level, const char* module, const char* fmt, ...) {
    rd_diag_init_cfg();
    RdDiagCfg cfg;
    if (!rd_diag_snapshot_cfg(&cfg)) return;
    if (!cfg.has_path) {
        /* A library may log before Java exports the diag env; retry the env
         * read at most once a second instead of staying silent for the whole
         * process lifetime. */
        long long now = rd_diag_now_ms();
        long long last = __atomic_load_n(&g_diag_last_reload_ms, __ATOMIC_RELAXED);
        if (now - last < 1000) return;
        if (!__atomic_compare_exchange_n(&g_diag_last_reload_ms, &last, now, 0,
                                         __ATOMIC_RELAXED, __ATOMIC_RELAXED)) return;
        rd_diag_reload_config();
        if (!rd_diag_snapshot_cfg(&cfg) || !cfg.has_path) return;
    }
    if ((level == 'D' || level == 'V') && !cfg.verbose) return;

    char msg[768];
    if (fmt) {
        va_list ap;
        va_start(ap, fmt);
        int m = vsnprintf(msg, sizeof(msg), fmt, ap);
        va_end(ap);
        if (m < 0) msg[0] = '\0';
    } else {
        msg[0] = '\0';
    }

    char line[RD_DIAG_LINE_MAX];
    size_t len = rd_diag_build_line(line, sizeof(line), level, module, msg, cfg.sid);

    rd_diag_ensure_writer();
    if (!__atomic_load_n(&g_diag_async_ok, __ATOMIC_ACQUIRE)) {
        rd_diag_write_record(cfg.path, line, len, 1);
        return;
    }
    if (!rd_diag_enqueue(line, (unsigned)len)) {
        __atomic_add_fetch(&g_diag_dropped, 1, __ATOMIC_RELAXED);
    }
}

/* ---- async-signal-safe crash capture --------------------------------------------------------- */

static size_t rd_diag_append_str(char* buf, size_t pos, size_t cap, const char* s) {
    if (!s) return pos;
    while (*s && pos + 1 < cap) buf[pos++] = *s++;
    return pos;
}

static size_t rd_diag_append_u64_dec(char* buf, size_t pos, size_t cap, uint64_t v) {
    char tmp[24];
    int len = 0;
    if (v == 0) tmp[len++] = '0';
    else while (v && len < 24) { tmp[len++] = (char)('0' + (v % 10u)); v /= 10u; }
    while (len > 0 && pos + 1 < cap) buf[pos++] = tmp[--len];
    return pos;
}

static size_t rd_diag_append_i64_dec(char* buf, size_t pos, size_t cap, int64_t v) {
    if (v < 0) {
        if (pos + 1 < cap) buf[pos++] = '-';
        return rd_diag_append_u64_dec(buf, pos, cap, (uint64_t)(-(v + 1)) + 1u);
    }
    return rd_diag_append_u64_dec(buf, pos, cap, (uint64_t)v);
}

static size_t rd_diag_append_fixed(char* buf, size_t pos, size_t cap, unsigned v, int width) {
    char tmp[16];
    int len = 0;
    if (v == 0) tmp[len++] = '0';
    while (v && len < 15) { tmp[len++] = (char)('0' + (v % 10u)); v /= 10u; }
    while (len < width && len < 15) tmp[len++] = '0';
    while (len > 0 && pos + 1 < cap) buf[pos++] = tmp[--len];
    return pos;
}

static size_t rd_diag_append_u64_hex(char* buf, size_t pos, size_t cap, uint64_t v) {
    static const char hex[] = "0123456789abcdef";
    pos = rd_diag_append_str(buf, pos, cap, "0x");
    char tmp[16];
    int len = 0;
    if (v == 0) tmp[len++] = '0';
    else while (v && len < 16) { tmp[len++] = hex[v & 0xf]; v >>= 4; }
    while (len > 0 && pos + 1 < cap) buf[pos++] = tmp[--len];
    return pos;
}

static size_t rd_diag_append_ts_signal(char* buf, size_t pos, size_t cap) {
    struct timespec ts;
    if (clock_gettime(CLOCK_REALTIME, &ts) != 0) {
        return rd_diag_append_str(buf, pos, cap, "1970-01-01T00:00:00.000Z");
    }
    long long secs = (long long)ts.tv_sec;
    long long days = secs / 86400;
    long long sod = secs % 86400;
    if (sod < 0) { sod += 86400; days--; }
    long long z = days + 719468;
    long long era = (z >= 0 ? z : z - 146096) / 146097;
    unsigned doe = (unsigned)(z - era * 146097);
    unsigned yoe = (doe - doe / 1460u + doe / 36524u - doe / 146096u) / 365u;
    int year = (int)yoe + (int)(era * 400);
    unsigned doy = doe - (365u * yoe + yoe / 4u - yoe / 100u);
    unsigned mp = (5u * doy + 2u) / 153u;
    unsigned day = doy - (153u * mp + 2u) / 5u + 1u;
    unsigned month = mp < 10u ? mp + 3u : mp - 9u;
    if (month <= 2u) year++;
    unsigned hour = (unsigned)(sod / 3600);
    unsigned min = (unsigned)((sod % 3600) / 60);
    unsigned sec = (unsigned)(sod % 60);
    unsigned ms = (unsigned)(ts.tv_nsec / 1000000L);

    pos = rd_diag_append_fixed(buf, pos, cap, (unsigned)year, 4);
    pos = rd_diag_append_str(buf, pos, cap, "-");
    pos = rd_diag_append_fixed(buf, pos, cap, month, 2);
    pos = rd_diag_append_str(buf, pos, cap, "-");
    pos = rd_diag_append_fixed(buf, pos, cap, day, 2);
    pos = rd_diag_append_str(buf, pos, cap, "T");
    pos = rd_diag_append_fixed(buf, pos, cap, hour, 2);
    pos = rd_diag_append_str(buf, pos, cap, ":");
    pos = rd_diag_append_fixed(buf, pos, cap, min, 2);
    pos = rd_diag_append_str(buf, pos, cap, ":");
    pos = rd_diag_append_fixed(buf, pos, cap, sec, 2);
    pos = rd_diag_append_str(buf, pos, cap, ".");
    pos = rd_diag_append_fixed(buf, pos, cap, ms, 3);
    pos = rd_diag_append_str(buf, pos, cap, "Z");
    return pos;
}

static const char* rd_diag_sig_name(int sig) {
    switch (sig) {
        case SIGABRT: return "SIGABRT";
        case SIGBUS:  return "SIGBUS";
        case SIGFPE:  return "SIGFPE";
        case SIGILL:  return "SIGILL";
        case SIGSEGV: return "SIGSEGV";
        case SIGTRAP: return "SIGTRAP";
        default:      return "SIGNAL";
    }
}

static void rd_diag_emit_crash(const char* module, int sig, int code,
                               uint64_t addr, uint64_t pc, uint64_t lr, uint64_t sp) {
    RdDiagCfg cfg;
    if (!rd_diag_snapshot_cfg(&cfg)) return;
    const char* path = cfg.has_path ? cfg.path : NULL;
    const char* crash_path = cfg.has_crash_path ? cfg.crash_path : NULL;
    if (!path && !crash_path) return;

    char line[768];
    char mod[48];
    rd_diag_safe_module(mod, sizeof(mod), module);
    size_t pos = 0;
    pos = rd_diag_append_ts_signal(line, pos, sizeof(line));
    pos = rd_diag_append_str(line, pos, sizeof(line), " | F | sid=");
    pos = rd_diag_append_str(line, pos, sizeof(line), cfg.sid[0] ? cfg.sid : "unknown");
    pos = rd_diag_append_str(line, pos, sizeof(line), " | ");
    pos = rd_diag_append_str(line, pos, sizeof(line), mod);
    pos = rd_diag_append_str(line, pos, sizeof(line), " | pid=");
    pos = rd_diag_append_i64_dec(line, pos, sizeof(line), (int64_t)getpid());
    pos = rd_diag_append_str(line, pos, sizeof(line), " tid=");
    pos = rd_diag_append_i64_dec(line, pos, sizeof(line), (int64_t)rd_diag_tid());
    pos = rd_diag_append_str(line, pos, sizeof(line), " | NATIVE_CRASH sig=");
    pos = rd_diag_append_str(line, pos, sizeof(line), rd_diag_sig_name(sig));
    pos = rd_diag_append_str(line, pos, sizeof(line), "(");
    pos = rd_diag_append_i64_dec(line, pos, sizeof(line), (int64_t)sig);
    pos = rd_diag_append_str(line, pos, sizeof(line), ") code=");
    pos = rd_diag_append_i64_dec(line, pos, sizeof(line), (int64_t)code);
    pos = rd_diag_append_str(line, pos, sizeof(line), " addr=");
    pos = rd_diag_append_u64_hex(line, pos, sizeof(line), addr);
    if (pc) {
        pos = rd_diag_append_str(line, pos, sizeof(line), " pc=");
        pos = rd_diag_append_u64_hex(line, pos, sizeof(line), pc);
    }
    if (lr) {
        pos = rd_diag_append_str(line, pos, sizeof(line), " lr=");
        pos = rd_diag_append_u64_hex(line, pos, sizeof(line), lr);
    }
    if (sp) {
        pos = rd_diag_append_str(line, pos, sizeof(line), " sp=");
        pos = rd_diag_append_u64_hex(line, pos, sizeof(line), sp);
    }
    if (pos + 1 < sizeof(line)) line[pos++] = '\n';
    line[pos] = '\0';

    rd_diag_write_record(path, line, pos, 0);
    if (crash_path && (!path || strcmp(path, crash_path) != 0)) {
        rd_diag_write_record(crash_path, line, pos, 0);
    }
}

void rd_diag_record_crash(const char* module, int sig, int code,
                          uint64_t addr, uint64_t pc, uint64_t lr, uint64_t sp) {
    if (!__atomic_load_n(&g_diag_cfg_init, __ATOMIC_ACQUIRE)) return;
    rd_diag_emit_crash(module ? module : "NATIVE", sig, code, addr, pc, lr, sp);
}

static void rd_diag_crash_handler(int sig, siginfo_t* info, void* uctx) {
    uint64_t addr = info ? (uint64_t)(uintptr_t)info->si_addr : 0;
    int code = info ? info->si_code : 0;
    uint64_t pc = 0, lr = 0, sp = 0;
#if defined(__aarch64__) && defined(__linux__)
    if (uctx) {
        ucontext_t* uc = (ucontext_t*)uctx;
        pc = (uint64_t)uc->uc_mcontext.pc;
        lr = (uint64_t)uc->uc_mcontext.regs[30];
        sp = (uint64_t)uc->uc_mcontext.sp;
    }
#else
    (void)uctx;
#endif
    rd_diag_emit_crash(g_diag_handler_module ? g_diag_handler_module : "NATIVE",
                       sig, code, addr, pc, lr, sp);

    if (sig > 0 && sig < 32) {
        struct sigaction* prev = &g_diag_prev_sa[sig];
        if ((prev->sa_flags & SA_SIGINFO) && prev->sa_sigaction &&
            prev->sa_sigaction != rd_diag_crash_handler) {
            prev->sa_sigaction(sig, info, uctx);
            return;
        }
        if (prev->sa_handler != SIG_DFL && prev->sa_handler != SIG_IGN &&
            prev->sa_handler != NULL) {
            prev->sa_handler(sig);
            return;
        }
    }
    signal(sig, SIG_DFL);
    raise(sig);
}

void rd_diag_install_crash_handler(const char* module, int include_segv) {
    rd_diag_reload_config();
    RdDiagCfg cfg;
    if (!rd_diag_snapshot_cfg(&cfg) || (!cfg.has_path && !cfg.has_crash_path)) return;
    if (module && module[0]) {
        rd_diag_safe_module(g_diag_handler_mod_buf, sizeof(g_diag_handler_mod_buf), module);
        g_diag_handler_module = g_diag_handler_mod_buf;
    }

    stack_t ss;
    ss.ss_sp = g_diag_altstack;
    ss.ss_size = sizeof(g_diag_altstack);
    ss.ss_flags = 0;
    (void)sigaltstack(&ss, NULL);

    int sigs[5] = { SIGABRT, SIGBUS, SIGFPE, SIGILL, include_segv ? SIGSEGV : 0 };
    for (int i = 0; i < 5; i++) {
        int sig = sigs[i];
        if (sig <= 0 || sig >= 32) continue;
        struct sigaction sa;
        memset(&sa, 0, sizeof(sa));
        sa.sa_sigaction = rd_diag_crash_handler;
        sigemptyset(&sa.sa_mask);
        sa.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_RESETHAND;
        (void)sigaction(sig, &sa, &g_diag_prev_sa[sig]);
    }
}

#ifdef __ANDROID__
#include <jni.h>

/* Java side of the rotation lock (DiagLog.writeLinesSync). Returns the lock
 * fd (>= 0) or -1 when another writer holds it / the lock file cannot be
 * opened; Java retries briefly, then appends without rotating. */
JNIEXPORT jint JNICALL
Java_com_rimdroid_DiagLog_nativeDiagTryLock(JNIEnv* env, jclass cls, jstring log_path) {
    (void)cls;
    if (!log_path) return -1;
    const char* path = (*env)->GetStringUTFChars(env, log_path, NULL);
    if (!path) return -1;
    int fd = -1;
    size_t plen = strlen(path);
    if (plen >= 5 && plen <= 500 && strcmp(path + plen - 4, ".log") == 0) {
        char lock_path[512];
        size_t blen = plen - 4;
        memcpy(lock_path, path, blen);
        memcpy(lock_path + blen, ".lock", 6);
        fd = open(lock_path, O_WRONLY | O_CREAT | O_CLOEXEC, 0600);
        if (fd >= 0 && flock(fd, LOCK_EX | LOCK_NB) != 0) {
            close(fd);
            fd = -1;
        }
    }
    (*env)->ReleaseStringUTFChars(env, log_path, path);
    return fd;
}

JNIEXPORT void JNICALL
Java_com_rimdroid_DiagLog_nativeDiagUnlock(JNIEnv* env, jclass cls, jint fd) {
    (void)env;
    (void)cls;
    if (fd >= 0) {
        flock(fd, LOCK_UN);
        close(fd);
    }
}
#endif /* __ANDROID__ */
