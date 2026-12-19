#include "tr_clipboard_watch.h"

#include "tr_input.h"
#include "tr_json.h"
#include "tr_proc.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

/* wl-paste --watch reports the current selection as soon as it starts; skip that one. */
#define WATCH_INITIAL_EVENT_MS 1000
/* Changes this soon after our own tr_clipboard_write() are the viewer's paste coming back. */
#define WATCH_OWN_WRITE_MS     1000
/* A watcher that dies sooner than this is treated as unsupported, and retried with backoff. */
#define WATCH_MIN_HEALTHY_MS   5000
#define WATCH_BACKOFF_MAX_MS   30000
/* tailrtc refuses data-channel messages over 256 KiB; escaped text past this is fetched. */
#define WATCH_MAX_MESSAGE      (200u * 1024u)

struct tr_clipboard_watch {
    pthread_t thread;
    atomic_bool stop;
    int wake[2];
    tr_clipboard_watch_wanted_fn wanted;
    tr_clipboard_watch_emit_fn emit;
    void *ud;
};

static const char k_rich_message[] = "{\"type\":\"clipboard-rich\"}";
static const char k_fetch_message[] = "{\"type\":\"clipboard-text\",\"fetch\":true}";

static int64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static bool line_is(const char *line, size_t len, const char *want) {
    return strlen(want) == len && memcmp(line, want, len) == 0;
}

static bool line_has_prefix(const char *line, size_t len, const char *prefix) {
    size_t n = strlen(prefix);
    return len >= n && memcmp(line, prefix, n) == 0;
}

tr_clip_watch_kind_t tr_clipboard_watch_classify(const char *types, const char **text_type) {
    static const char *const k_text_types[] = {
        "text/plain;charset=utf-8", "text/plain", "UTF8_STRING", "STRING", "TEXT", NULL,
    };
    if (text_type) *text_type = NULL;
    if (!types) return TR_CLIP_WATCH_NONE;

    bool any = false;
    int best = -1;
    for (const char *p = types; *p;) {
        const char *nl = strchr(p, '\n');
        size_t len = nl ? (size_t)(nl - p) : strlen(p);
        while (len > 0 && (p[len - 1] == '\r' || p[len - 1] == ' ')) --len;
        if (len > 0) {
            any = true;
            /* Images and copied files win over their text fallbacks, as on macOS. */
            if (line_has_prefix(p, len, "image/") || line_is(p, len, "text/uri-list") ||
                line_is(p, len, "x-special/gnome-copied-files")) {
                return TR_CLIP_WATCH_RICH;
            }
            for (int i = 0; k_text_types[i]; ++i) {
                if ((best < 0 || i < best) && line_is(p, len, k_text_types[i])) best = i;
            }
        }
        if (!nl) break;
        p = nl + 1;
    }
    if (best >= 0) {
        if (text_type) *text_type = k_text_types[best];
        return TR_CLIP_WATCH_TEXT;
    }
    return any ? TR_CLIP_WATCH_RICH : TR_CLIP_WATCH_NONE;
}

char *tr_clipboard_watch_text_message(const char *text, size_t len, size_t *out_len) {
    if (out_len) *out_len = 0;
    if (!text || len == 0 || len > TR_CLIP_WATCH_MAX_TEXT) return NULL;
    if (len <= TR_CLIP_WATCH_INLINE_TEXT) {
        tr_jb_t jb;
        tr_jb_init(&jb, len + 64);
        tr_jb_obj_begin(&jb);
        tr_jb_kv_str(&jb, "type", "clipboard-text");
        tr_jb_key(&jb, "text");
        tr_jb_strn(&jb, text, len);
        tr_jb_obj_end(&jb);
        size_t jlen = 0;
        char *json = tr_jb_take(&jb, &jlen);
        if (json && jlen <= WATCH_MAX_MESSAGE) {
            if (out_len) *out_len = jlen;
            return json;
        }
        free(json);
    }
    char *json = strdup(k_fetch_message);
    if (json && out_len) *out_len = sizeof(k_fetch_message) - 1;
    return json;
}

static void handle_change(tr_clipboard_watch_t *w) {
    if (!w->wanted(w->ud)) return;

    const char *list_argv[] = { "wl-paste", "--list-types", NULL };
    char *types = NULL;
    int code = -1;
    if (tr_proc_capture(list_argv, 1000, 8192, false, &types, NULL, &code) != 0 || code != 0) {
        free(types);
        return;
    }
    const char *text_type = NULL;
    tr_clip_watch_kind_t kind = tr_clipboard_watch_classify(types, &text_type);
    char type_buf[32] = { 0 };
    if (text_type) snprintf(type_buf, sizeof(type_buf), "%s", text_type);
    free(types);

    if (kind == TR_CLIP_WATCH_RICH) {
        w->emit(w->ud, k_rich_message, sizeof(k_rich_message) - 1);
        return;
    }
    if (kind != TR_CLIP_WATCH_TEXT) return;

    const char *read_argv[] = { "wl-paste", "--no-newline", "--type", type_buf, NULL };
    char *text = NULL;
    size_t len = 0;
    code = -1;
    /* Text over the limit fails the capture and is not sent, as on macOS. */
    if (tr_proc_capture(read_argv, 1500, TR_CLIP_WATCH_MAX_TEXT, false, &text, &len, &code) != 0 ||
        code != 0) {
        free(text);
        return;
    }
    size_t mlen = 0;
    char *msg = tr_clipboard_watch_text_message(text, len, &mlen);
    free(text);
    if (msg) w->emit(w->ud, msg, mlen);
    free(msg);
}

static pid_t spawn_watcher(int *out_fd) {
    int fds[2];
    if (pipe2(fds, O_CLOEXEC) != 0) return -1;
    pid_t pid = fork();
    if (pid < 0) {
        close(fds[0]);
        close(fds[1]);
        return -1;
    }
    if (pid == 0) {
        /* Own process group, so stopping also ends any printenv it has running. */
        setpgid(0, 0);
        int devnull = open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            dup2(devnull, STDIN_FILENO);
            dup2(devnull, STDERR_FILENO);
        }
        dup2(fds[1], STDOUT_FILENO);
        tr_proc_close_fds_from(3);
        execlp("wl-paste", "wl-paste", "--watch", "printenv", "CLIPBOARD_STATE", (char *)NULL);
        _exit(127);
    }
    setpgid(pid, pid);
    close(fds[1]);
    *out_fd = fds[0];
    return pid;
}

static void end_watcher(pid_t pid) {
    kill(-pid, SIGTERM);
    for (int i = 0; i < 50; ++i) {
        if (waitpid(pid, NULL, WNOHANG) != 0) return;
        struct timespec ts = { 0, 10 * 1000 * 1000 };
        nanosleep(&ts, NULL);
    }
    kill(-pid, SIGKILL);
    waitpid(pid, NULL, 0);
}

/* Read one state line per clipboard change until the watcher exits or we are stopped. */
static void read_events(tr_clipboard_watch_t *w, int fd, int64_t started_ms) {
    char line[64];
    size_t used = 0;
    bool skipped_initial = false;
    while (!atomic_load(&w->stop)) {
        struct pollfd pfd[2] = {
            { .fd = fd, .events = POLLIN },
            { .fd = w->wake[0], .events = POLLIN },
        };
        if (poll(pfd, 2, -1) < 0) {
            if (errno == EINTR) continue;
            return;
        }
        if (pfd[1].revents) return;
        char buf[256];
        ssize_t n = read(fd, buf, sizeof(buf));
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return;
        for (ssize_t i = 0; i < n; ++i) {
            if (buf[i] != '\n') {
                if (used < sizeof(line) - 1) line[used++] = buf[i];
                continue;
            }
            line[used] = '\0';
            used = 0;
            if (!skipped_initial) {
                skipped_initial = true;
                if (now_ms() - started_ms < WATCH_INITIAL_EVENT_MS) continue;
            }
            /* "nil"/"clear": nothing to copy; "sensitive": a password manager asked not to share. */
            if (strcmp(line, "data") != 0) continue;
            int64_t own = tr_clipboard_last_write_ms();
            if (own != 0 && now_ms() - own < WATCH_OWN_WRITE_MS) continue;
            handle_change(w);
        }
    }
}

static void wait_or_stop(tr_clipboard_watch_t *w, int ms) {
    struct pollfd pfd = { .fd = w->wake[0], .events = POLLIN };
    while (!atomic_load(&w->stop) && poll(&pfd, 1, ms) < 0 && errno == EINTR) {
    }
}

static void *watch_main(void *arg) {
    tr_clipboard_watch_t *w = (tr_clipboard_watch_t *)arg;
    int backoff_ms = 1000;
    bool warned = false;
    while (!atomic_load(&w->stop)) {
        int fd = -1;
        int64_t started = now_ms();
        pid_t pid = spawn_watcher(&fd);
        if (pid > 0) {
            read_events(w, fd, started);
            close(fd);
            end_watcher(pid);
        }
        if (atomic_load(&w->stop)) break;
        if (now_ms() - started < WATCH_MIN_HEALTHY_MS) {
            if (!warned) {
                fprintf(stderr, "[clipboard] wl-paste --watch is not running; "
                                "copies on this host will not reach the viewer\n");
                warned = true;
            }
            backoff_ms = backoff_ms * 2 > WATCH_BACKOFF_MAX_MS ? WATCH_BACKOFF_MAX_MS : backoff_ms * 2;
        } else {
            backoff_ms = 1000;
        }
        wait_or_stop(w, backoff_ms);
    }
    return NULL;
}

tr_clipboard_watch_t *tr_clipboard_watch_start(tr_clipboard_watch_wanted_fn wanted,
                                               tr_clipboard_watch_emit_fn emit, void *ud) {
    if (!wanted || !emit) return NULL;
    tr_clipboard_watch_t *w = (tr_clipboard_watch_t *)calloc(1, sizeof(*w));
    if (!w) return NULL;
    if (pipe2(w->wake, O_CLOEXEC) != 0) {
        free(w);
        return NULL;
    }
    atomic_init(&w->stop, false);
    w->wanted = wanted;
    w->emit = emit;
    w->ud = ud;
    if (pthread_create(&w->thread, NULL, watch_main, w) != 0) {
        close(w->wake[0]);
        close(w->wake[1]);
        free(w);
        return NULL;
    }
    return w;
}

void tr_clipboard_watch_stop(tr_clipboard_watch_t *w) {
    if (!w) return;
    atomic_store(&w->stop, true);
    char b = 1;
    ssize_t r = write(w->wake[1], &b, 1);
    (void)r;
    pthread_join(w->thread, NULL);
    close(w->wake[0]);
    close(w->wake[1]);
    free(w);
}
