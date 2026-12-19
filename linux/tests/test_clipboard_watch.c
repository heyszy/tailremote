#include "host/tr_clipboard_watch.h"
#include "tr_input.h"
#include "tr_json.h"

#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static int g_checks = 0;

#define CHECK(cond)                                                                      \
    do {                                                                                 \
        ++g_checks;                                                                      \
        if (!(cond)) {                                                                   \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);              \
            exit(1);                                                                     \
        }                                                                                \
    } while (0)

static int64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void sleep_ms(int ms) {
    struct timespec ts = { ms / 1000, (long)(ms % 1000) * 1000000L };
    nanosleep(&ts, NULL);
}

static void test_classify(void) {
    const char *type = NULL;
    CHECK(tr_clipboard_watch_classify(NULL, &type) == TR_CLIP_WATCH_NONE);
    CHECK(tr_clipboard_watch_classify("", &type) == TR_CLIP_WATCH_NONE);
    CHECK(tr_clipboard_watch_classify("\n", &type) == TR_CLIP_WATCH_NONE);

    CHECK(tr_clipboard_watch_classify("text/plain\n", &type) == TR_CLIP_WATCH_TEXT);
    CHECK(strcmp(type, "text/plain") == 0);
    CHECK(tr_clipboard_watch_classify("TEXT\nSTRING\ntext/plain\ntext/plain;charset=utf-8\n",
                                      &type) == TR_CLIP_WATCH_TEXT);
    CHECK(strcmp(type, "text/plain;charset=utf-8") == 0);
    CHECK(tr_clipboard_watch_classify("text/html\r\nUTF8_STRING\r\n", &type) == TR_CLIP_WATCH_TEXT);
    CHECK(strcmp(type, "UTF8_STRING") == 0);

    /* Images and copied files beat their text fallbacks. */
    CHECK(tr_clipboard_watch_classify("text/plain\nimage/png\n", &type) == TR_CLIP_WATCH_RICH);
    CHECK(type == NULL);
    CHECK(tr_clipboard_watch_classify("text/uri-list\ntext/plain", &type) == TR_CLIP_WATCH_RICH);
    CHECK(tr_clipboard_watch_classify("x-special/gnome-copied-files\nUTF8_STRING", &type) ==
          TR_CLIP_WATCH_RICH);
    /* Non-text without a text fallback, such as HTML alone. */
    CHECK(tr_clipboard_watch_classify("text/html\n", &type) == TR_CLIP_WATCH_RICH);
    /* Prefixes are not matches. */
    CHECK(tr_clipboard_watch_classify("text/plainx\nTEXTS\n", &type) == TR_CLIP_WATCH_RICH);
}

static void test_text_message(void) {
    size_t len = 0;
    CHECK(tr_clipboard_watch_text_message("", 0, &len) == NULL && len == 0);
    CHECK(tr_clipboard_watch_text_message(NULL, 3, &len) == NULL);

    char *msg = tr_clipboard_watch_text_message("a \"quoted\"\nline", 16, &len);
    CHECK(msg && len == strlen(msg));
    tr_jv_t *root = tr_json_parse(msg, len);
    CHECK(strcmp(tr_jv_str(tr_jv_get(root, "type"), ""), "clipboard-text") == 0);
    CHECK(strcmp(tr_jv_str(tr_jv_get(root, "text"), ""), "a \"quoted\"\nline") == 0);
    tr_json_free(root);
    free(msg);

    /* Longer text is fetched by the viewer instead of sent inline. */
    size_t big = TR_CLIP_WATCH_INLINE_TEXT + 1;
    char *text = (char *)malloc(TR_CLIP_WATCH_MAX_TEXT + 1);
    CHECK(text != NULL);
    memset(text, 'x', TR_CLIP_WATCH_MAX_TEXT + 1);
    msg = tr_clipboard_watch_text_message(text, TR_CLIP_WATCH_INLINE_TEXT, &len);
    CHECK(msg && strstr(msg, "\"text\":\"xxx") != NULL);
    free(msg);
    msg = tr_clipboard_watch_text_message(text, big, &len);
    CHECK(msg && strcmp(msg, "{\"type\":\"clipboard-text\",\"fetch\":true}") == 0);
    CHECK(len == strlen(msg));
    free(msg);
    msg = tr_clipboard_watch_text_message(text, TR_CLIP_WATCH_MAX_TEXT, &len);
    CHECK(msg && strstr(msg, "\"fetch\":true") != NULL);
    free(msg);
    CHECK(tr_clipboard_watch_text_message(text, TR_CLIP_WATCH_MAX_TEXT + 1, &len) == NULL);

    /* Control characters grow 6x when escaped; past the data-channel limit, fetch instead. */
    memset(text, 0x01, TR_CLIP_WATCH_INLINE_TEXT);
    msg = tr_clipboard_watch_text_message(text, TR_CLIP_WATCH_INLINE_TEXT, &len);
    CHECK(msg && strstr(msg, "\"fetch\":true") != NULL);
    free(msg);
    free(text);
}

typedef struct {
    pthread_mutex_t mu;
    char *msgs[16];
    int count;
} sink_t;

static bool sink_wanted(void *ud) {
    (void)ud;
    return true;
}

static void sink_emit(void *ud, const char *json, size_t len) {
    sink_t *sink = (sink_t *)ud;
    pthread_mutex_lock(&sink->mu);
    if (sink->count < 16) sink->msgs[sink->count++] = strndup(json, len);
    pthread_mutex_unlock(&sink->mu);
}

static int sink_count(sink_t *sink) {
    pthread_mutex_lock(&sink->mu);
    int n = sink->count;
    pthread_mutex_unlock(&sink->mu);
    return n;
}

static bool wait_count(sink_t *sink, int want) {
    for (int64_t end = now_ms() + 3000; now_ms() < end; sleep_ms(10)) {
        if (sink_count(sink) >= want) return true;
    }
    return false;
}

static void write_file(const char *dir, const char *name, const char *content, mode_t mode) {
    char path[512];
    snprintf(path, sizeof(path), "%s/%s", dir, name);
    FILE *f = fopen(path, "w");
    CHECK(f != NULL);
    fputs(content, f);
    fclose(f);
    CHECK(chmod(path, mode) == 0);
}

/* The fake wl-paste --watch reports one change per goN file the test creates. */
static const char k_fake_wl_paste[] =
    "#!/bin/sh\n"
    "D=$(dirname \"$0\")\n"
    "go() { while [ ! -e \"$D/$1\" ]; do sleep 0.01; done; }\n"
    "case \"$1\" in\n"
    "--list-types) cat \"$D/types\" ;;\n"
    "--no-newline) cat \"$D/text\" ;;\n"
    "--watch)\n"
    "  echo data\n"          /* the selection present at start: skipped */
    "  go go1; echo data\n"  /* text */
    "  go go2; echo data\n"  /* image */
    "  go go3; echo data\n"  /* right after our own write: skipped */
    "  echo sensitive; echo nil\n"
    "  go go4; echo data\n"  /* text again */
    "  echo $$ > \"$D/pid\"; exec sleep 30 ;;\n"
    "*) exit 1 ;;\n"
    "esac\n";

static void test_watch(void) {
    char dir[] = "/tmp/tr_clip_watch_XXXXXX";
    CHECK(mkdtemp(dir) != NULL);
    write_file(dir, "wl-paste", k_fake_wl_paste, 0755);
    write_file(dir, "wl-copy", "#!/bin/sh\ncat >/dev/null\n", 0755);
    write_file(dir, "types", "text/plain;charset=utf-8\ntext/plain\n", 0644);
    write_file(dir, "text", "hello \"remote\"", 0644);

    const char *old_path = getenv("PATH");
    char *saved_path = old_path ? strdup(old_path) : NULL;
    char path[1024];
    snprintf(path, sizeof(path), "%s:%s", dir, old_path ? old_path : "/usr/bin:/bin");
    CHECK(setenv("PATH", path, 1) == 0);

    sink_t sink = { .mu = PTHREAD_MUTEX_INITIALIZER };
    tr_clipboard_watch_t *w = tr_clipboard_watch_start(sink_wanted, sink_emit, &sink);
    CHECK(w != NULL);

    sleep_ms(200);
    CHECK(sink_count(&sink) == 0);

    write_file(dir, "go1", "", 0644);
    CHECK(wait_count(&sink, 1));
    CHECK(strcmp(sink.msgs[0], "{\"type\":\"clipboard-text\",\"text\":\"hello \\\"remote\\\"\"}") == 0);

    write_file(dir, "types", "text/html\nimage/png\ntext/plain\n", 0644);
    write_file(dir, "go2", "", 0644);
    CHECK(wait_count(&sink, 2));
    CHECK(strcmp(sink.msgs[1], "{\"type\":\"clipboard-rich\"}") == 0);

    write_file(dir, "types", "text/plain\n", 0644);
    CHECK(tr_clipboard_write("text/plain", (const uint8_t *)"pasted", 6) == 0);
    write_file(dir, "go3", "", 0644);
    sleep_ms(300);
    CHECK(sink_count(&sink) == 2);

    sleep_ms(1000);
    write_file(dir, "text", "again", 0644);
    write_file(dir, "go4", "", 0644);
    CHECK(wait_count(&sink, 3));
    CHECK(strcmp(sink.msgs[2], "{\"type\":\"clipboard-text\",\"text\":\"again\"}") == 0);
    sleep_ms(100);
    CHECK(sink_count(&sink) == 3);

    /* Stopping is prompt and ends the watcher process. */
    char pid_path[512];
    snprintf(pid_path, sizeof(pid_path), "%s/pid", dir);
    for (int i = 0; i < 100 && access(pid_path, F_OK) != 0; ++i) sleep_ms(10);
    FILE *pf = fopen(pid_path, "r");
    CHECK(pf != NULL);
    int pid = 0;
    CHECK(fscanf(pf, "%d", &pid) == 1);
    fclose(pf);
    int64_t t0 = now_ms();
    tr_clipboard_watch_stop(w);
    CHECK(now_ms() - t0 < 1000);
    CHECK(kill(pid, 0) != 0);

    for (int i = 0; i < sink.count; ++i) free(sink.msgs[i]);

    /* Without wl-paste the watcher backs off quietly and still stops promptly. */
    CHECK(setenv("PATH", "/nonexistent", 1) == 0);
    sink_t idle = { .mu = PTHREAD_MUTEX_INITIALIZER };
    w = tr_clipboard_watch_start(sink_wanted, sink_emit, &idle);
    CHECK(w != NULL);
    sleep_ms(150);
    t0 = now_ms();
    tr_clipboard_watch_stop(w);
    CHECK(now_ms() - t0 < 500);
    CHECK(idle.count == 0);

    if (saved_path) {
        setenv("PATH", saved_path, 1);
        free(saved_path);
    }
    char cmd[600];
    snprintf(cmd, sizeof(cmd), "rm -rf '%s'", dir);
    CHECK(system(cmd) == 0);
}

int main(void) {
    test_classify();
    test_text_message();
    test_watch();
    printf("[test_clipboard_watch] PASS (%d checks)\n", g_checks);
    return 0;
}
