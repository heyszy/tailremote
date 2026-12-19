#include "tr_capture.h"
#include "host/tr_vdisp_state.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define CHECK(cond) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        exit(1); \
    } \
} while (0)

static const uint64_t LEASE_MS = 30000ULL;
static const uint64_t IDLE_MS = 3000ULL;

static void test_startup_display_survives_resize(void) {
    tr_vdisp_state_t st;
    memset(&st, 0, sizeof(st));

    tr_vdisp_record_startup(&st, "TAILREMOTE");
    CHECK(strcmp(st.name, "TAILREMOTE") == 0);
    CHECK(!st.dynamic);

    /* Resize before session attaches (created == false) */
    tr_vdisp_record_api(&st, "TAILREMOTE", false, false, 1000, LEASE_MS);
    CHECK(strcmp(st.name, "TAILREMOTE") == 0);
    CHECK(!st.dynamic);
    CHECK(st.lease_until_ms == 0);
    CHECK(!tr_vdisp_update_idle(&st, false, 1000));
    CHECK(!tr_vdisp_idle_pending(&st));

    /* Attach session, resize during session, disconnect */
    tr_vdisp_on_session_attached(&st, "TAILREMOTE");
    tr_vdisp_record_api(&st, "TAILREMOTE", false, true, 2000, LEASE_MS);
    CHECK(!st.dynamic);

    /* Survives past lease + idle expiry */
    char rem[64] = {0};
    CHECK(!tr_vdisp_poll_cleanup(&st, false, 3000, IDLE_MS, rem, sizeof(rem)));
    CHECK(!tr_vdisp_poll_cleanup(&st, false, 40000, IDLE_MS, rem, sizeof(rem)));
    CHECK(rem[0] == '\0');
    CHECK(strcmp(st.name, "TAILREMOTE") == 0);
    CHECK(!st.dynamic);
}

static void test_preexisting_external_output_not_reaped(void) {
    tr_vdisp_state_t st;
    memset(&st, 0, sizeof(st));

    /* Output already existed before host started; API reuses it (created == false) */
    tr_vdisp_record_api(&st, "TAILREMOTE", false, false, 1000, LEASE_MS);
    CHECK(st.name[0] == '\0');
    CHECK(!st.dynamic);

    char rem[64] = {0};
    CHECK(!tr_vdisp_poll_cleanup(&st, false, 50000, IDLE_MS, rem, sizeof(rem)));
    CHECK(rem[0] == '\0');
}

static void test_dynamic_display_lease_and_idle_cleanup(void) {
    tr_vdisp_state_t st;
    memset(&st, 0, sizeof(st));

    /* Dynamic display created without session -> 30s lease armed */
    tr_vdisp_record_api(&st, "TAILREMOTE", true, false, 1000, LEASE_MS);
    CHECK(strcmp(st.name, "TAILREMOTE") == 0);
    CHECK(st.dynamic);
    CHECK(st.lease_until_ms == 31000);
    CHECK(tr_vdisp_update_idle(&st, false, 1000));
    CHECK(tr_vdisp_idle_pending(&st));

    /* Before lease expires: not cleaned up, idle_since_ms remains 0 */
    char rem[64] = {0};
    CHECK(!tr_vdisp_poll_cleanup(&st, false, 30999, IDLE_MS, rem, sizeof(rem)));
    CHECK(st.idle_since_ms == 0);

    /* At lease expiry: idle clock starts */
    CHECK(!tr_vdisp_poll_cleanup(&st, false, 31000, IDLE_MS, rem, sizeof(rem)));
    CHECK(st.idle_since_ms == 31000);

    /* Before 3s idle: still kept */
    CHECK(!tr_vdisp_poll_cleanup(&st, false, 33999, IDLE_MS, rem, sizeof(rem)));

    /* At 3s idle: cleaned up and state cleared */
    CHECK(tr_vdisp_poll_cleanup(&st, false, 34000, IDLE_MS, rem, sizeof(rem)));
    CHECK(strcmp(rem, "TAILREMOTE") == 0);
    CHECK(st.name[0] == '\0');
    CHECK(!st.dynamic);
    CHECK(!tr_vdisp_idle_pending(&st));
}

static void test_dynamic_display_session_resize_does_not_rearm_lease(void) {
    tr_vdisp_state_t st;
    memset(&st, 0, sizeof(st));

    tr_vdisp_record_api(&st, "TAILREMOTE", true, false, 1000, LEASE_MS);
    tr_vdisp_on_session_attached(&st, "TAILREMOTE");
    CHECK(st.lease_until_ms == 0);

    /* Resize while session is attached: must not re-arm 30s lease */
    tr_vdisp_record_api(&st, "TAILREMOTE", false, true, 5000, LEASE_MS);
    CHECK(st.dynamic);
    CHECK(st.lease_until_ms == 0);

    /* Session disconnects at t=6000 -> idle cleanup after 3s at t=9000 */
    CHECK(tr_vdisp_update_idle(&st, false, 6000));
    CHECK(st.idle_since_ms == 6000);

    char rem[64] = {0};
    CHECK(!tr_vdisp_poll_cleanup(&st, false, 8999, IDLE_MS, rem, sizeof(rem)));
    CHECK(tr_vdisp_poll_cleanup(&st, false, 9000, IDLE_MS, rem, sizeof(rem)));
    CHECK(strcmp(rem, "TAILREMOTE") == 0);
}

static void test_dynamic_display_idle_resize_refreshes_lease(void) {
    tr_vdisp_state_t st;
    memset(&st, 0, sizeof(st));

    tr_vdisp_record_api(&st, "TAILREMOTE", true, false, 1000, LEASE_MS);
    CHECK(st.lease_until_ms == 31000);

    /* Resize while idle refreshes lease */
    tr_vdisp_record_api(&st, "TAILREMOTE", false, false, 20000, LEASE_MS);
    CHECK(st.lease_until_ms == 50000);
    CHECK(st.idle_since_ms == 0);

    char rem[64] = {0};
    CHECK(!tr_vdisp_poll_cleanup(&st, false, 49999, IDLE_MS, rem, sizeof(rem)));
}

static void test_delete_startup_then_recreate_dynamic(void) {
    tr_vdisp_state_t st;
    memset(&st, 0, sizeof(st));

    tr_vdisp_record_startup(&st, "TAILREMOTE");
    tr_vdisp_clear_if_matches(&st, "TAILREMOTE");
    CHECK(st.name[0] == '\0');
    CHECK(!st.dynamic);

    tr_vdisp_record_api(&st, "TAILREMOTE", true, false, 1000, LEASE_MS);
    CHECK(st.dynamic);
    CHECK(strcmp(st.name, "TAILREMOTE") == 0);
    CHECK(st.lease_until_ms == 31000);
}

static int file_contains(const char *path, const char *needle) {
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    char buf[4096];
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    buf[n] = '\0';
    return strstr(buf, needle) != NULL;
}

static void write_mock_hyprctl(const char *bin_dir, const char *log_path, const char *mode) {
    char script_path[512];
    snprintf(script_path, sizeof(script_path), "%s/hyprctl", bin_dir);
    FILE *f = fopen(script_path, "w");
    CHECK(f != NULL);
    fprintf(f,
            "#!/bin/sh\n"
            "echo \"$*\" >> \"%s\"\n"
            "STATE_FILE=\"%s/created\"\n"
            "if [ \"$1\" = \"-j\" ] && [ \"$2\" = \"monitors\" ]; then\n"
            "  if [ \"%s\" = \"list_fail\" ]; then\n"
            "    exit 1\n"
            "  fi\n"
            "  if [ \"%s\" = \"existing\" ] || [ \"%s\" = \"existing_mode_fail\" ] || [ -f \"$STATE_FILE\" ]; then\n"
            "    printf '[{\"id\":1,\"name\":\"TAILREMOTE\",\"width\":1280,\"height\":720,\"refreshRate\":60,\"scale\":1.0,\"x\":0,\"y\":0,\"focused\":true}]'\n"
            "  else\n"
            "    printf '[]'\n"
            "  fi\n"
            "  exit 0\n"
            "fi\n"
            "if [ \"$1\" = \"output\" ] && [ \"$2\" = \"create\" ]; then\n"
            "  touch \"$STATE_FILE\"\n"
            "  exit 0\n"
            "fi\n"
            "if [ \"$1\" = \"output\" ] && [ \"$2\" = \"remove\" ]; then\n"
            "  rm -f \"$STATE_FILE\"\n"
            "  exit 0\n"
            "fi\n"
            "if [ \"$1\" = \"keyword\" ] || [ \"$1\" = \"eval\" ]; then\n"
            "  if [ \"%s\" = \"create_mode_fail\" ] || [ \"%s\" = \"existing_mode_fail\" ]; then\n"
            "    exit 1\n"
            "  fi\n"
            "  exit 0\n"
            "fi\n"
            "exit 0\n",
            log_path, bin_dir, mode, mode, mode, mode, mode);
    fclose(f);
    CHECK(chmod(script_path, 0755) == 0);
}

static void test_ensure_headless_with_mock_hyprctl(void) {
    char tmpdir[] = "/tmp/tr_vdisp_test_XXXXXX";
    CHECK(mkdtemp(tmpdir) != NULL);

    char log_path[512];
    char state_path[512];
    snprintf(log_path, sizeof(log_path), "%s/hyprctl.log", tmpdir);
    snprintf(state_path, sizeof(state_path), "%s/created", tmpdir);

    const char *old_path = getenv("PATH");
    char new_path[2048];
    snprintf(new_path, sizeof(new_path), "%s:%s", tmpdir, old_path ? old_path : "/usr/bin:/bin");
    CHECK(setenv("PATH", new_path, 1) == 0);

    char out_name[64];
    bool created = false;

    /* 1. Missing TAILREMOTE -> created == true */
    unlink(log_path);
    unlink(state_path);
    write_mock_hyprctl(tmpdir, log_path, "missing");
    memset(out_name, 0, sizeof(out_name));
    CHECK(tr_capture_ensure_headless(1280, 720, 60, 1.0f, out_name, sizeof(out_name), &created) == 0);
    CHECK(strcmp(out_name, "TAILREMOTE") == 0);
    CHECK(created == true);
    CHECK(file_contains(log_path, "output create headless TAILREMOTE"));

    /* 2. Existing TAILREMOTE -> created == false, no output create */
    unlink(log_path);
    unlink(state_path);
    write_mock_hyprctl(tmpdir, log_path, "existing");
    created = true;
    memset(out_name, 0, sizeof(out_name));
    CHECK(tr_capture_ensure_headless(1280, 720, 60, 1.0f, out_name, sizeof(out_name), &created) == 0);
    CHECK(strcmp(out_name, "TAILREMOTE") == 0);
    CHECK(created == false);
    CHECK(!file_contains(log_path, "output create"));

    /* 3. hyprctl -j monitors failure -> -1, created == false, no output create */
    unlink(log_path);
    unlink(state_path);
    write_mock_hyprctl(tmpdir, log_path, "list_fail");
    created = true;
    CHECK(tr_capture_ensure_headless(1280, 720, 60, 1.0f, out_name, sizeof(out_name), &created) == -1);
    CHECK(created == false);
    CHECK(!file_contains(log_path, "output create"));

    /* 4a. Mode failure after creation -> -1 and rollback output remove */
    unlink(log_path);
    unlink(state_path);
    write_mock_hyprctl(tmpdir, log_path, "create_mode_fail");
    created = true;
    CHECK(tr_capture_ensure_headless(1280, 720, 60, 1.0f, out_name, sizeof(out_name), &created) == -1);
    CHECK(created == false);
    CHECK(file_contains(log_path, "output create headless TAILREMOTE"));
    CHECK(file_contains(log_path, "output remove TAILREMOTE"));

    /* 4b. Mode failure on existing output -> -1 and NO output remove */
    unlink(log_path);
    unlink(state_path);
    write_mock_hyprctl(tmpdir, log_path, "existing_mode_fail");
    created = true;
    CHECK(tr_capture_ensure_headless(1280, 720, 60, 1.0f, out_name, sizeof(out_name), &created) == -1);
    CHECK(created == false);
    CHECK(!file_contains(log_path, "output create"));
    CHECK(!file_contains(log_path, "output remove"));

    /* Cleanup temp dir */
    char script_path[512];
    snprintf(script_path, sizeof(script_path), "%s/hyprctl", tmpdir);
    unlink(script_path);
    unlink(log_path);
    unlink(state_path);
    rmdir(tmpdir);
}

int main(void) {
    test_startup_display_survives_resize();
    test_preexisting_external_output_not_reaped();
    test_dynamic_display_lease_and_idle_cleanup();
    test_dynamic_display_session_resize_does_not_rearm_lease();
    test_dynamic_display_idle_resize_refreshes_lease();
    test_delete_startup_then_recreate_dynamic();
    test_ensure_headless_with_mock_hyprctl();
    printf("test_vdisp_lifecycle: PASS\n");
    return 0;
}
