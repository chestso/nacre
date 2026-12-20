/* test_runtime.c - Tests for tui_runtime_run(), idempotent start/stop,
 * callback config, and terminal size getters.
 *
 * These test the new runtime event loop infrastructure added to support
 * the Bubbletea-style ownership model where the runtime owns raw mode,
 * signals, and the select() event loop.
 */

#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef _WIN32
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#else
#include <fcntl.h>
#include <io.h>
#include <winsock2.h>
#include <windows.h>
#endif

#include <nacre/cmd.h>
#include <nacre/component.h>
#include <nacre/dynamic_buffer.h>
#include <nacre/msg.h>
#include <nacre/runtime.h>

#ifdef _WIN32
#define DEVNULL "NUL"
#else
#define DEVNULL "/dev/null"
#endif

/* test_runtime_quit deliberately exercises the deprecated imperative
 * tui_runtime_quit() to verify the legacy entry point still works. */
_Pragma("GCC diagnostic ignored \"-Wdeprecated-declarations\"")

    static int tests_run = 0;
static int tests_passed = 0;

#define RUN_TEST(fn)                 \
    do {                             \
        tests_run++;                 \
        fn();                        \
        tests_passed++;              \
        printf("  PASS: %s\n", #fn); \
    } while (0)

/* ========================================================================
 * Minimal test component — quits immediately on first update
 * ======================================================================== */

typedef struct
{
    TuiModel base;
    int update_count;
    int window_size_received;
    int last_width;
    int last_height;
} TestModel;

static TuiInitResult test_init(void *config)
{
    (void)config;
    TestModel *m = calloc(1, sizeof(TestModel));
    m->base.type = 999;
    return tui_init_result_none((TuiModel *)m);
}

static TuiUpdateResult test_update(TuiModel *model, TuiMsg msg)
{
    TestModel *m = (TestModel *)model;
    m->update_count++;

    if (msg.type == TUI_MSG_WINDOW_SIZE) {
        m->window_size_received = 1;
        m->last_width = msg.data.size.width;
        m->last_height = msg.data.size.height;
        /* Quit after receiving window size (first message from runtime_run) */
        return tui_update_result(tui_cmd_quit());
    }

    return tui_update_result_none();
}

static TuiView test_view(const TuiModel *model, DynamicBuffer *out)
{
    (void)model;
    dynamic_buffer_append_str(out, "test view");
    return tui_view_default(out);
}

static void test_free(TuiModel *model)
{
    free(model);
}

static TuiComponent test_component = {
    .init = test_init,
    .update = test_update,
    .view = test_view,
    .free = test_free,
};

/* ========================================================================
 * Component that doesn't quit (for non-run tests)
 * ======================================================================== */

static TuiInitResult noop_init(void *config)
{
    (void)config;
    TestModel *m = calloc(1, sizeof(TestModel));
    m->base.type = 998;
    return tui_init_result_none((TuiModel *)m);
}

static TuiUpdateResult noop_update(TuiModel *model, TuiMsg msg)
{
    (void)model;
    (void)msg;
    return tui_update_result_none();
}

static TuiComponent noop_component = {
    .init = noop_init,
    .update = noop_update,
    .view = test_view,
    .free = test_free,
};

/* ========================================================================
 * Component that declares a keyboard mask and a render mode
 * (for the kitty keyboard reconcile tests)
 * ======================================================================== */

typedef struct
{
    TuiModel base;
    TuiKeyboardEnhancements kbd;
    TuiRenderMode mode;
} KbdModel;

static TuiInitResult kbd_init(void *config)
{
    (void)config;
    KbdModel *m = calloc(1, sizeof(KbdModel));
    m->base.type = 997;
    return tui_init_result_none((TuiModel *)m);
}

static TuiView kbd_view(const TuiModel *model, DynamicBuffer *out)
{
    const KbdModel *m = (const KbdModel *)model;
    dynamic_buffer_append_str(out, "x\r\n");
    TuiView v = tui_view_default(out);
    v.kbd_enhancements = m->kbd;
    v.render_mode = m->mode;
    return v;
}

static TuiComponent kbd_component = {
    .init = kbd_init,
    .update = noop_update,
    .view = kbd_view,
    .free = test_free,
};

/* A runtime whose component declares `kbd` in `mode`, with its output
 * captured in a tmpfile. Started, so the stop path is live. */
static TuiRuntime *kbd_rt(FILE *out, TuiKeyboardEnhancements kbd,
                          TuiRenderMode mode)
{
    TuiRuntimeConfig cfg = { .raw_mode = 0, .output = out };
    TuiRuntime *rt = tui_runtime_create(&kbd_component, NULL, &cfg);
    assert(rt != NULL);
    KbdModel *m = (KbdModel *)tui_runtime_model(rt);
    assert(m != NULL);
    m->kbd = kbd;
    m->mode = mode;
    tui_runtime_start(rt);
    return rt;
}

/* Read everything written to `out` so far (position preserved). */
static const char *kbd_capture(FILE *out, char *buf, size_t cap)
{
    fflush(out);
    long pos = ftell(out);
    assert(pos >= 0);
    rewind(out);
    size_t n = fread(buf, 1, cap - 1, out);
    buf[n] = '\0';
    fseek(out, pos, SEEK_SET);
    return buf;
}

static int kbd_count(const char *hay, const char *needle)
{
    int n = 0;
    const char *p = hay;
    while ((p = strstr(p, needle)) != NULL) {
        n++;
        p++;
    }
    return n;
}

/* ========================================================================
 * Tests
 * ======================================================================== */

/* Dummy callbacks for config storage tests */
static size_t dummy_fill_fds(TuiIoSource *out, size_t cap, void *data)
{
    (void)data;
    (void)out;
    (void)cap;
    return 0;
}
static void dummy_on_ready(intptr_t handle, unsigned ready, void *data)
{
    (void)handle;
    (void)ready;
    (void)data;
}
static void dummy_on_tick(void *data) { (void)data; }
static void dummy_on_resize(int w, int h, void *data)
{
    (void)w;
    (void)h;
    (void)data;
}
static void dummy_on_stdin(void *data) { (void)data; }

/* Test that runtime stores new config callback fields */
static void test_config_stores_callbacks(void)
{
    int called = 0;

    TuiRuntimeConfig cfg = {
        .output = stdout,
        .fill_io_sources = dummy_fill_fds,
        .on_io_ready = dummy_on_ready,
        .on_tick = dummy_on_tick,
        .on_resize = dummy_on_resize,
        .on_stdin_processed = dummy_on_stdin,
        .event_data = &called,
    };

    TuiRuntime *rt = tui_runtime_create(&noop_component, NULL, &cfg);
    assert(rt != NULL);

    /* Verify callbacks are stored in config */
    assert(rt->config.fill_io_sources == dummy_fill_fds);
    assert(rt->config.on_io_ready == dummy_on_ready);
    assert(rt->config.on_tick == dummy_on_tick);
    assert(rt->config.on_resize == dummy_on_resize);
    assert(rt->config.on_stdin_processed == dummy_on_stdin);
    assert(rt->config.event_data == &called);

    tui_runtime_free(rt);
}

/* Test that tui_runtime_start is idempotent */
static void test_start_idempotent(void)
{
    /* Use /dev/null to avoid writing ANSI sequences to terminal */
    FILE *devnull = fopen(DEVNULL, "w");
    assert(devnull != NULL);

    TuiRuntimeConfig cfg = {
        .output = devnull,
    };

    TuiRuntime *rt = tui_runtime_create(&noop_component, NULL, &cfg);
    assert(rt != NULL);
    assert(rt->started == 0);

    tui_runtime_start(rt);
    assert(rt->started == 1);

    /* Second start should be a no-op */
    tui_runtime_start(rt);
    assert(rt->started == 1);

    tui_runtime_stop(rt);
    assert(rt->started == 0);

    tui_runtime_free(rt);
    fclose(devnull);
}

/* Test that tui_runtime_stop is idempotent */
static void test_stop_idempotent(void)
{
    FILE *devnull = fopen(DEVNULL, "w");
    assert(devnull != NULL);

    TuiRuntimeConfig cfg = {
        .output = devnull,
    };

    TuiRuntime *rt = tui_runtime_create(&noop_component, NULL, &cfg);
    assert(rt != NULL);

    /* Stop without start should be no-op (started == 0) */
    tui_runtime_stop(rt);
    assert(rt->started == 0);

    /* Start then double-stop */
    tui_runtime_start(rt);
    assert(rt->started == 1);

    tui_runtime_stop(rt);
    assert(rt->started == 0);

    tui_runtime_stop(rt);
    assert(rt->started == 0);

    tui_runtime_free(rt);
    fclose(devnull);
}

/* Test that start+stop cycle can be repeated */
static void test_start_stop_cycle(void)
{
    FILE *devnull = fopen(DEVNULL, "w");
    assert(devnull != NULL);

    TuiRuntimeConfig cfg = {
        .output = devnull,
    };

    TuiRuntime *rt = tui_runtime_create(&noop_component, NULL, &cfg);
    assert(rt != NULL);

    for (int i = 0; i < 3; i++) {
        tui_runtime_start(rt);
        assert(rt->started == 1);
        tui_runtime_stop(rt);
        assert(rt->started == 0);
    }

    tui_runtime_free(rt);
    fclose(devnull);
}

/* Test get_width/get_height return stored dimensions */
static void test_get_dimensions(void)
{
    TuiRuntimeConfig cfg = { .output = stdout };
    TuiRuntime *rt = tui_runtime_create(&noop_component, NULL, &cfg);
    assert(rt != NULL);

    /* Initially zero (not yet populated by runtime_update_size) */
    assert(tui_runtime_get_width(rt) == 0);
    assert(tui_runtime_get_height(rt) == 0);

    /* Manually set for testing */
    rt->term_width = 120;
    rt->term_height = 40;
    assert(tui_runtime_get_width(rt) == 120);
    assert(tui_runtime_get_height(rt) == 40);

    tui_runtime_free(rt);
}

/* Test get_width/get_height with NULL runtime */
static void test_get_dimensions_null(void)
{
    assert(tui_runtime_get_width(NULL) == 0);
    assert(tui_runtime_get_height(NULL) == 0);
}

/* Test that config with NULL callbacks doesn't crash */
static void test_null_callbacks_in_config(void)
{
    TuiRuntimeConfig cfg = {
        .output = stdout,
        .fill_io_sources = NULL,
        .on_io_ready = NULL,
        .on_tick = NULL,
        .on_resize = NULL,
        .on_stdin_processed = NULL,
        .event_data = NULL,
    };

    TuiRuntime *rt = tui_runtime_create(&noop_component, NULL, &cfg);
    assert(rt != NULL);
    assert(rt->config.fill_io_sources == NULL);
    assert(rt->config.event_data == NULL);

    tui_runtime_free(rt);
}

/* Test that runtime created with default config has raw_mode = 1 */
static void test_default_config_raw_mode(void)
{
    TuiRuntime *rt = tui_runtime_create(&noop_component, NULL, NULL);
    assert(rt != NULL);
    assert(rt->config.raw_mode == 1);

    tui_runtime_free(rt);
}

/* Test that WINDOW_SIZE message is delivered to component */
static void test_window_size_message(void)
{
    FILE *devnull = fopen(DEVNULL, "w");
    assert(devnull != NULL);

    TuiRuntimeConfig cfg = { .output = devnull };
    TuiRuntime *rt = tui_runtime_create(&noop_component, NULL, &cfg);
    assert(rt != NULL);

    TestModel *m = (TestModel *)tui_runtime_model(rt);
    assert(m != NULL);
    assert(m->window_size_received == 0);

    /* Send a window size message manually */
    TuiMsg ws_msg = tui_msg_window_size(132, 50);
    tui_runtime_send(rt, ws_msg);

    /* noop_update doesn't track this, but verify send doesn't crash */
    tui_runtime_free(rt);
    fclose(devnull);
}

/* Test that tui_runtime_quit sets quit_requested and stops running */
static void test_runtime_quit(void)
{
    TuiRuntimeConfig cfg = { .output = stdout };
    TuiRuntime *rt = tui_runtime_create(&noop_component, NULL, &cfg);
    assert(rt != NULL);
    assert(rt->running == 1);
    assert(rt->quit_requested == 0);

    tui_runtime_quit(rt);
    assert(rt->running == 0);
    assert(rt->quit_requested == 1);

    tui_runtime_free(rt);
}

/* Test that started flag is initially 0 */
static void test_started_initially_zero(void)
{
    TuiRuntimeConfig cfg = { .output = stdout };
    TuiRuntime *rt = tui_runtime_create(&noop_component, NULL, &cfg);
    assert(rt != NULL);
    assert(rt->started == 0);

    tui_runtime_free(rt);
}

#ifndef _WIN32
/* Test that tui_runtime_run sends WINDOW_SIZE and component can quit.
 * This tests the full run loop with a component that quits on first update.
 * Requires a TTY (stdin must be a terminal for raw mode). */
static void test_runtime_run_immediate_quit(void)
{
    FILE *devnull = fopen(DEVNULL, "w");
    assert(devnull != NULL);

    TuiRuntimeConfig cfg = {
        .raw_mode = 0, /* Skip raw mode (may not have a TTY) */
        .output = devnull,
    };

    TuiRuntime *rt = tui_runtime_create(&test_component, NULL, &cfg);
    assert(rt != NULL);

    TestModel *m = (TestModel *)tui_runtime_model(rt);
    assert(m->window_size_received == 0);

    /* Run — the test_component quits immediately on WINDOW_SIZE message */
    int result = tui_runtime_run(rt);
    assert(result == 0);

    /* Verify the component received a window size message.
     * Dimensions may be 0 if not running in a real TTY (e.g. make check). */
    assert(m->window_size_received == 1);

    /* Verify runtime properly cleaned up */
    assert(rt->started == 0);

    tui_runtime_free(rt);
    fclose(devnull);
}
#endif

/* ========================================================================
 * Tracking component — records custom messages it receives
 * ======================================================================== */

#define TRACK_MSG_TYPE (TUI_MSG_CUSTOM_BASE + 42)
#define TRACK_MAX_MSGS 32

typedef struct
{
    TuiModel base;
    int received[TRACK_MAX_MSGS]; /* custom data values received */
    int received_count;
} TrackModel;

static TuiInitResult track_init(void *config)
{
    (void)config;
    TrackModel *m = calloc(1, sizeof(TrackModel));
    m->base.type = 997;
    return tui_init_result_none((TuiModel *)m);
}

static TuiUpdateResult track_update(TuiModel *model, TuiMsg msg)
{
    TrackModel *m = (TrackModel *)model;
    if (msg.type == TRACK_MSG_TYPE && m->received_count < TRACK_MAX_MSGS) {
        m->received[m->received_count++] = (int)(intptr_t)msg.data.custom;
    }
    return tui_update_result_none();
}

static TuiComponent track_component = {
    .init = track_init,
    .update = track_update,
    .view = test_view,
    .free = test_free,
};

/* ========================================================================
 * Reentrant component — posts a new message from its update handler
 * ======================================================================== */

static TuiRuntime *s_reentrant_runtime = NULL;

#define REENTRANT_MSG_FIRST  (TUI_MSG_CUSTOM_BASE + 100)
#define REENTRANT_MSG_SECOND (TUI_MSG_CUSTOM_BASE + 101)

typedef struct
{
    TuiModel base;
    int first_received;
    int second_received;
} ReentrantModel;

static TuiInitResult reentrant_init(void *config)
{
    (void)config;
    ReentrantModel *m = calloc(1, sizeof(ReentrantModel));
    m->base.type = 996;
    return tui_init_result_none((TuiModel *)m);
}

static TuiUpdateResult reentrant_update(TuiModel *model, TuiMsg msg)
{
    ReentrantModel *m = (ReentrantModel *)model;
    if (msg.type == REENTRANT_MSG_FIRST) {
        m->first_received = 1;
        /* Post a second message from within update */
        TuiMsg second = tui_msg_custom(REENTRANT_MSG_SECOND, NULL);
        tui_runtime_post(s_reentrant_runtime, second);
    } else if (msg.type == REENTRANT_MSG_SECOND) {
        m->second_received = 1;
    }
    return tui_update_result_none();
}

static TuiComponent reentrant_component = {
    .init = reentrant_init,
    .update = reentrant_update,
    .view = test_view,
    .free = test_free,
};

/* ========================================================================
 * Command tracking — records when a custom command callback is executed
 * ======================================================================== */

static int s_cmd_callback_called = 0;
static int s_cmd_callback_value = 0;

static TuiMsg cmd_tracking_callback(void *data)
{
    s_cmd_callback_called = 1;
    s_cmd_callback_value = (int)(intptr_t)data;
    return tui_msg_none();
}

/* ========================================================================
 * Scheduling API tests
 * ======================================================================== */

/* Test that queues are initialized on create */
static void test_queue_initialized(void)
{
    TuiRuntimeConfig cfg = { .output = stdout };
    TuiRuntime *rt = tui_runtime_create(&noop_component, NULL, &cfg);
    assert(rt != NULL);

    assert(rt->msg_queue != NULL);
    assert(rt->msg_queue_count == 0);
    assert(rt->msg_queue_cap == 16);

    assert(rt->cmd_queue != NULL);
    assert(rt->cmd_queue_count == 0);
    assert(rt->cmd_queue_cap == 16);

    tui_runtime_free(rt);
}

/* Test post + drain delivers message through update */
static void test_post_and_drain(void)
{
    FILE *devnull = fopen(DEVNULL, "w");
    assert(devnull != NULL);

    TuiRuntimeConfig cfg = { .output = devnull };
    TuiRuntime *rt = tui_runtime_create(&track_component, NULL, &cfg);
    assert(rt != NULL);

    TrackModel *m = (TrackModel *)tui_runtime_model(rt);
    assert(m->received_count == 0);

    /* Post a custom message */
    TuiMsg msg = tui_msg_custom(TRACK_MSG_TYPE, (void *)(intptr_t)7);
    tui_runtime_post(rt, msg);

    /* Queue should have one item */
    assert(rt->msg_queue_count == 1);

    /* Drain processes it through update */
    tui_runtime_drain(rt);

    assert(m->received_count == 1);
    assert(m->received[0] == 7);
    assert(rt->msg_queue_count == 0);

    tui_runtime_free(rt);
    fclose(devnull);
}

/* Test schedule + drain executes command */
static void test_schedule_and_drain(void)
{
    FILE *devnull = fopen(DEVNULL, "w");
    assert(devnull != NULL);

    TuiRuntimeConfig cfg = { .output = devnull };
    TuiRuntime *rt = tui_runtime_create(&noop_component, NULL, &cfg);
    assert(rt != NULL);

    s_cmd_callback_called = 0;
    s_cmd_callback_value = 0;

    /* Schedule a custom command */
    TuiCmd *cmd =
        tui_cmd_custom(cmd_tracking_callback, (void *)(intptr_t)42, NULL);
    tui_runtime_schedule(rt, cmd);

    assert(rt->cmd_queue_count == 1);

    tui_runtime_drain(rt);

    assert(s_cmd_callback_called == 1);
    assert(s_cmd_callback_value == 42);
    assert(rt->cmd_queue_count == 0);

    tui_runtime_free(rt);
    fclose(devnull);
}

/* Test drain with empty queues is a no-op */
static void test_drain_empty(void)
{
    TuiRuntimeConfig cfg = { .output = stdout };
    TuiRuntime *rt = tui_runtime_create(&noop_component, NULL, &cfg);
    assert(rt != NULL);

    /* Should not crash */
    tui_runtime_drain(rt);
    assert(rt->msg_queue_count == 0);
    assert(rt->cmd_queue_count == 0);

    tui_runtime_free(rt);
}

/* Test drain with NULL runtime is safe */
static void test_drain_null(void)
{
    /* Should not crash */
    tui_runtime_drain(NULL);
}

/* Test post with NULL runtime is safe */
static void test_post_null(void)
{
    TuiMsg msg = tui_msg_none();
    tui_runtime_post(NULL, msg);
}

/* Test schedule with NULL runtime or NULL cmd is safe */
static void test_schedule_null(void)
{
    TuiRuntimeConfig cfg = { .output = stdout };
    TuiRuntime *rt = tui_runtime_create(&noop_component, NULL, &cfg);
    assert(rt != NULL);

    /* NULL runtime — cmd must be freed since it won't be enqueued */
    TuiCmd *quit_cmd = tui_cmd_quit();
    tui_runtime_schedule(NULL, quit_cmd);
    free(quit_cmd);

    /* NULL cmd */
    tui_runtime_schedule(rt, NULL);
    assert(rt->cmd_queue_count == 0);

    tui_runtime_free(rt);
}

/* Test multiple posts are drained in order */
static void test_post_ordering(void)
{
    FILE *devnull = fopen(DEVNULL, "w");
    assert(devnull != NULL);

    TuiRuntimeConfig cfg = { .output = devnull };
    TuiRuntime *rt = tui_runtime_create(&track_component, NULL, &cfg);
    assert(rt != NULL);

    TrackModel *m = (TrackModel *)tui_runtime_model(rt);

    /* Post several messages */
    for (int i = 0; i < 5; i++) {
        TuiMsg msg = tui_msg_custom(TRACK_MSG_TYPE, (void *)(intptr_t)i);
        tui_runtime_post(rt, msg);
    }

    assert(rt->msg_queue_count == 5);

    tui_runtime_drain(rt);

    assert(m->received_count == 5);
    for (int i = 0; i < 5; i++) {
        assert(m->received[i] == i);
    }

    tui_runtime_free(rt);
    fclose(devnull);
}

/* The posting boundary: a post made from inside update() is a FUTURE
 * event, never a re-entrant call. One round delivers the snapshot it
 * took; the message update() posted while handling the first lands
 * in the fresh queue and is the NEXT round's — update returns before
 * it runs. Two rounds deliver both, in order. */
static void test_post_from_update_is_delivered_by_the_next_round(void)
{
    FILE *devnull = fopen(DEVNULL, "w");
    assert(devnull != NULL);

    TuiRuntimeConfig cfg = { .output = devnull };
    TuiRuntime *rt = tui_runtime_create(&reentrant_component, NULL, &cfg);
    assert(rt != NULL);

    s_reentrant_runtime = rt;

    ReentrantModel *m = (ReentrantModel *)tui_runtime_model(rt);
    assert(m->first_received == 0);
    assert(m->second_received == 0);

    /* Post first message — its handler will post a second */
    TuiMsg msg = tui_msg_custom(REENTRANT_MSG_FIRST, NULL);
    tui_runtime_post(rt, msg);

    /* Round one: the first delivers; the second is still queued —
     * update was never re-entered for it. */
    tui_runtime_drain(rt);
    assert(m->first_received == 1);
    assert(m->second_received == 0);
    assert(rt->msg_queue_count == 1);

    /* Round two: the post the first round's update made. */
    tui_runtime_drain(rt);
    assert(m->second_received == 1);
    assert(rt->msg_queue_count == 0);

    s_reentrant_runtime = NULL;
    tui_runtime_free(rt);
    fclose(devnull);
}

/* Test that commands execute before messages in a single drain */
static void test_commands_before_messages(void)
{
    FILE *devnull = fopen(DEVNULL, "w");
    assert(devnull != NULL);

    TuiRuntimeConfig cfg = { .output = devnull };
    TuiRuntime *rt = tui_runtime_create(&track_component, NULL, &cfg);
    assert(rt != NULL);

    s_cmd_callback_called = 0;

    /* Schedule a command and post a message */
    TuiCmd *cmd =
        tui_cmd_custom(cmd_tracking_callback, (void *)(intptr_t)99, NULL);
    tui_runtime_schedule(rt, cmd);

    TuiMsg msg = tui_msg_custom(TRACK_MSG_TYPE, (void *)(intptr_t)1);
    tui_runtime_post(rt, msg);

    /* Both are pending */
    assert(rt->cmd_queue_count == 1);
    assert(rt->msg_queue_count == 1);

    tui_runtime_drain(rt);

    /* Both should be processed */
    assert(s_cmd_callback_called == 1);
    TrackModel *m = (TrackModel *)tui_runtime_model(rt);
    assert(m->received_count == 1);

    tui_runtime_free(rt);
    fclose(devnull);
}

/* Test that queue grows beyond initial capacity */
static void test_queue_growth(void)
{
    FILE *devnull = fopen(DEVNULL, "w");
    assert(devnull != NULL);

    TuiRuntimeConfig cfg = { .output = devnull };
    TuiRuntime *rt = tui_runtime_create(&track_component, NULL, &cfg);
    assert(rt != NULL);

    /* Post more messages than initial capacity (16) */
    for (int i = 0; i < 20; i++) {
        TuiMsg msg = tui_msg_custom(TRACK_MSG_TYPE, (void *)(intptr_t)i);
        tui_runtime_post(rt, msg);
    }

    assert(rt->msg_queue_count == 20);
    assert(rt->msg_queue_cap >= 20);

    tui_runtime_drain(rt);

    TrackModel *m = (TrackModel *)tui_runtime_model(rt);
    assert(m->received_count == 20);

    tui_runtime_free(rt);
    fclose(devnull);
}

/* Test that scheduled quit command works through drain */
static void test_schedule_quit(void)
{
    FILE *devnull = fopen(DEVNULL, "w");
    assert(devnull != NULL);

    TuiRuntimeConfig cfg = { .output = devnull };
    TuiRuntime *rt = tui_runtime_create(&noop_component, NULL, &cfg);
    assert(rt != NULL);
    assert(rt->running == 1);

    tui_runtime_schedule(rt, tui_cmd_quit());
    tui_runtime_drain(rt);

    assert(rt->running == 0);
    assert(rt->quit_requested == 1);

    tui_runtime_free(rt);
    fclose(devnull);
}

/* Test that unprocessed commands are freed on runtime_free (no leak) */
static void test_free_with_pending_commands(void)
{
    TuiRuntimeConfig cfg = { .output = stdout };
    TuiRuntime *rt = tui_runtime_create(&noop_component, NULL, &cfg);
    assert(rt != NULL);

    /* Schedule commands but don't drain — free should clean them up.
     * Use clipboard_copy as a stand-in (any owned-payload command works). */
    tui_runtime_schedule(rt, tui_cmd_clipboard_copy("a", 1));
    tui_runtime_schedule(rt, tui_cmd_clipboard_copy("b", 1));
    assert(rt->cmd_queue_count == 2);

    /* This should free the pending commands without leaking */
    tui_runtime_free(rt);
}

/* Test double drain — second drain should be a no-op */
static void test_double_drain(void)
{
    FILE *devnull = fopen(DEVNULL, "w");
    assert(devnull != NULL);

    TuiRuntimeConfig cfg = { .output = devnull };
    TuiRuntime *rt = tui_runtime_create(&track_component, NULL, &cfg);
    assert(rt != NULL);

    TuiMsg msg = tui_msg_custom(TRACK_MSG_TYPE, (void *)(intptr_t)1);
    tui_runtime_post(rt, msg);

    tui_runtime_drain(rt);

    TrackModel *m = (TrackModel *)tui_runtime_model(rt);
    assert(m->received_count == 1);

    /* Second drain — nothing new */
    tui_runtime_drain(rt);
    assert(m->received_count == 1);

    tui_runtime_free(rt);
    fclose(devnull);
}

/* The ETA for tests that install on_tick without caring when it
 * fires (quit-via-post guards, deadlock guards). The loop owns no
 * default cadence — a tick without a declared deadline is never due,
 * so the deadline is the test's to declare. Declared as the contract
 * demands: ONE armed deadline, reported as the time LEFT — a constant
 * ETA is a fresh period every ask, and every early wake pushes the
 * deadline out. test_fill_three_in_run proves why that matters: its
 * closed fds make poll return POLLNVAL instantly, the loop spins hot,
 * and a constant ETA would starve the tick forever. An expired period
 * re-arms the next one — a spinner's cadence.
 *
 * Shared by both platform branches: the Windows source tests below
 * declare the same deadline, so this lives outside the _WIN32 guard. */
static long long s_eta_deadline_ms = 0;

static long long tick_test_now_ms(void)
{
#ifdef _WIN32
    return (long long)GetTickCount64();
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
#endif
}

static int test_tick_eta_100(void *data)
{
    (void)data;
    long long now = tick_test_now_ms();
    if (s_eta_deadline_ms <= now)
        s_eta_deadline_ms = now + 100;
    long long left = s_eta_deadline_ms - now;
    return left > 0 ? (int)left : 0;
}

#ifndef _WIN32
/* Loop-integration helpers: a component that quits when it receives
 * the custom message. */

#define WAKEUP_MSG_TYPE (TUI_MSG_CUSTOM_BASE + 200)

typedef struct
{
    TuiModel base;
    int got_wakeup;
} WakeupModel;

static TuiInitResult wakeup_init(void *config)
{
    (void)config;
    WakeupModel *m = calloc(1, sizeof(WakeupModel));
    m->base.type = 995;
    return tui_init_result_none((TuiModel *)m);
}

static TuiUpdateResult wakeup_update(TuiModel *model, TuiMsg msg)
{
    WakeupModel *m = (WakeupModel *)model;
    if (msg.type == WAKEUP_MSG_TYPE) {
        m->got_wakeup = 1;
        return tui_update_result(tui_cmd_quit());
    }
    return tui_update_result_none();
}

static TuiComponent wakeup_component = {
    .init = wakeup_init,
    .update = wakeup_update,
    .view = test_view,
    .free = test_free,
};

/* Test tui_runtime_run integration: post from on_tick callback */
static int s_tick_post_done = 0;
static TuiRuntime *s_tick_runtime = NULL;

static void tick_post_callback(void *data)
{
    (void)data;
    if (!s_tick_post_done) {
        s_tick_post_done = 1;
        TuiMsg msg = tui_msg_custom(WAKEUP_MSG_TYPE, NULL);
        tui_runtime_post(s_tick_runtime, msg);
    }
}

/* 100 ms until the tick has posted; -1 (block) after — the mailbox's
 * ready bit is then the only thing that can end the run. */
static int test_tick_eta_until_posted(void *data)
{
    (void)data;
    if (s_tick_post_done)
        return -1;
    return 100;
}

/* A tick's post is delivered by the NEXT turn, by the mailbox's own
 * wait-0 — not by the same iteration, not by any external event. The
 * ETA goes to -1 (block) once the tick has posted, so NOTHING but the
 * mailbox's ready bit can deliver the quit: the run ends promptly if
 * the loop schedules the round itself, and hangs if it does not. */
static void test_a_ticks_post_is_delivered_by_the_next_turn(void)
{
    FILE *devnull = fopen(DEVNULL, "w");
    assert(devnull != NULL);

    /* Replace stdin with a pipe so it doesn't EOF under make check */
    int stdin_pipe[2];
    assert(pipe(stdin_pipe) == 0);
    int orig_stdin = dup(STDIN_FILENO);
    dup2(stdin_pipe[0], STDIN_FILENO);

    s_tick_post_done = 0;
    s_eta_deadline_ms = 0;

    TuiRuntimeConfig cfg = {
        .raw_mode = 0,
        .output = devnull,
        .on_tick = tick_post_callback,
        .get_tick_timeout_ms = test_tick_eta_until_posted,
    };

    TuiRuntime *rt = tui_runtime_create(&wakeup_component, NULL, &cfg);
    assert(rt != NULL);
    s_tick_runtime = rt;

    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    int result = tui_runtime_run(rt);
    clock_gettime(CLOCK_MONOTONIC, &t1);
    assert(result == 0);

    WakeupModel *m = (WakeupModel *)tui_runtime_model(rt);
    assert(m->got_wakeup == 1);

    long long elapsed_ms =
        (long long)(t1.tv_sec - t0.tv_sec) * 1000 +
        (t1.tv_nsec - t0.tv_nsec) / 1000000;
    /* the tick fired at 100 ms and the mailbox delivered immediately;
     * 5 s is CI slack, an order under any deadline-driven delivery */
    assert(elapsed_ms < 5000);

    /* Restore stdin */
    dup2(orig_stdin, STDIN_FILENO);
    close(orig_stdin);
    close(stdin_pipe[0]);
    close(stdin_pipe[1]);

    s_tick_runtime = NULL;
    tui_runtime_free(rt);
    fclose(devnull);
}

/* ========================================================================
 * A lone ESC settles as the Escape key when the terminal goes quiet
 * ======================================================================== */

typedef struct
{
    TuiModel base;
    int escapes;
    int keys;
} EscModel;

static TuiInitResult esc_init(void *config)
{
    (void)config;
    EscModel *m = calloc(1, sizeof(EscModel));
    m->base.type = 997;
    return tui_init_result_none((TuiModel *)m);
}

static TuiUpdateResult esc_update(TuiModel *model, TuiMsg msg)
{
    EscModel *m = (EscModel *)model;
    if (msg.type == TUI_MSG_KEY_PRESS) {
        m->keys++;
        if (msg.data.key.key == TUI_KEY_ESCAPE) {
            m->escapes++;
            return tui_update_result(tui_cmd_quit());
        }
    }
    return tui_update_result_none();
}

static TuiComponent esc_component = {
    .init = esc_init,
    .update = esc_update,
    .view = test_view,
    .free = test_free,
};

static void test_lone_esc_is_escape_after_timeout(void)
{
    FILE *devnull = fopen(DEVNULL, "w");
    assert(devnull != NULL);
    TuiRuntimeConfig cfg = { .raw_mode = 0, .output = devnull };
    TuiRuntime *rt = tui_runtime_create(&esc_component, NULL, &cfg);
    assert(rt != NULL);
    EscModel *m = (EscModel *)tui_runtime_model(rt);

    assert(tui_runtime_input_timeout_ms(rt) == -1);
    tui_runtime_process_input(rt, (const unsigned char *)"\033", 1);
    assert(m->keys == 0); /* parked */
    int left = tui_runtime_input_timeout_ms(rt);
    assert(left > 0 && left <= TUI_ESC_TIMEOUT_MS);
    assert(tui_runtime_input_expire(rt) == 0); /* not yet due */

#ifndef _WIN32
    usleep((TUI_ESC_TIMEOUT_MS + 20) * 1000);
#else
    Sleep(TUI_ESC_TIMEOUT_MS + 20);
#endif
    assert(tui_runtime_input_timeout_ms(rt) == 0);
    assert(tui_runtime_input_expire(rt) == 1);
    assert(m->escapes == 1);
    assert(tui_runtime_input_timeout_ms(rt) == -1);

    tui_runtime_free(rt);
    fclose(devnull);
}

static void test_esc_sequence_in_time_is_not_escape(void)
{
    FILE *devnull = fopen(DEVNULL, "w");
    assert(devnull != NULL);
    TuiRuntimeConfig cfg = { .raw_mode = 0, .output = devnull };
    TuiRuntime *rt = tui_runtime_create(&esc_component, NULL, &cfg);
    assert(rt != NULL);
    EscModel *m = (EscModel *)tui_runtime_model(rt);

    /* An arrow key cut between reads: the tail lands before the deadline. */
    tui_runtime_process_input(rt, (const unsigned char *)"\033", 1);
    tui_runtime_process_input(rt, (const unsigned char *)"[A", 2);
    assert(m->keys == 1 && m->escapes == 0);
    assert(tui_runtime_input_timeout_ms(rt) == -1);
    assert(tui_runtime_input_expire(rt) == 0);

    tui_runtime_free(rt);
    fclose(devnull);
}

#ifndef _WIN32
/* End to end through tui_runtime_run(): a stdin that holds only an ESC and
 * then stays open (a real terminal at rest) must still reach the app. */
static void test_run_delivers_lone_esc(void)
{
    FILE *devnull = fopen(DEVNULL, "w");
    assert(devnull != NULL);

    int stdin_pipe[2];
    assert(pipe(stdin_pipe) == 0);
    int orig_stdin = dup(STDIN_FILENO);
    dup2(stdin_pipe[0], STDIN_FILENO);
    assert(write(stdin_pipe[1], "\033", 1) == 1);

    TuiRuntimeConfig cfg = { .raw_mode = 0, .output = devnull };
    TuiRuntime *rt = tui_runtime_create(&esc_component, NULL, &cfg);
    assert(rt != NULL);

    assert(tui_runtime_run(rt) == 0);
    assert(((EscModel *)tui_runtime_model(rt))->escapes == 1);

    dup2(orig_stdin, STDIN_FILENO);
    close(orig_stdin);
    close(stdin_pipe[0]);
    close(stdin_pipe[1]);
    tui_runtime_free(rt);
    fclose(devnull);
}
#endif

/* The loop owns no cadence of its own: with on_tick installed but no
 * get_tick_timeout_ms, the tick is never due — the loop blocks until
 * a real event. The old loop substituted a 100 ms default (its first
 * dispatch immediate), so the tick fired before the key ever
 * arrived. */
static int s_noeta_ticks = 0;

static void noeta_tick(void *data)
{
    (void)data;
    s_noeta_ticks++;
}

static void test_tick_without_an_eta_is_never_due(void)
{
    FILE *devnull = fopen(DEVNULL, "w");
    assert(devnull != NULL);

    int stdin_pipe[2];
    assert(pipe(stdin_pipe) == 0);
    int orig_stdin = dup(STDIN_FILENO);
    dup2(stdin_pipe[0], STDIN_FILENO);
    assert(write(stdin_pipe[1], "\033", 1) == 1);

    s_noeta_ticks = 0;
    TuiRuntimeConfig cfg = {
        .raw_mode = 0,
        .output = devnull,
        .on_tick = noeta_tick,
    };
    TuiRuntime *rt = tui_runtime_create(&esc_component, NULL, &cfg);
    assert(rt != NULL);

    assert(tui_runtime_run(rt) == 0);
    assert(((EscModel *)tui_runtime_model(rt))->escapes == 1);
    assert(s_noeta_ticks == 0); /* no default cadence stood in */

    dup2(orig_stdin, STDIN_FILENO);
    close(orig_stdin);
    close(stdin_pipe[0]);
    close(stdin_pipe[1]);
    tui_runtime_free(rt);
    fclose(devnull);
}

/* ========================================================================
 * External-FD subscriptions: fill-count contract
 * ======================================================================== */

/* Fill callback returning 0 entries — the "no external fds" default.
 * The runtime must tolerate a filler that declares nothing. */
static size_t fill_zero(TuiIoSource *out, size_t cap, void *data)
{
    (void)out;
    (void)cap;
    (void)data;
    return 0;
}

/* Fill callback returning exactly 1 entry. */
static int s_fill_one_fd = 51;
static size_t fill_one(TuiIoSource *out, size_t cap, void *data)
{
    (void)data;
    assert(cap >= 1);
    out[0].handle = s_fill_one_fd;
    out[0].flags = TUI_IO_READ;
    return 1;
}

/* Fill callback returning N (3) entries. */
static size_t fill_three(TuiIoSource *out, size_t cap, void *data)
{
    (void)data;
    assert(cap >= 3);
    /* Like every fill here: handle + flags only, `kind` stays as the
     * runtime zeroed it (TUI_SRC_FD). */
    out[0].handle = 60;
    out[0].flags = TUI_IO_READ;
    out[1].handle = 61;
    out[1].flags = TUI_IO_WRITE;
    out[2].handle = 62;
    out[2].flags = TUI_IO_READ | TUI_IO_WRITE;
    return 3;
}

/* Fill callback that returns MORE than cap — the runtime must clamp.
 * (Defensive contract: consumer bugs shouldn't corrupt the wait set.) */
static size_t fill_overflow(TuiIoSource *out, size_t cap, void *data)
{
    (void)out;
    (void)data;
    return cap + 5;
}

static void test_fill_zero_in_run(void)
{
    FILE *devnull = fopen(DEVNULL, "w");
    assert(devnull != NULL);

    int stdin_pipe[2];
    assert(pipe(stdin_pipe) == 0);
    int orig_stdin = dup(STDIN_FILENO);
    dup2(stdin_pipe[0], STDIN_FILENO);

    /* Component quits on the first tick's posted message. */
    s_tick_post_done = 0;
    TuiRuntimeConfig cfg = {
        .raw_mode = 0,
        .output = devnull,
        .fill_io_sources = fill_zero,
        .on_io_ready = dummy_on_ready,
        .on_tick = tick_post_callback,
        .get_tick_timeout_ms = test_tick_eta_100,
    };
    TuiRuntime *rt = tui_runtime_create(&wakeup_component, NULL, &cfg);
    assert(rt != NULL);
    s_tick_runtime = rt;

    assert(tui_runtime_run(rt) == 0);
    WakeupModel *m = (WakeupModel *)tui_runtime_model(rt);
    assert(m->got_wakeup == 1);

    dup2(orig_stdin, STDIN_FILENO);
    close(orig_stdin);
    close(stdin_pipe[0]);
    close(stdin_pipe[1]);

    s_tick_runtime = NULL;
    tui_runtime_free(rt);
    fclose(devnull);
}

static void test_fill_overflow_clamps(void)
{
    FILE *devnull = fopen(DEVNULL, "w");
    assert(devnull != NULL);

    int stdin_pipe[2];
    if (pipe(stdin_pipe) == 0) {
        int orig_stdin = dup(STDIN_FILENO);
        dup2(stdin_pipe[0], STDIN_FILENO);

        s_tick_post_done = 0;
        TuiRuntimeConfig cfg = {
            .raw_mode = 0,
            .output = devnull,
            .fill_io_sources = fill_overflow,
            .on_tick = tick_post_callback,
            .get_tick_timeout_ms = test_tick_eta_100,
        };
        TuiRuntime *rt = tui_runtime_create(&wakeup_component, NULL, &cfg);
        assert(rt != NULL);
        s_tick_runtime = rt;

        /* Run must terminate (no crash, no spin on garbage slots). */
        assert(tui_runtime_run(rt) == 0);

        dup2(orig_stdin, STDIN_FILENO);
        close(orig_stdin);
        close(stdin_pipe[0]);
        close(stdin_pipe[1]);

        s_tick_runtime = NULL;
        tui_runtime_free(rt);
    }
    fclose(devnull);
}

/* The tick fires at the app's named deadline, not on every iteration.
 * History: nevermore's spinner once woke the loop after every frame
 * (advance frame → tui_runtime_wakeup), re-arming the wait at CPU
 * speed — the 2026-09-15 repaint storm (341k fps, giant PTY captures,
 * duplicated transcript rows). The self-wake it abused is now deleted
 * from the runtime entirely, so the storm's mechanism cannot recur;
 * this remains the cadence pin: a tick callback that posts (the quit
 * below) still gets ~one dispatch per named deadline, never per
 * iteration. */
#ifndef _WIN32

static TuiRuntime *s_tick_count_rt = NULL;
static int s_tick_count = 0;

static void tick_count_callback(void *data)
{
    (void)data;
    s_tick_count++;
    if (s_tick_count >= 6) {
        TuiMsg msg = tui_msg_custom(WAKEUP_MSG_TYPE, NULL);
        tui_runtime_post(s_tick_count_rt, msg); /* quit via update */
    }
}

static int tick_count_timeout(void *data)
{
    (void)data;
    return 100; /* the documented default interval */
}

static void test_tick_follows_the_configured_interval(void)
{
    FILE *devnull = fopen(DEVNULL, "w");
    assert(devnull != NULL);

    int stdin_pipe[2];
    assert(pipe(stdin_pipe) == 0);
    int orig_stdin = dup(STDIN_FILENO);
    dup2(stdin_pipe[0], STDIN_FILENO);

    s_tick_count = 0;

    TuiRuntimeConfig cfg = {
        .raw_mode = 0,
        .output = devnull,
        .on_tick = tick_count_callback,
        .get_tick_timeout_ms = tick_count_timeout,
    };
    TuiRuntime *rt = tui_runtime_create(&wakeup_component, NULL, &cfg);
    assert(rt != NULL);
    s_tick_count_rt = rt;
    s_tick_post_done = 0;

    /* The callback wakes the loop after every dispatch (the nevermore
     * spinner pattern) and is released on the Nth. At a 100 ms ETA,
     * reaching N dispatches takes N*interval ms of wall clock; when
     * the tick fired every loop iteration it returned in microseconds
     * with an astronomically larger count. Measure the wall time and
     * bound the dispatch count, which is the observable difference. */
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    assert(tui_runtime_run(rt) == 0);
    clock_gettime(CLOCK_MONOTONIC, &t1);
    long long elapsed_ms =
        (long long)(t1.tv_sec - t0.tv_sec) * 1000 +
        (t1.tv_nsec - t0.tv_nsec) / 1000000;

    /* 6 dispatches at 100ms ≈ 600ms; a per-iteration tick would
     * deliver them and quit in a few ms. Allow generous slack for
     * loaded CI while still separating the two behaviors by 100x. */
    assert(s_tick_count >= 6);
    assert(elapsed_ms >= 300);

    dup2(orig_stdin, STDIN_FILENO);
    close(orig_stdin);
    close(stdin_pipe[0]);
    close(stdin_pipe[1]);

    s_tick_count_rt = NULL;
    tui_runtime_free(rt);
    fclose(devnull);
}

/* 0 is "due now", not "use 100 ms". The first dispatch (a 100 ms ETA)
 * arms the clock; the next ETA is 0 and must be dispatched in the
 * following iteration, with no wall-clock wait. The old floor read 0 as
 * a 100 ms interval and spun the loop in poll(0) until that much time
 * had passed since the dispatch — the window nevermore's spinner frame
 * deadline lands in whenever another wake pushed its ask late. */
static TuiRuntime *s_zero_eta_rt = NULL;
static int s_zero_eta_count = 0;
static long long s_zero_eta_last_ms = 0;
static long long s_zero_eta_gap_ms = -1;

static int zero_eta_timeout(void *data)
{
    (void)data;
    return s_zero_eta_count == 0 ? 100 : 0;
}

static void zero_eta_tick(void *data)
{
    (void)data;
    long long now = tick_test_now_ms();
    if (s_zero_eta_count == 1)
        s_zero_eta_gap_ms = now - s_zero_eta_last_ms;
    s_zero_eta_last_ms = now;
    s_zero_eta_count++;
    if (s_zero_eta_count >= 2) {
        TuiMsg msg = tui_msg_custom(WAKEUP_MSG_TYPE, NULL);
        tui_runtime_post(s_zero_eta_rt, msg);
    }
}

static void test_zero_eta_fires_now(void)
{
    FILE *devnull = fopen(DEVNULL, "w");
    assert(devnull != NULL);

    int stdin_pipe[2];
    assert(pipe(stdin_pipe) == 0);
    int orig_stdin = dup(STDIN_FILENO);
    dup2(stdin_pipe[0], STDIN_FILENO);

    s_zero_eta_count = 0;
    s_zero_eta_last_ms = 0;
    s_zero_eta_gap_ms = -1;

    TuiRuntimeConfig cfg = {
        .raw_mode = 0,
        .output = devnull,
        .on_tick = zero_eta_tick,
        .get_tick_timeout_ms = zero_eta_timeout,
    };
    TuiRuntime *rt = tui_runtime_create(&wakeup_component, NULL, &cfg);
    assert(rt != NULL);
    s_zero_eta_rt = rt;

    assert(tui_runtime_run(rt) == 0);
    assert(s_zero_eta_count >= 2);
    /* The 0 ETA dispatch waits for the loop, not for a 100 ms floor
     * (the slack covers a loaded runner, not the old behavior). */
    assert(s_zero_eta_gap_ms >= 0);
    assert(s_zero_eta_gap_ms < 60);

    dup2(orig_stdin, STDIN_FILENO);
    close(orig_stdin);
    close(stdin_pipe[0]);
    close(stdin_pipe[1]);

    s_zero_eta_rt = NULL;
    tui_runtime_free(rt);
    fclose(devnull);
}

/* An early wake dispatches nothing: the tick lands on its deadline.
 * The app names a 600 ms deadline; a child writes the wake pipe at 300
 * and 360 ms. The old rate limiter compared "now - last dispatch" with
 * the remaining ETA re-asked at the wake, so the first byte fired the
 * tick at 300 ms — before the deadline it was asked about. */
static TuiRuntime *s_early_rt = NULL;
static long long s_early_deadline_ms = 0;
static long long s_early_fire_ms = 0;
static int s_early_wakes = 0;
static int s_early_pipe[2] = { -1, -1 };

static int early_wake_timeout(void *data)
{
    (void)data;
    long long left = s_early_deadline_ms - tick_test_now_ms();
    if (left <= 0)
        return 0;
    return left > 2147483000LL ? 2147483000 : (int)left;
}

static void early_wake_tick(void *data)
{
    (void)data;
    s_early_fire_ms = tick_test_now_ms();
    TuiMsg msg = tui_msg_custom(WAKEUP_MSG_TYPE, NULL);
    tui_runtime_post(s_early_rt, msg);
}

static size_t early_wake_fill(TuiIoSource *out, size_t cap, void *data)
{
    (void)data;
    if (cap < 1)
        return 0;
    out[0].handle = s_early_pipe[0];
    out[0].flags = TUI_IO_READ;
    return 1;
}

static void early_wake_ready(intptr_t handle, unsigned ready, void *data)
{
    (void)handle;
    (void)ready;
    (void)data;
    unsigned char buf[16];
    while (read(s_early_pipe[0], buf, sizeof(buf)) > 0)
        s_early_wakes++;
}

static void test_tick_ignores_early_wakes(void)
{
    FILE *devnull = fopen(DEVNULL, "w");
    assert(devnull != NULL);

    int stdin_pipe[2];
    assert(pipe(stdin_pipe) == 0);
    int orig_stdin = dup(STDIN_FILENO);
    dup2(stdin_pipe[0], STDIN_FILENO);

    assert(pipe(s_early_pipe) == 0);
    s_early_wakes = 0;
    s_early_fire_ms = 0;

    pid_t child = fork();
    assert(child >= 0);
    if (child == 0) {
        /* The early wakes: two bytes, well before the deadline. */
        close(s_early_pipe[0]);
        usleep(300 * 1000);
        if (write(s_early_pipe[1], "x", 1) != 1)
            _exit(1);
        usleep(60 * 1000);
        if (write(s_early_pipe[1], "x", 1) != 1)
            _exit(1);
        _exit(0);
    }
    close(s_early_pipe[1]);

    s_early_deadline_ms = tick_test_now_ms() + 600;

    TuiRuntimeConfig cfg = {
        .raw_mode = 0,
        .output = devnull,
        .fill_io_sources = early_wake_fill,
        .on_io_ready = early_wake_ready,
        .on_tick = early_wake_tick,
        .get_tick_timeout_ms = early_wake_timeout,
    };
    TuiRuntime *rt = tui_runtime_create(&wakeup_component, NULL, &cfg);
    assert(rt != NULL);
    s_early_rt = rt;

    assert(tui_runtime_run(rt) == 0);

    int status = 0;
    waitpid(child, &status, 0);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);

    /* The wakes arrived (the test measured what it claims), and the
     * tick did not run before its deadline (20 ms of clock rounding). */
    assert(s_early_wakes >= 1);
    assert(s_early_fire_ms > 0);
    assert(s_early_fire_ms >= s_early_deadline_ms - 20);

    dup2(orig_stdin, STDIN_FILENO);
    close(orig_stdin);
    close(stdin_pipe[0]);
    close(stdin_pipe[1]);
    close(s_early_pipe[0]);
    s_early_pipe[0] = -1;

    s_early_rt = NULL;
    tui_runtime_free(rt);
    fclose(devnull);
}

/* ========================================================================
 * The loop paints what it dispatched
 * ======================================================================== */

/* A model the tick mutates directly — nevermore's spinner pattern,
 * minus the self-wake every consumer owes today. The view renders the
 * count, so the captured output records which states were ever
 * painted. */
typedef struct
{
    TuiModel base;
    int count;
} PaintModel;

static TuiInitResult paint_init(void *config)
{
    (void)config;
    PaintModel *m = calloc(1, sizeof(PaintModel));
    m->base.type = 994;
    return tui_init_result_none((TuiModel *)m);
}

static TuiUpdateResult paint_update(TuiModel *model, TuiMsg msg)
{
    (void)model;
    if (msg.type == WAKEUP_MSG_TYPE)
        return tui_update_result(tui_cmd_quit());
    return tui_update_result_none();
}

static TuiView paint_view(const TuiModel *model, DynamicBuffer *out)
{
    char buf[32];
    const PaintModel *m = (const PaintModel *)model;
    snprintf(buf, sizeof(buf), "count %d\r\n", m->count);
    dynamic_buffer_append_str(out, buf);
    TuiView v = tui_view_default(out);
    v.render_mode = TUI_RENDER_INLINE;
    return v;
}

static TuiComponent paint_component = {
    .init = paint_init,
    .update = paint_update,
    .view = paint_view,
    .free = test_free,
};

/* The headline regression: a tick that mutates the model without
 * posting or waking must still reach the terminal. nevermore shipped
 * exactly this bug — a /model picker that opened at a fetch deadline,
 * invisible until the keystroke that revealed it also dismissed it.
 * The initial frame (count 0) and the quit iteration's (count 5) are
 * flushed by explicit sites; the intermediate states exist in the
 * output ONLY if the loop paints the ticks it dispatched. */
static TuiRuntime *s_paint_rt = NULL;
static int s_paint_ticks = 0;

static void paint_tick(void *data)
{
    (void)data;
    PaintModel *m = (PaintModel *)tui_runtime_model(s_paint_rt);
    m->count++;
    s_paint_ticks++;
    if (s_paint_ticks == 5) {
        TuiMsg msg = tui_msg_custom(WAKEUP_MSG_TYPE, NULL);
        tui_runtime_post(s_paint_rt, msg);
    }
}

static int paint_tick_eta(void *data)
{
    (void)data;
    return 30;
}

static void test_loop_paints_a_tick_that_never_wakes_it(void)
{
    FILE *out = tmpfile();
    assert(out != NULL);

    int stdin_pipe[2];
    assert(pipe(stdin_pipe) == 0);
    int orig_stdin = dup(STDIN_FILENO);
    dup2(stdin_pipe[0], STDIN_FILENO);

    s_paint_ticks = 0;
    TuiRuntimeConfig cfg = {
        .raw_mode = 0,
        .output = out,
        .on_tick = paint_tick,
        .get_tick_timeout_ms = paint_tick_eta,
    };
    TuiRuntime *rt = tui_runtime_create(&paint_component, NULL, &cfg);
    assert(rt != NULL);
    s_paint_rt = rt;

    assert(tui_runtime_run(rt) == 0);

    char buf[16384];
    fflush(out);
    rewind(out);
    size_t n = fread(buf, 1, sizeof(buf) - 1, out);
    buf[n] = '\0';

    assert(strstr(buf, "count 1\r") != NULL);
    assert(strstr(buf, "count 3\r") != NULL);
    assert(strstr(buf, "count 5\r") != NULL);

    dup2(orig_stdin, STDIN_FILENO);
    close(orig_stdin);
    close(stdin_pipe[0]);
    close(stdin_pipe[1]);

    s_paint_rt = NULL;
    tui_runtime_free(rt);
    fclose(out);
}

/* One delivery per dispatched iteration, none for an idle one: each
 * tick samples the delivery count, and the gap to the next tick is
 * exactly the bottom flush of the tick's own iteration — a second
 * flush anywhere (the old per-site cadence, or a repaint on an
 * iteration that dispatched nothing, e.g. a poll wake a hair before
 * the deadline) would make a gap of two. */
static TuiRuntime *s_delivery_rt = NULL;
static unsigned long s_delivery_writes[10];
static int s_delivery_samples = 0;

static void delivery_tick(void *data)
{
    (void)data;
    if (s_delivery_samples < 10)
        s_delivery_writes[s_delivery_samples++] =
            s_delivery_rt->out_write_count;
    if (s_delivery_samples == 6) {
        TuiMsg msg = tui_msg_custom(WAKEUP_MSG_TYPE, NULL);
        tui_runtime_post(s_delivery_rt, msg);
    }
}

static int delivery_tick_eta(void *data)
{
    (void)data;
    return 30;
}

static void test_one_delivery_per_dispatched_tick(void)
{
    FILE *out = tmpfile();
    assert(out != NULL);

    int stdin_pipe[2];
    assert(pipe(stdin_pipe) == 0);
    int orig_stdin = dup(STDIN_FILENO);
    dup2(stdin_pipe[0], STDIN_FILENO);

    s_delivery_samples = 0;
    TuiRuntimeConfig cfg = {
        .raw_mode = 0,
        .output = out,
        .on_tick = delivery_tick,
        .get_tick_timeout_ms = delivery_tick_eta,
    };
    TuiRuntime *rt = tui_runtime_create(&paint_component, NULL, &cfg);
    assert(rt != NULL);
    s_delivery_rt = rt;

    assert(tui_runtime_run(rt) == 0);
    assert(s_delivery_samples == 6);

    for (int k = 0; k + 1 < s_delivery_samples; k++)
        assert(s_delivery_writes[k + 1] - s_delivery_writes[k] == 1);

    dup2(orig_stdin, STDIN_FILENO);
    close(orig_stdin);
    close(stdin_pipe[0]);
    close(stdin_pipe[1]);

    s_delivery_rt = NULL;
    tui_runtime_free(rt);
    fclose(out);
}

#endif /* !_WIN32 */

/* Fill returning N entries: three slots survive a full wait cycle.
 * Fds 60–62 are not open — poll reports POLLNVAL, which the runtime
 * maps to READ|WRITE and dispatches to the (tolerant) sink. That is
 * the contract: the runtime never crashes on a consumer's bad fds,
 * and the sink is spurious-wakeup-safe. */
static void test_fill_three_in_run(void)
{
    FILE *devnull = fopen(DEVNULL, "w");
    assert(devnull != NULL);

    int stdin_pipe[2];
    if (pipe(stdin_pipe) == 0) {
        int orig_stdin = dup(STDIN_FILENO);
        dup2(stdin_pipe[0], STDIN_FILENO);

        s_tick_post_done = 0;
        TuiRuntimeConfig cfg = {
            .raw_mode = 0,
            .output = devnull,
            .fill_io_sources = fill_three,
            .on_io_ready = dummy_on_ready,
            .on_tick = tick_post_callback,
            .get_tick_timeout_ms = test_tick_eta_100,
        };
        TuiRuntime *rt = tui_runtime_create(&wakeup_component, NULL, &cfg);
        assert(rt != NULL);
        s_tick_runtime = rt;

        assert(tui_runtime_run(rt) == 0);

        dup2(orig_stdin, STDIN_FILENO);
        close(orig_stdin);
        close(stdin_pipe[0]);
        close(stdin_pipe[1]);

        s_tick_runtime = NULL;
        tui_runtime_free(rt);
    }
    fclose(devnull);
}

/* ========================================================================
 * External-FD subscriptions: two-socket integration
 * (nevermore's whole pattern in miniature)
 *
 * Socket A: non-blocking connect() with WRITE declared → sink fires
 * with WRITE once connect completes → SO_ERROR == 0 → send. Interest
 * then flips to READ by just returning different flags from the next
 * fill — proving the per-wait re-declare contract (no re-arm API).
 *
 * Socket B: server writes while A is mid-flight, READ declared →
 * per-fd dispatch on B independently of A's state.
 * ======================================================================== */

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>

typedef struct
{
    /* A: client connect socket; B: second client socket. */
    int a_fd;
    int b_fd;
    /* Phase markers, asserted after the run. */
    int a_write_ready;   /* sink saw WRITE on a_fd */
    int a_so_error_zero; /* getsockopt(SO_ERROR) == 0 at that moment */
    int a_sent;          /* payload sent after connect completed */
    int a_read_back;     /* read the echoed payload back (post-flip) */
    int b_read;          /* sink saw READ on b_fd and payload drained */
    int done;            /* all phases complete */
} TwoSockState;

static TwoSockState s_two = { 0 };
static int s_two_fill_calls = 0;

/* Server child (forked): accept two connections; for conn A echo one
 * byte; for conn B send one byte immediately. Then exit. Forked, not
 * threaded, to keep the test's link footprint untouched. */
static void two_sock_server_child(int listen_fd)
{
    int a = accept(listen_fd, NULL, NULL);
    if (a < 0)
        _exit(1);
    int b = accept(listen_fd, NULL, NULL);
    if (b < 0) {
        close(a);
        _exit(1);
    }
    close(listen_fd);

    /* Wait for A's payload, echo it; then send B's hello. */
    char c;
    while (recv(a, &c, 1, 0) == 0)
        ; /* spin-wait is fine: single byte, loopback */
    send(a, &c, 1, 0);
    send(b, "!", 1, 0);

    close(a);
    close(b);
    _exit(0);
}

static size_t two_sock_fill(TuiIoSource *out, size_t cap, void *data)
{
    (void)data;
    s_two_fill_calls++;
    size_t n = 0;
    /* Only handle + flags are set: `kind` is left alone on purpose.
     * The runtime hands this array over zeroed, so an unset kind means
     * TUI_SRC_FD — a fill that had to initialize every field would drag
     * the whole struct into every consumer for no reason. (This is also
     * the canary for that guarantee: if the runtime ever stops zeroing,
     * `kind` comes back as stack garbage, the source is skipped, and
     * nothing is ever dispatched.) */
    /* A: WRITE until connect completes AND payload sent; then READ
     * (awaiting the echo). B: READ the whole time. */
    if (!s_two.a_sent) {
        if (n < cap) {
            out[n].handle = s_two.a_fd;
            out[n].flags = TUI_IO_WRITE;
            n++;
        }
    } else if (!s_two.a_read_back) {
        if (n < cap) {
            out[n].handle = s_two.a_fd;
            out[n].flags = TUI_IO_READ;
            n++;
        }
    }
    if (!s_two.b_read && n < cap) {
        out[n].handle = s_two.b_fd;
        out[n].flags = TUI_IO_READ;
        n++;
    }
    return n;
}

static void two_sock_ready(intptr_t handle, unsigned ready, void *data)
{
    int fd = (int)handle;
    (void)data;
    if (fd == s_two.a_fd && (ready & TUI_IO_WRITE)) {
        if (s_two.a_write_ready)
            return; /* spurious wakeup — allowed, ignore */
        int soerr = -1;
        socklen_t sl = sizeof(soerr);
        getsockopt(fd, SOL_SOCKET, SO_ERROR, &soerr, &sl);
        s_two.a_so_error_zero = (soerr == 0);
        s_two.a_write_ready = 1;
        /* Connect completed: send the payload. */
        ssize_t n = send(fd, "x", 1, 0);
        s_two.a_sent = (n == 1);
    } else if (fd == s_two.a_fd && (ready & TUI_IO_READ)) {
        if (s_two.a_sent && !s_two.a_read_back) {
            char c = 0;
            ssize_t n = recv(fd, &c, 1, 0);
            s_two.a_read_back = (n == 1 && c == 'x');
        }
    } else if (fd == s_two.b_fd && (ready & TUI_IO_READ)) {
        if (!s_two.b_read) {
            char c = 0;
            ssize_t n = recv(fd, &c, 1, 0);
            s_two.b_read = (n == 1 && c == '!');
        }
    }

    /* All phases done: quit via posted message. */
    if (s_two.a_write_ready && s_two.a_so_error_zero && s_two.a_sent &&
        s_two.a_read_back && s_two.b_read && !s_two.done) {
        s_two.done = 1;
        TuiMsg msg = tui_msg_custom(WAKEUP_MSG_TYPE, NULL);
        tui_runtime_post(s_tick_runtime, msg);
    }
}

/* Watchdog tick: quit only if the two-socket pattern failed to
 * complete in ~30 ticks (3s) — a deadlock guard, not the exit path
 * (the exit path is two_sock_ready posting the done message). Kept well
 * under the 10s external test watchdog (`scripts/test-watchdog.sh`) so a
 * regression fails here, as a readable assertion, instead of being
 * killed from outside mid-run. */
static int s_two_tick_count = 0;
static void two_sock_tick(void *data)
{
    (void)data;
    if (++s_two_tick_count > 30) {
        TuiMsg msg = tui_msg_custom(WAKEUP_MSG_TYPE, NULL);
        tui_runtime_post(s_tick_runtime, msg);
    }
}

static void test_two_socket_subscriptions(void)
{
    FILE *devnull = fopen(DEVNULL, "w");
    assert(devnull != NULL);

    /* Replace stdin with a pipe so it doesn't EOF under make check */
    int stdin_pipe[2];
    assert(pipe(stdin_pipe) == 0);
    int orig_stdin = dup(STDIN_FILENO);
    dup2(stdin_pipe[0], STDIN_FILENO);

    /* Loopback listener on an ephemeral port. */
    int listen_fd = socket(AF_INET, SOCK_STREAM, 0);
    assert(listen_fd >= 0);
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    assert(bind(listen_fd, (struct sockaddr *)&addr, sizeof(addr)) == 0);
    assert(listen(listen_fd, 4) == 0);
    socklen_t alen = sizeof(addr);
    assert(getsockname(listen_fd, (struct sockaddr *)&addr, &alen) == 0);
    int port = ntohs(addr.sin_port);
    (void)port;

    pid_t server_pid = fork();
    assert(server_pid >= 0);
    if (server_pid == 0)
        two_sock_server_child(listen_fd); /* _exit()s */

    /* Two non-blocking client sockets to the same listener. */
    int a = socket(AF_INET, SOCK_STREAM, 0);
    int b = socket(AF_INET, SOCK_STREAM, 0);
    assert(a >= 0 && b >= 0);
    int fl = fcntl(a, F_GETFL, 0);
    fcntl(a, F_SETFL, fl | O_NONBLOCK);
    fl = fcntl(b, F_GETFL, 0);
    fcntl(b, F_SETFL, fl | O_NONBLOCK);

    int rc = connect(a, (struct sockaddr *)&addr, sizeof(addr));
    assert(rc < 0 && errno == EINPROGRESS);
    rc = connect(b, (struct sockaddr *)&addr, sizeof(addr));
    assert(rc < 0 && (errno == EINPROGRESS || errno == EISCONN));

    memset(&s_two, 0, sizeof(s_two));
    s_two.a_fd = a;
    s_two.b_fd = b;
    s_two_fill_calls = 0;

    s_tick_post_done = 0;
    s_two_tick_count = 0;
    TuiRuntimeConfig cfg = {
        .raw_mode = 0,
        .output = devnull,
        .fill_io_sources = two_sock_fill,
        .on_io_ready = two_sock_ready,
        .on_tick = two_sock_tick, /* deadlock guard only */
        .get_tick_timeout_ms = test_tick_eta_100,
    };
    TuiRuntime *rt = tui_runtime_create(&wakeup_component, NULL, &cfg);
    assert(rt != NULL);
    s_tick_runtime = rt;

    int result = tui_runtime_run(rt);
    assert(result == 0);

    /* The whole pattern held: WRITE on connect completion, SO_ERROR
     * clean, send, interest flip to READ (no re-arm — the fill just
     * returned different flags), echo read back, and B dispatched
     * independently while A was mid-flight. */
    assert(s_two.a_write_ready);
    assert(s_two.a_so_error_zero);
    assert(s_two.a_sent);
    assert(s_two.a_read_back);
    assert(s_two.b_read);
    assert(s_two.done);
    /* Fill is called before EVERY wait (at least once per phase). */
    assert(s_two_fill_calls >= 2);

    int status = 0;
    waitpid(server_pid, &status, 0);
    close(a);
    close(b);

    /* Restore stdin */
    dup2(orig_stdin, STDIN_FILENO);
    close(orig_stdin);
    close(stdin_pipe[0]);
    close(stdin_pipe[1]);

    s_tick_runtime = NULL;
    tui_runtime_free(rt);
    fclose(devnull);
}
#endif /* !_WIN32 */

#ifdef _WIN32
/* ========================================================================
 * TUI_SRC_HANDLE sources: a waitable HANDLE waited on directly
 * ======================================================================== */

/* A TUI_SRC_HANDLE source is put straight into the
 * WaitForMultipleObjects set. The loop cannot know what the handle
 * means, so a signaled (auto-reset) event IS the readiness edge: the
 * loop hands the app the bits it declared. Here the tick signals the
 * event — exactly where an app's pipe-reader thread would. */
#define HSRC_MSG_TYPE (TUI_MSG_CUSTOM_BASE + 201)

static TuiRuntime *s_hsrc_runtime;
static HANDLE s_hsrc_event;
static int s_hsrc_hits;
static int s_hsrc_tick_count;

typedef struct
{
    TuiModel base;
} HsrcModel;

static TuiInitResult hsrc_init(void *config)
{
    (void)config;
    HsrcModel *m = calloc(1, sizeof(HsrcModel));
    m->base.type = 996;
    return tui_init_result_none((TuiModel *)m);
}

static TuiUpdateResult hsrc_update(TuiModel *model, TuiMsg msg)
{
    (void)model;
    if (msg.type == HSRC_MSG_TYPE)
        return tui_update_result(tui_cmd_quit());
    return tui_update_result_none();
}

static TuiComponent hsrc_component = {
    .init = hsrc_init,
    .update = hsrc_update,
    .view = test_view,
    .free = test_free,
};

static size_t hsrc_fill(TuiIoSource *out, size_t cap, void *data)
{
    (void)data;
    if (cap < 1)
        return 0;
    out[0].handle = (intptr_t)s_hsrc_event;
    out[0].flags = TUI_IO_READ;
    out[0].kind = TUI_SRC_HANDLE;
    return 1;
}

static void hsrc_ready(intptr_t handle, unsigned ready, void *data)
{
    (void)data;
    assert((HANDLE)handle == s_hsrc_event);
    assert(ready & TUI_IO_READ);
    s_hsrc_hits++;
    tui_runtime_post(s_hsrc_runtime, tui_msg_custom(HSRC_MSG_TYPE, NULL));
}

static void hsrc_tick(void *data)
{
    (void)data;
    if (s_hsrc_hits == 0)
        SetEvent(s_hsrc_event);
    /* Deadlock guard: a broken dispatch must not hang the suite. */
    if (++s_hsrc_tick_count > 50)
        tui_runtime_post(s_hsrc_runtime, tui_msg_custom(HSRC_MSG_TYPE, NULL));
}

static void test_handle_source_dispatch(void)
{
    FILE *devnull = fopen(DEVNULL, "w");
    assert(devnull != NULL);

    /* Hand the runtime a stdin that never EOFs: a pipe whose write end
     * we hold open. Without this the reader thread sees ReadFile fail
     * (no console when stdin is not a terminal) and the loop quits on
     * the first iteration, before any source can fire. */
    HANDLE rd = NULL, wr = NULL;
    SECURITY_ATTRIBUTES sa = { sizeof(sa), NULL, FALSE };
    assert(CreatePipe(&rd, &wr, &sa, 0));
    HANDLE old_stdin = GetStdHandle(STD_INPUT_HANDLE);
    SetStdHandle(STD_INPUT_HANDLE, rd);

    s_hsrc_event = CreateEvent(NULL, FALSE /* auto-reset */, FALSE, NULL);
    assert(s_hsrc_event != NULL);
    s_hsrc_hits = 0;
    s_hsrc_tick_count = 0;

    TuiRuntimeConfig cfg = {
        .raw_mode = 0,
        .output = devnull,
        .fill_io_sources = hsrc_fill,
        .on_io_ready = hsrc_ready,
        .on_tick = hsrc_tick,
        .get_tick_timeout_ms = test_tick_eta_100,
    };
    TuiRuntime *rt = tui_runtime_create(&hsrc_component, NULL, &cfg);
    assert(rt != NULL);
    s_hsrc_runtime = rt;

    assert(tui_runtime_run(rt) == 0);
    assert(s_hsrc_hits == 1);

    /* Closing rd here is the assertion that run() released its stdin
     * reader thread: the thread parks in a blocking ReadFile(rd), and on
     * real Windows CloseHandle on a pipe with a pending synchronous read
     * waits for that I/O — with wr still open below, it never completes.
     * This is where the suite hung for 20 minutes in CI until the runtime
     * cancelled the read on teardown (2026-09-22); wine cancels the IRP
     * on close instead, which is why it never showed locally. */
    SetStdHandle(STD_INPUT_HANDLE, old_stdin);
    CloseHandle(rd);
    CloseHandle(wr);
    CloseHandle(s_hsrc_event);
    s_hsrc_event = NULL;
    s_hsrc_runtime = NULL;
    tui_runtime_free(rt);
    fclose(devnull);
}

/* ========================================================================
 * TUI_SRC_SOCKET sources: a declared WRITE interest answers "writable
 * NOW" for an ALREADY-CONNECTED socket
 * ======================================================================== */

/* WinSock's FD_WRITE is documented as edge-triggered (recorded when the
 * socket is FIRST connected, or after a send that hit WSAEWOULDBLOCK and
 * a later send succeeded), so a socket that is already connected and has
 * spent that one record — a reused connection, whose previous round
 * consumed the FD_WRITE it was bound with — looks like it can never
 * signal again. MEASURED: it still does. Associating an already-connected
 * socket with FD_WRITE records the event at association time (the
 * rebind branch's "drain any already-pending data" is what delivers it),
 * including on a RE-association after the first record was consumed, so
 * an app that declares WRITE on an idle pooled socket is answered before
 * the first wait. This test pins that fact: nothing is ever signalled
 * here, and the only thing that can produce a dispatch is the
 * association itself. */
#define WWSOCK_MSG_TYPE (TUI_MSG_CUSTOM_BASE + 202)

static TuiRuntime *s_wwsock_runtime;
static SOCKET s_wwsock_client = INVALID_SOCKET;
static int s_wwsock_hits;
static int s_wwsock_tick_count;

typedef struct
{
    TuiModel base;
} WwsockModel;

static TuiInitResult wwsock_init(void *config)
{
    (void)config;
    WwsockModel *m = calloc(1, sizeof(WwsockModel));
    m->base.type = 997;
    return tui_init_result_none((TuiModel *)m);
}

static TuiUpdateResult wwsock_update(TuiModel *model, TuiMsg msg)
{
    (void)model;
    if (msg.type == WWSOCK_MSG_TYPE)
        return tui_update_result(tui_cmd_quit());
    return tui_update_result_none();
}

static TuiComponent wwsock_component = {
    .init = wwsock_init,
    .update = wwsock_update,
    .view = test_view,
    .free = test_free,
};

static size_t wwsock_fill(TuiIoSource *out, size_t cap, void *data)
{
    (void)data;
    if (cap < 1)
        return 0;
    out[0].handle = (intptr_t)s_wwsock_client;
    out[0].flags = TUI_IO_WRITE;
    out[0].kind = TUI_SRC_SOCKET;
    return 1;
}

static void wwsock_ready(intptr_t handle, unsigned ready, void *data)
{
    (void)data;
    assert((SOCKET)handle == s_wwsock_client);
    if (ready & TUI_IO_WRITE) {
        s_wwsock_hits++;
        tui_runtime_post(s_wwsock_runtime,
                         tui_msg_custom(WWSOCK_MSG_TYPE, NULL));
    }
}

static void wwsock_tick(void *data)
{
    (void)data;
    /* Deadlock guard: a broken dispatch must not hang the suite. No
     * event is ever signalled here — the socket is already writable and
     * that is the whole point. */
    if (++s_wwsock_tick_count > 50)
        tui_runtime_post(s_wwsock_runtime,
                         tui_msg_custom(WWSOCK_MSG_TYPE, NULL));
}

static void test_socket_write_interest_on_a_connected_socket(void)
{
    FILE *devnull = fopen(DEVNULL, "w");
    assert(devnull != NULL);

    WSADATA wsa;
    assert(WSAStartup(MAKEWORD(2, 2), &wsa) == 0);

    /* A real loopback peer: listen, connect the client (completes), and
     * hold the accepted socket unused — nothing is ever sent, so no
     * FD_WRITE transition can be recorded for the client. */
    SOCKET listener = socket(AF_INET, SOCK_STREAM, 0);
    assert(listener != INVALID_SOCKET);
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    assert(bind(listener, (struct sockaddr *)&addr, sizeof(addr)) == 0);
    assert(listen(listener, 1) == 0);
    int alen = sizeof(addr);
    assert(getsockname(listener, (struct sockaddr *)&addr, &alen) == 0);

    s_wwsock_client = socket(AF_INET, SOCK_STREAM, 0);
    assert(s_wwsock_client != INVALID_SOCKET);
    assert(connect(s_wwsock_client, (struct sockaddr *)&addr,
                   sizeof(addr)) == 0);
    SOCKET peer = accept(listener, NULL, NULL);
    assert(peer != INVALID_SOCKET);

    /* Simulate the reused connection's history: the socket was bound
     * with READ interest in an earlier round, and the one FD_WRITE
     * WinSock records for a freshly connected socket was consumed then.
     * Re-associating later records nothing more (that is the edge
     * semantics), so only a probe can answer the new WRITE
     * declaration. */
    WSAEVENT spent = WSACreateEvent();
    assert(spent != WSA_INVALID_EVENT);
    assert(WSAEventSelect(s_wwsock_client, spent, FD_READ | FD_CLOSE) == 0);
    WSANETWORKEVENTS ne;
    assert(WSAEnumNetworkEvents(s_wwsock_client, spent, &ne) == 0);

    /* Hand the runtime a stdin that never EOFs (see the HANDLE test). */
    HANDLE rd = NULL, wr = NULL;
    SECURITY_ATTRIBUTES sa = { sizeof(sa), NULL, FALSE };
    assert(CreatePipe(&rd, &wr, &sa, 0));
    HANDLE old_stdin = GetStdHandle(STD_INPUT_HANDLE);
    SetStdHandle(STD_INPUT_HANDLE, rd);

    s_wwsock_hits = 0;
    s_wwsock_tick_count = 0;

    TuiRuntimeConfig cfg = {
        .raw_mode = 0,
        .output = devnull,
        .fill_io_sources = wwsock_fill,
        .on_io_ready = wwsock_ready,
        .on_tick = wwsock_tick,
        .get_tick_timeout_ms = test_tick_eta_100,
    };
    TuiRuntime *rt = tui_runtime_create(&wwsock_component, NULL, &cfg);
    assert(rt != NULL);
    s_wwsock_runtime = rt;

    assert(tui_runtime_run(rt) == 0);
    /* The declaration was answered before any wait: the first binding
     * dispatched WRITE with nothing sent, nothing signalled. */
    assert(s_wwsock_hits == 1);

    SetStdHandle(STD_INPUT_HANDLE, old_stdin);
    CloseHandle(rd);
    CloseHandle(wr);
    s_wwsock_runtime = NULL;
    tui_runtime_free(rt);
    fclose(devnull);

    closesocket(peer);
    closesocket(s_wwsock_client);
    s_wwsock_client = INVALID_SOCKET;
    closesocket(listener);
    WSACloseEvent(spent);
    WSACleanup();
}

/* ========================================================================
 * TUI_SRC_SOCKET sources: a declared READ interest answers data that
 * arrived BEFORE the association
 * ======================================================================== */

/* nevermore's remaining hazard shape: the peer's bytes land between the
 * app's last would-block read and the loop's next binding of the socket
 * (a pooled connection makes that gap real — the request goes out, the
 * answer can follow before the loop re-arms). WinSock records FD_READ
 * when data ARRIVES; the question this pins is whether associating after
 * arrival answers it. The rebind branch's "data may have arrived between
 * connect and this first binding" drain claims it does; if a platform
 * ever stops doing that, this case goes red and the drain needs a level
 * probe (a zero-timeout select for READ) beside it. */
#define RWSOCK_MSG_TYPE (TUI_MSG_CUSTOM_BASE + 203)

static TuiRuntime *s_rwsock_runtime;
static SOCKET s_rwsock_client = INVALID_SOCKET;
static int s_rwsock_hits;
static int s_rwsock_tick_count;

typedef struct
{
    TuiModel base;
} RwsockModel;

static TuiInitResult rwsock_init(void *config)
{
    (void)config;
    RwsockModel *m = calloc(1, sizeof(RwsockModel));
    m->base.type = 998;
    return tui_init_result_none((TuiModel *)m);
}

static TuiUpdateResult rwsock_update(TuiModel *model, TuiMsg msg)
{
    (void)model;
    if (msg.type == RWSOCK_MSG_TYPE)
        return tui_update_result(tui_cmd_quit());
    return tui_update_result_none();
}

static TuiComponent rwsock_component = {
    .init = rwsock_init,
    .update = rwsock_update,
    .view = test_view,
    .free = test_free,
};

static size_t rwsock_fill(TuiIoSource *out, size_t cap, void *data)
{
    (void)data;
    if (cap < 1)
        return 0;
    out[0].handle = (intptr_t)s_rwsock_client;
    out[0].flags = TUI_IO_READ;
    out[0].kind = TUI_SRC_SOCKET;
    return 1;
}

static void rwsock_ready(intptr_t handle, unsigned ready, void *data)
{
    (void)data;
    assert((SOCKET)handle == s_rwsock_client);
    if (ready & TUI_IO_READ) {
        s_rwsock_hits++;
        tui_runtime_post(s_rwsock_runtime,
                         tui_msg_custom(RWSOCK_MSG_TYPE, NULL));
    }
}

static void rwsock_tick(void *data)
{
    (void)data;
    if (++s_rwsock_tick_count > 50)
        tui_runtime_post(s_rwsock_runtime,
                         tui_msg_custom(RWSOCK_MSG_TYPE, NULL));
}

static void test_socket_read_interest_with_pending_data(void)
{
    FILE *devnull = fopen(DEVNULL, "w");
    assert(devnull != NULL);

    WSADATA wsa;
    assert(WSAStartup(MAKEWORD(2, 2), &wsa) == 0);

    SOCKET listener = socket(AF_INET, SOCK_STREAM, 0);
    assert(listener != INVALID_SOCKET);
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    assert(bind(listener, (struct sockaddr *)&addr, sizeof(addr)) == 0);
    assert(listen(listener, 1) == 0);
    int alen = sizeof(addr);
    assert(getsockname(listener, (struct sockaddr *)&addr, &alen) == 0);

    s_rwsock_client = socket(AF_INET, SOCK_STREAM, 0);
    assert(s_rwsock_client != INVALID_SOCKET);
    assert(connect(s_rwsock_client, (struct sockaddr *)&addr,
                   sizeof(addr)) == 0);
    SOCKET peer = accept(listener, NULL, NULL);
    assert(peer != INVALID_SOCKET);

    /* The stale association: an event object that recorded the READ and
     * was never enumerated (a retired slot — the pooled socket's
     * history). The bytes then arrive under THAT association, and the
     * runtime binds its own afterwards: the question is whether the
     * per-socket record survives the re-association. */
    WSAEVENT spent = WSACreateEvent();
    assert(spent != WSA_INVALID_EVENT);
    assert(WSAEventSelect(s_rwsock_client, spent, FD_READ | FD_CLOSE) == 0);

    /* The bytes arrive while NOBODY is waiting: the app's last read had
     * said would-block, the answer came, and only then is the loop told
     * to watch for READ. */
    assert(send(peer, "x", 1, 0) == 1);
    {
        int tries = 0;
        for (;;) {
            fd_set rf;
            FD_ZERO(&rf);
            FD_SET(s_rwsock_client, &rf);
            struct timeval zero;
            zero.tv_sec = 0;
            zero.tv_usec = 0;
            if (select(0, &rf, NULL, NULL, &zero) > 0)
                break; /* pending and still unread */
            assert(++tries < 500);
            Sleep(10);
        }
    }

    /* Hand the runtime a stdin that never EOFs (see the HANDLE test). */
    HANDLE rd = NULL, wr = NULL;
    SECURITY_ATTRIBUTES sa = { sizeof(sa), NULL, FALSE };
    assert(CreatePipe(&rd, &wr, &sa, 0));
    HANDLE old_stdin = GetStdHandle(STD_INPUT_HANDLE);
    SetStdHandle(STD_INPUT_HANDLE, rd);

    s_rwsock_hits = 0;
    s_rwsock_tick_count = 0;

    TuiRuntimeConfig cfg = {
        .raw_mode = 0,
        .output = devnull,
        .fill_io_sources = rwsock_fill,
        .on_io_ready = rwsock_ready,
        .on_tick = rwsock_tick,
        .get_tick_timeout_ms = test_tick_eta_100,
    };
    TuiRuntime *rt = tui_runtime_create(&rwsock_component, NULL, &cfg);
    assert(rt != NULL);
    s_rwsock_runtime = rt;

    assert(tui_runtime_run(rt) == 0);
    assert(s_rwsock_hits == 1);

    SetStdHandle(STD_INPUT_HANDLE, old_stdin);
    CloseHandle(rd);
    CloseHandle(wr);
    s_rwsock_runtime = NULL;
    tui_runtime_free(rt);
    fclose(devnull);

    closesocket(peer);
    closesocket(s_rwsock_client);
    s_rwsock_client = INVALID_SOCKET;
    closesocket(listener);
    WSACloseEvent(spent);
    WSACleanup();
}
#endif /* _WIN32 */

/* ========================================================================
 * TuiView / flush tests
 * ======================================================================== */

#include <nacre/ansi_sequences.h>

/* Component whose view() returns a configurable TuiView. */
static TuiView s_view_to_return = { 0 };
/* Optional content the stub appends before returning its view. */
static const char *s_view_content = NULL;

static TuiInitResult view_stub_init(void *config)
{
    (void)config;
    TestModel *m = calloc(1, sizeof(TestModel));
    m->base.type = 994;
    return tui_init_result_none((TuiModel *)m);
}

static TuiView view_stub_view(const TuiModel *model, DynamicBuffer *out)
{
    (void)model;
    if (s_view_content)
        dynamic_buffer_append_str(out, s_view_content);
    s_view_to_return.layer = out;
    return s_view_to_return;
}

static TuiComponent view_stub_component = {
    .init = view_stub_init,
    .update = noop_update,
    .view = view_stub_view,
    .free = test_free,
};

static void reset_view_stub(void)
{
    TuiView empty = { 0 };
    s_view_to_return = empty;
    s_view_content = NULL;
}

/* --- TuiRenderMode tests --- */

static void test_view_default_render_mode_alt_screen(void)
{
    DynamicBuffer *buf = dynamic_buffer_create(0);
    TuiView v = tui_view_default(buf);
    assert(v.render_mode == TUI_RENDER_ALT_SCREEN);
    dynamic_buffer_destroy(buf);
}

static void test_view_can_set_inline_mode(void)
{
    DynamicBuffer *buf = dynamic_buffer_create(0);
    TuiView v = tui_view_default(buf);
    v.render_mode = TUI_RENDER_INLINE;
    assert(v.render_mode == TUI_RENDER_INLINE);
    dynamic_buffer_destroy(buf);
}

#ifndef _WIN32
static void test_flush_emits_cursor_when_visible(void)
{
    char outbuf[1024];
    FILE *fp = fmemopen(outbuf, sizeof(outbuf), "w");
    assert(fp != NULL);

    TuiRuntimeConfig cfg = { .output = fp };
    TuiRuntime *rt = tui_runtime_create(&view_stub_component, NULL, &cfg);
    assert(rt != NULL);

    reset_view_stub();
    s_view_to_return.cursor = tui_cursor_at(7, 12);
    tui_runtime_flush(rt);
    fflush(fp);

    /* A frame that ends visible carries no visibility byte up front: the
     * caret is only shown, once, after its placement. */
    assert(strstr(outbuf, ANSI_HIDE_CURSOR) == NULL);
    assert(strstr(outbuf, "\x1b[7;12H") != NULL);
    assert(strstr(outbuf, ANSI_SHOW_CURSOR) != NULL);

    const char *cup = strstr(outbuf, "\x1b[7;12H");
    const char *show = strstr(outbuf, ANSI_SHOW_CURSOR);
    assert(cup != NULL && show != NULL && show > cup);

    tui_runtime_free(rt);
    fclose(fp);
}

static void test_flush_keeps_cursor_hidden_when_view_abstains(void)
{
    char outbuf[1024];
    FILE *fp = fmemopen(outbuf, sizeof(outbuf), "w");
    assert(fp != NULL);

    TuiRuntimeConfig cfg = { .output = fp };
    TuiRuntime *rt = tui_runtime_create(&view_stub_component, NULL, &cfg);
    assert(rt != NULL);

    reset_view_stub();
    /* cursor.visible = 0 by default → no SHOW emitted. */
    tui_runtime_flush(rt);
    fflush(fp);

    assert(strstr(outbuf, ANSI_HIDE_CURSOR) != NULL);
    assert(strstr(outbuf, ANSI_SHOW_CURSOR) == NULL);

    tui_runtime_free(rt);
    fclose(fp);
}

static void test_flush_alt_screen_transition(void)
{
    char outbuf[2048];
    FILE *fp = fmemopen(outbuf, sizeof(outbuf), "w");
    assert(fp != NULL);

    TuiRuntimeConfig cfg = { .output = fp };
    TuiRuntime *rt = tui_runtime_create(&view_stub_component, NULL, &cfg);
    assert(rt != NULL);

    /* Frame 1: ALT_SCREEN render mode (the default) with the terminal
     * in the primary buffer → ENTER_ALT_SCREEN emitted. */
    reset_view_stub();
    tui_runtime_flush(rt);
    fflush(fp);
    size_t pos1 = ftell(fp);
    assert(strstr(outbuf, ANSI_ENTER_ALT_SCREEN) != NULL);
    assert(rt->term.in_alt_screen == 1);

    /* Frame 2: same declaration → no transition, no enter sequence. */
    reset_view_stub();
    tui_runtime_flush(rt);
    fflush(fp);
    /* The string after pos1 must NOT contain another ENTER_ALT_SCREEN */
    assert(strstr(outbuf + pos1, ANSI_ENTER_ALT_SCREEN) == NULL);

    /* Frame 3: an INLINE frame → EXIT_ALT_SCREEN emitted (render_mode
     * owns the screen; an inline frame never paints into the alt
     * buffer). */
    size_t pos2 = ftell(fp);
    reset_view_stub();
    s_view_to_return.render_mode = TUI_RENDER_INLINE;
    tui_runtime_flush(rt);
    fflush(fp);
    assert(strstr(outbuf + pos2, ANSI_EXIT_ALT_SCREEN) != NULL);
    assert(rt->term.in_alt_screen == 0);

    tui_runtime_free(rt);
    fclose(fp);
}

static void test_flush_window_title(void)
{
    char outbuf[1024];
    FILE *fp = fmemopen(outbuf, sizeof(outbuf), "w");
    assert(fp != NULL);

    TuiRuntimeConfig cfg = { .output = fp };
    TuiRuntime *rt = tui_runtime_create(&view_stub_component, NULL, &cfg);
    assert(rt != NULL);

    reset_view_stub();
    s_view_to_return.window_title = "hello";
    tui_runtime_flush(rt);
    fflush(fp);

    /* OSC 2 prefix + the title string. */
    assert(strstr(outbuf, "\x1b]2;hello") != NULL);

    tui_runtime_free(rt);
    fclose(fp);
}

static void test_flush_mouse_mode_transition(void)
{
    char outbuf[2048];
    FILE *fp = fmemopen(outbuf, sizeof(outbuf), "w");
    assert(fp != NULL);

    TuiRuntimeConfig cfg = { .output = fp };
    TuiRuntime *rt = tui_runtime_create(&view_stub_component, NULL, &cfg);
    assert(rt != NULL);

    /* Frame 1: enable mouse. */
    reset_view_stub();
    s_view_to_return.mouse_mode = TUI_MOUSE_MODE_CELL_MOTION;
    tui_runtime_flush(rt);
    fflush(fp);
    assert(strstr(outbuf, "\x1b[?1000h") != NULL);
    assert(rt->term.cur_mouse_mode == TUI_MOUSE_MODE_CELL_MOTION);

    /* Frame 2: disable. */
    size_t pos = ftell(fp);
    reset_view_stub();
    s_view_to_return.mouse_mode = TUI_MOUSE_MODE_NONE;
    tui_runtime_flush(rt);
    fflush(fp);
    assert(strstr(outbuf + pos, "\x1b[?1000l") != NULL);
    assert(rt->term.cur_mouse_mode == TUI_MOUSE_MODE_NONE);

    tui_runtime_free(rt);
    fclose(fp);
}

/* --- Inline mode flush tests --- */

static void test_flush_inline_no_alt_screen(void)
{
    char outbuf[2048];
    memset(outbuf, 0, sizeof(outbuf));
    FILE *fp = fmemopen(outbuf, sizeof(outbuf), "w");
    assert(fp != NULL);

    TuiRuntimeConfig cfg = { .output = fp };
    TuiRuntime *rt = tui_runtime_create(&view_stub_component, NULL, &cfg);
    assert(rt != NULL);

    reset_view_stub();
    s_view_to_return.render_mode = TUI_RENDER_INLINE;
    tui_runtime_flush(rt);
    fflush(fp);

    assert(strstr(outbuf, "?1049h") == NULL);

    tui_runtime_free(rt);
    fclose(fp);
}

static void test_flush_inline_first_frame_no_cursor_up(void)
{
    char outbuf[2048];
    memset(outbuf, 0, sizeof(outbuf));
    FILE *fp = fmemopen(outbuf, sizeof(outbuf), "w");
    assert(fp != NULL);

    TuiRuntimeConfig cfg = { .output = fp };
    TuiRuntime *rt = tui_runtime_create(&view_stub_component, NULL, &cfg);
    assert(rt != NULL);

    reset_view_stub();
    s_view_to_return.render_mode = TUI_RENDER_INLINE;
    tui_runtime_flush(rt);
    fflush(fp);

    assert(strstr(outbuf, "\x1b[1A") == NULL);
    assert(strstr(outbuf, "\x1b[0A") == NULL);

    tui_runtime_free(rt);
    fclose(fp);
}

static void test_flush_inline_cursor_up_on_second_flush(void)
{
    char outbuf[4096];
    memset(outbuf, 0, sizeof(outbuf));
    FILE *fp = fmemopen(outbuf, sizeof(outbuf), "w");
    assert(fp != NULL);

    TuiRuntimeConfig cfg = { .output = fp };
    TuiRuntime *rt = tui_runtime_create(&view_stub_component, NULL, &cfg);
    assert(rt != NULL);

    /* Frame 1: inline mode, 2 lines of content */
    reset_view_stub();
    s_view_to_return.render_mode = TUI_RENDER_INLINE;
    tui_runtime_flush(rt);
    /* Simulate 2 lines rendered with cursor on last line (row 1) */
    rt->term.inline_lines_rendered = 2;
    rt->term.inline_cursor_row = 1; /* 0-indexed, cursor on last line */
    fflush(fp);
    size_t pos1 = ftell(fp);

    /* Frame 2: should cursor up 1 line (from row 1 to row 0) */
    reset_view_stub();
    s_view_to_return.render_mode = TUI_RENDER_INLINE;
    tui_runtime_flush(rt);
    fflush(fp);

    assert(strstr(outbuf + pos1, "\x1b[1A") != NULL);

    tui_runtime_free(rt);
    fclose(fp);
}

static void test_flush_inline_emits_erase(void)
{
    char outbuf[4096];
    memset(outbuf, 0, sizeof(outbuf));
    FILE *fp = fmemopen(outbuf, sizeof(outbuf), "w");
    assert(fp != NULL);

    TuiRuntimeConfig cfg = { .output = fp };
    TuiRuntime *rt = tui_runtime_create(&view_stub_component, NULL, &cfg);
    assert(rt != NULL);

    /* Frame 1 */
    reset_view_stub();
    s_view_to_return.render_mode = TUI_RENDER_INLINE;
    tui_runtime_flush(rt);
    rt->term.inline_lines_rendered = 1;
    fflush(fp);
    size_t pos1 = ftell(fp);

    /* Frame 2: should NOT emit ED_TO_END (we rely on per-line EL_TO_END
     * from the textinput view instead, to preserve content above) */
    reset_view_stub();
    s_view_to_return.render_mode = TUI_RENDER_INLINE;
    tui_runtime_flush(rt);
    fflush(fp);

    /* ED (CSI J) should NOT appear — it erases content above the input */
    assert(strstr(outbuf + pos1, "\x1b[J") == NULL);

    tui_runtime_free(rt);
    fclose(fp);
}

static void test_flush_inline_counts_lines(void)
{
    char outbuf[4096];
    memset(outbuf, 0, sizeof(outbuf));
    FILE *fp = fmemopen(outbuf, sizeof(outbuf), "w");
    assert(fp != NULL);

    TuiRuntimeConfig cfg = { .output = fp };
    TuiRuntime *rt = tui_runtime_create(&view_stub_component, NULL, &cfg);
    assert(rt != NULL);

    /* The view_stub writes content via the runtime's view buffer.
     * We need the content to have newlines. The view_stub returns
     * s_view_to_return which has layer = runtime's view_buf.
     * The runtime calls view() which populates the buffer.
     * Since view_stub_view just returns s_view_to_return with the
     * runtime's buffer as layer, we need to pre-populate the buffer.
     * But the runtime clears it before calling view()...
     *
     * Actually, the view_stub_view sets s_view_to_return.layer = out
     * and returns it. The content written to 'out' by the runtime
     * before calling view() is cleared. The view function doesn't
     * write any content. So we need a different approach.
     *
     * Let's just check that inline_lines_rendered is updated to
     * the number of newlines in the content (which is 0 for empty). */
    reset_view_stub();
    s_view_to_return.render_mode = TUI_RENDER_INLINE;
    tui_runtime_flush(rt);

    /* No content → 0 lines rendered (or 1 for the empty line) */
    /* The count should be the number of \n chars in the content */
    assert(rt->term.inline_lines_rendered == 0 || rt->term.inline_lines_rendered == 1);

    tui_runtime_free(rt);
    fclose(fp);
}

/* --- Multi-line content view stub --- */

static TuiView multiline_view(const TuiModel *model, DynamicBuffer *out)
{
    (void)model;
    dynamic_buffer_append_str(out, "line1\nline2\nline3");
    TuiView v = tui_view_default(out);
    v.render_mode = TUI_RENDER_INLINE;
    return v;
}

static TuiComponent multiline_component = {
    .init = view_stub_init,
    .update = noop_update,
    .view = multiline_view,
    .free = test_free,
};

/* #2: line_count = newlines + 1 (visual rows) */
static void test_flush_inline_counts_visual_lines(void)
{
    char outbuf[4096];
    memset(outbuf, 0, sizeof(outbuf));
    FILE *fp = fmemopen(outbuf, sizeof(outbuf), "w");
    assert(fp != NULL);

    TuiRuntimeConfig cfg = { .output = fp };
    TuiRuntime *rt = tui_runtime_create(&multiline_component, NULL, &cfg);
    assert(rt != NULL);

    tui_runtime_flush(rt);
    fflush(fp);

    /* "line1\nline2\nline3" has 2 newlines → 3 visual lines */
    assert(rt->term.inline_lines_rendered == 3);

    tui_runtime_free(rt);
    fclose(fp);
}

/* #1: cursor-up from non-last row uses inline_cursor_row, not N-1 */
static void test_flush_inline_cursor_up_from_non_last_row(void)
{
    char outbuf[8192];
    memset(outbuf, 0, sizeof(outbuf));
    FILE *fp = fmemopen(outbuf, sizeof(outbuf), "w");
    assert(fp != NULL);

    TuiRuntimeConfig cfg = { .output = fp };
    TuiRuntime *rt = tui_runtime_create(&multiline_component, NULL, &cfg);
    assert(rt != NULL);

    tui_runtime_flush(rt);
    fflush(fp);
    assert(rt->term.inline_lines_rendered == 3);
    assert(rt->term.inline_cursor_row == 2);

    /* Simulate cursor on row 0 (user pressed Up) */
    rt->term.inline_cursor_row = 0;
    size_t pos1 = ftell(fp);

    tui_runtime_flush(rt);
    fflush(fp);

    /* Should NOT emit any cursor-up (already on row 0) */
    assert(strstr(outbuf + pos1, "\x1b[1A") == NULL);
    assert(strstr(outbuf + pos1, "\x1b[2A") == NULL);

    tui_runtime_free(rt);
    fclose(fp);
}

/* #1b: cursor-up from middle row (1 of 3) should be 1, not 2 */
static void test_flush_inline_cursor_up_from_middle_row(void)
{
    char outbuf[8192];
    memset(outbuf, 0, sizeof(outbuf));
    FILE *fp = fmemopen(outbuf, sizeof(outbuf), "w");
    assert(fp != NULL);

    TuiRuntimeConfig cfg = { .output = fp };
    TuiRuntime *rt = tui_runtime_create(&multiline_component, NULL, &cfg);
    assert(rt != NULL);

    tui_runtime_flush(rt);
    fflush(fp);
    rt->term.inline_cursor_row = 1;
    size_t pos1 = ftell(fp);

    tui_runtime_flush(rt);
    fflush(fp);

    assert(strstr(outbuf + pos1, "\x1b[1A") != NULL);
    assert(strstr(outbuf + pos1, "\x1b[2A") == NULL);

    tui_runtime_free(rt);
    fclose(fp);
}

/* #4: stale lines erased when content shrinks */
static void test_flush_inline_erases_stale_lines_on_shrink(void)
{
    char outbuf[8192];
    memset(outbuf, 0, sizeof(outbuf));
    FILE *fp = fmemopen(outbuf, sizeof(outbuf), "w");
    assert(fp != NULL);

    TuiRuntimeConfig cfg = { .output = fp };
    TuiRuntime *rt = tui_runtime_create(&multiline_component, NULL, &cfg);
    assert(rt != NULL);

    /* Frame 1: 3 lines */
    tui_runtime_flush(rt);
    fflush(fp);
    assert(rt->term.inline_lines_rendered == 3);

    /* Simulate shrink: set prev state, then flush with empty content */
    rt->term.inline_lines_rendered = 3;
    rt->term.inline_cursor_row = 2;
    size_t pos1 = ftell(fp);

    /* Use view_stub (empty content → 0 lines) */
    TuiRuntime *rt2 = tui_runtime_create(&view_stub_component, NULL, &cfg);
    rt2->term.inline_lines_rendered = 3;
    rt2->term.inline_cursor_row = 2;
    reset_view_stub();
    s_view_to_return.render_mode = TUI_RENDER_INLINE;
    tui_runtime_flush(rt2);
    fflush(fp);

    /* Should emit CUD + \r + EL for the stale lines (never a line
     * feed — a feed at the screen bottom scrolls the frame away). */
    const char *p = outbuf + pos1;
    int count = 0;
    while ((p = strstr(p, "\x1b[1B\r\x1b[K")) != NULL) {
        count++;
        p += 7;
    }
    assert(count >= 2);

    tui_runtime_free(rt);
    tui_runtime_free(rt2);
    fclose(fp);
}

static void test_runtime_inline_lines_starts_zero(void)
{
    char outbuf[256];
    memset(outbuf, 0, sizeof(outbuf));
    FILE *fp = fmemopen(outbuf, sizeof(outbuf), "w");
    assert(fp != NULL);

    TuiRuntimeConfig cfg = { .output = fp, .raw_mode = 0 };
    TuiRuntime *rt = tui_runtime_create(&view_stub_component, NULL, &cfg);
    assert(rt != NULL);
    assert(rt->term.inline_lines_rendered == 0);

    tui_runtime_free(rt);
    fclose(fp);
}

/* --- tui_runtime_finish_inline tests --- */

/* finish_inline from last row: cursor already on last line, should
 * just write \r\n (no cursor-down needed) */
static void test_finish_inline_moves_past_content_from_last_row(void)
{
    char outbuf[4096];
    memset(outbuf, 0, sizeof(outbuf));
    FILE *fp = fmemopen(outbuf, sizeof(outbuf), "w");
    assert(fp != NULL);

    TuiRuntimeConfig cfg = { .output = fp };
    TuiRuntime *rt = tui_runtime_create(&multiline_component, NULL, &cfg);
    assert(rt != NULL);

    /* Render 3 lines, cursor on last row (row 2) */
    tui_runtime_flush(rt);
    fflush(fp);
    assert(rt->term.inline_lines_rendered == 3);
    assert(rt->term.inline_cursor_row == 2);

    size_t pos = ftell(fp);
    tui_runtime_finish_inline(rt);
    fflush(fp);

    /* Should write \r\n (no cursor-down since already on last row) */
    assert(strstr(outbuf + pos, "\r\n") != NULL);
    /* Should NOT emit cursor-down */
    assert(strstr(outbuf + pos, "\x1b[1B") == NULL);
    assert(strstr(outbuf + pos, "\x1b[2B") == NULL);

    tui_runtime_free(rt);
    fclose(fp);
}

/* finish_inline from first row: cursor on row 0 of 3, should
 * cursor-down 2 then write \r\n */
static void test_finish_inline_moves_past_content_from_first_row(void)
{
    char outbuf[4096];
    memset(outbuf, 0, sizeof(outbuf));
    FILE *fp = fmemopen(outbuf, sizeof(outbuf), "w");
    assert(fp != NULL);

    TuiRuntimeConfig cfg = { .output = fp };
    TuiRuntime *rt = tui_runtime_create(&multiline_component, NULL, &cfg);
    assert(rt != NULL);

    tui_runtime_flush(rt);
    fflush(fp);

    /* Simulate cursor on row 0 (user pressed Up) */
    rt->term.inline_cursor_row = 0;
    size_t pos = ftell(fp);
    tui_runtime_finish_inline(rt);
    fflush(fp);

    /* Should cursor-down 2 (from row 0 to row 2) then \r\n */
    assert(strstr(outbuf + pos, "\x1b[2B") != NULL);
    assert(strstr(outbuf + pos, "\r\n") != NULL);

    tui_runtime_free(rt);
    fclose(fp);
}

/* finish_inline resets tracking to 0 so next flush doesn't cursor-up */
static void test_finish_inline_resets_tracking(void)
{
    char outbuf[4096];
    memset(outbuf, 0, sizeof(outbuf));
    FILE *fp = fmemopen(outbuf, sizeof(outbuf), "w");
    assert(fp != NULL);

    TuiRuntimeConfig cfg = { .output = fp };
    TuiRuntime *rt = tui_runtime_create(&multiline_component, NULL, &cfg);
    assert(rt != NULL);

    tui_runtime_flush(rt);
    fflush(fp);
    assert(rt->term.inline_lines_rendered == 3);
    assert(rt->term.inline_cursor_row == 2);

    tui_runtime_finish_inline(rt);

    /* Both should be reset to 0 */
    assert(rt->term.inline_lines_rendered == 0);
    assert(rt->term.inline_cursor_row == 0);

    /* Next flush should NOT cursor-up */
    size_t pos = ftell(fp);
    tui_runtime_flush(rt);
    fflush(fp);
    assert(strstr(outbuf + pos, "\x1b[1A") == NULL);
    assert(strstr(outbuf + pos, "\x1b[2A") == NULL);
    assert(strstr(outbuf + pos, "\x1b[3A") == NULL);

    tui_runtime_free(rt);
    fclose(fp);
}

/* --- tui_runtime_clear_inline tests --- */

/* clear_inline erases the frame in place: cursor-up to frame row 0,
 * EL each rendered row, cursor left at frame row 0 col 0 — the area
 * is free for direct application output (which overwrites the old
 * frame). inline_lines_rendered is KEPT so the next flush's stale-
 * line erase still wipes leftover blank rows below a shrunk frame;
 * only the cursor row resets. */
static void test_clear_inline_erases_frame_and_keeps_lines(void)
{
    char outbuf[8192];
    memset(outbuf, 0, sizeof(outbuf));
    FILE *fp = fmemopen(outbuf, sizeof(outbuf), "w");
    assert(fp != NULL);

    TuiRuntimeConfig cfg = { .output = fp };
    TuiRuntime *rt = tui_runtime_create(&multiline_component, NULL, &cfg);

    /* 3 rendered lines, cursor on row 1 (middle) */
    tui_runtime_flush(rt);
    fflush(fp);
    rt->term.inline_cursor_row = 1;
    size_t pos = ftell(fp);

    tui_runtime_clear_inline(rt);
    fflush(fp);

    /* Cursor-up 1 first (from row 1 to frame row 0), not 2 */
    assert(strncmp(outbuf + pos, "\x1b[1A", 4) == 0);

    /* Three EL erases separated by cursor-DOWN (never \r\n: a line
     * feed at the screen bottom scrolls, skewing the frame geometry),
     * then cursor-up 2 back to frame row 0 (last erase ends on row 2). */
    const char *p = outbuf + pos;
    int el_count = 0;
    while ((p = strstr(p, "\r\x1b[K")) != NULL) {
        el_count++;
        p += 3;
    }
    assert(el_count == 3);
    assert(strstr(outbuf + pos, "\x1b[1B") != NULL);
    assert(strstr(outbuf + pos, "\r\n") == NULL);
    assert(strstr(outbuf + pos, "\x1b[2A") != NULL);

    /* Tracking: lines KEPT, cursor row reset */
    assert(rt->term.inline_lines_rendered == 3);
    assert(rt->term.inline_cursor_row == 0);

    /* Next flush renders at the cursor (frame row 0) — no cursor-up */
    tui_runtime_flush(rt);
    fflush(fp);
    assert(strstr(outbuf + pos, "\x1b[3A") == NULL);

    tui_runtime_free(rt);
    fclose(fp);
}

/* clear_inline keeps prev_lines semantics: after erasing a 3-line
 * frame and printing 1 line of app output, the next flush of a
 * 1-line frame still erases the 2 leftover rows below it. */
static TuiView oneline_view(const TuiModel *model, DynamicBuffer *out)
{
    (void)model;
    dynamic_buffer_append_str(out, "single line frame");
    TuiView v = tui_view_default(out);
    v.render_mode = TUI_RENDER_INLINE;
    return v;
}

static TuiComponent oneline_component = {
    .init = view_stub_init,
    .update = noop_update,
    .view = oneline_view,
    .free = test_free,
};

static void test_clear_inline_stale_erase_still_fires(void)
{
    char outbuf[8192];
    memset(outbuf, 0, sizeof(outbuf));
    FILE *fp = fmemopen(outbuf, sizeof(outbuf), "w");
    assert(fp != NULL);

    TuiRuntimeConfig cfg = { .output = fp };
    TuiRuntime *rt = tui_runtime_create(&multiline_component, NULL, &cfg);

    tui_runtime_flush(rt); /* 3 lines */
    fflush(fp);

    tui_runtime_clear_inline(rt);
    fputs("printed one line\r\n", fp); /* app output, 1 row */
    fflush(fp);
    size_t pos = ftell(fp);

    /* Now a 1-line frame renders below the printed line; tracking
     * still remembers the erased 3 lines (carried over by the app). */
    TuiRuntime *rt2 = tui_runtime_create(&oneline_component, NULL, &cfg);
    rt2->term.inline_lines_rendered = 3; /* carried from the erased frame */
    rt2->term.inline_cursor_row = 0;
    tui_runtime_flush(rt2);
    fflush(fp);

    /* 3 > 1 → two stale rows erased below the new frame, each moved to
     * with cursor-DOWN then \r+EL (never a line feed — see the
     * clear_inline note). */
    const char *q = outbuf + pos;
    int stale = 0;
    while ((q = strstr(q, "\x1b[1B\r\x1b[K")) != NULL) {
        stale++;
        q += 7;
    }
    assert(stale == 2);

    /* The stale-erase walk must contain NO line feed: at the bottom of
     * the screen "\r\n" scrolls, and the cursor-up that follows would
     * be measured against a shifted screen. */
    assert(strstr(outbuf + pos, "\r\n") == NULL);

    tui_runtime_free(rt);
    tui_runtime_free(rt2);
    fclose(fp);
}

/* clear_inline before any inline flush: no-op (nothing to erase),
 * tracking untouched so a later flush renders from row 0. */
static void test_clear_inline_before_first_flush_noop(void)
{
    char outbuf[2048];
    memset(outbuf, 0, sizeof(outbuf));
    FILE *fp = fmemopen(outbuf, sizeof(outbuf), "w");
    assert(fp != NULL);

    TuiRuntimeConfig cfg = { .output = fp, .raw_mode = 0 };
    TuiRuntime *rt = tui_runtime_create(&view_stub_component, NULL, &cfg);

    reset_view_stub();
    s_view_to_return.render_mode = TUI_RENDER_INLINE;
    size_t pos = ftell(fp);
    tui_runtime_clear_inline(rt);
    fflush(fp);

    assert(rt->term.inline_lines_rendered == 0);
    assert(ftell(fp) == pos); /* nothing written */

    tui_runtime_free(rt);
    fclose(fp);
}

/* --- tui_runtime_transcript_write tests --- */

/* transcript_write: erase the 3-line frame, write one line of
 * transcript, then re-render the frame BELOW it — all in one call.
 * The bytes must contain the erase (3 ELs), the transcript line, and
 * the re-rendered frame content, in that order, with no cursor-up
 * between the write and the repaint (the post-write cursor is the
 * repaint's baseline). */
static void test_transcript_write_erases_writes_renders(void)
{
    char outbuf[8192];
    memset(outbuf, 0, sizeof(outbuf));
    FILE *fp = fmemopen(outbuf, sizeof(outbuf), "w");
    assert(fp != NULL);

    TuiRuntimeConfig cfg = { .output = fp };
    TuiRuntime *rt = tui_runtime_create(&multiline_component, NULL, &cfg);

    tui_runtime_flush(rt); /* 3-line frame */
    fflush(fp);
    size_t pos = ftell(fp);

    tui_runtime_transcript_write(rt, "scrollback line\r\n", 17, 0);
    fflush(fp);

    const char *out = outbuf + pos;
    /* 1. The erase fired before the write: 3 EL rows. */
    int el = 0;
    const char *p = out;
    while ((p = strstr(p, "\r\x1b[K")) != NULL) {
        el++;
        p += 3;
    }
    assert(el >= 3);
    /* 2. The transcript line is written. */
    assert(strstr(out, "scrollback line\r\n") != NULL);
    /* 3. The frame re-rendered after the write (its content follows
     * the transcript bytes; line1 must appear twice overall: once in
     * the erased frame region is gone — count occurrences AFTER the
     * transcript line). */
    const char *after = strstr(out, "scrollback line\r\n");
    assert(after != NULL);
    assert(strstr(after, "line1") != NULL);
    assert(strstr(after, "line3") != NULL);
    /* 4. Tracking re-established by the internal flush: 3 lines,
     * cursor row reset (cursor hidden → last row). */
    assert(rt->term.inline_lines_rendered == 3);

    tui_runtime_free(rt);
    fclose(fp);
}

/* transcript_write twice in a row (two steps printing before any
 * external flush): the second call erases exactly the frame the
 * first call re-rendered — no drift, no stranded rows. The second
 * call's erase count must match the re-rendered frame (3 ELs), NOT
 * the pre-write frame plus the transcript rows. */
static void test_transcript_write_twice_no_drift(void)
{
    char outbuf[16384];
    memset(outbuf, 0, sizeof(outbuf));
    FILE *fp = fmemopen(outbuf, sizeof(outbuf), "w");
    assert(fp != NULL);

    TuiRuntimeConfig cfg = { .output = fp };
    TuiRuntime *rt = tui_runtime_create(&multiline_component, NULL, &cfg);

    tui_runtime_flush(rt);
    fflush(fp);
    size_t pos = ftell(fp);

    tui_runtime_transcript_write(rt, "first\r\n", 7, 0);
    tui_runtime_transcript_write(rt, "second\r\n", 8, 0);
    fflush(fp);

    const char *out = outbuf + pos;
    /* Both transcript lines landed, in order. */
    const char *a = strstr(out, "first\r\n");
    const char *b = strstr(out, "second\r\n");
    assert(a != NULL && b != NULL && a < b);
    /* THE invariant the atomic seam exists for: the SECOND call's
     * erase is anchored by a cursor-up from the row the FIRST call's
     * internal flush recorded (the frame's cursor row) — the erase
     * starts at the frame's row 0, not at the post-write cursor. The
     * old clear+write+wakeup protocol had no anchor here: the second
     * clear erased from wherever the untracked write left the cursor
     * (row 0 of ITS OWN stale bookkeeping), stranding rows.
     *
     * Locate the second call's erase: the first up-2 after the last
     * "line3" of the first call's frame re-render. It must clear
     * exactly the frame (3 EL rows), then its walk-back, then the
     * transcript bytes — all before "second". */
    const char *line3 = NULL;
    for (const char *p = a; p < b;) {
        const char *q = strstr(p, "line3");
        if (!q || q >= b)
            break;
        line3 = q;
        p = q + 5;
    }
    assert(line3 != NULL);
    const char *second_erase = strstr(line3, "\x1b[2A");
    assert(second_erase != NULL && second_erase < b);
    const char *second_el = strstr(second_erase, "\r\x1b[K");
    assert(second_el != NULL && second_el < b);
    /* exactly the frame's 3 rows, not the frame plus transcript rows
     * above (drift erases more; a short erase strands rows) */
    int second_els = 0;
    for (const char *p = second_erase; p < b;) {
        const char *q = strstr(p, "\r\x1b[K");
        if (!q || q >= b)
            break;
        second_els++;
        p = q + 3;
    }
    assert(second_els == 3);
    /* The frame's content appears after the LAST transcript line. */
    const char *after = strstr(b, "line1");
    assert(after != NULL);
    /* Tracking still consistent. */
    assert(rt->term.inline_lines_rendered == 3);

    tui_runtime_free(rt);
    fclose(fp);
}

/* transcript_write with no inline frame yet: no erase, bytes pass
 * through, and the frame renders below them. */
static void test_transcript_write_before_first_flush(void)
{
    char outbuf[8192];
    memset(outbuf, 0, sizeof(outbuf));
    FILE *fp = fmemopen(outbuf, sizeof(outbuf), "w");
    assert(fp != NULL);

    TuiRuntimeConfig cfg = { .output = fp };
    TuiRuntime *rt = tui_runtime_create(&multiline_component, NULL, &cfg);

    size_t pos = ftell(fp);
    tui_runtime_transcript_write(rt, "early line\r\n", 12, 0);
    fflush(fp);

    const char *out = outbuf + pos;
    assert(strstr(out, "early line\r\n") != NULL);
    /* No erase loop before the first inline flush (clear_inline is a
     * no-op; nothing rendered yet). */
    assert(strstr(out, "\r\x1b[K\r\n\r\x1b[K") == NULL);
    /* The frame rendered below the early line. */
    const char *after = strstr(out, "early line\r\n");
    assert(strstr(after, "line1") != NULL);

    tui_runtime_free(rt);
    fclose(fp);
}

static void test_stop_inline_moves_cursor_down(void)
{
    char outbuf[2048];
    memset(outbuf, 0, sizeof(outbuf));
    FILE *fp = fmemopen(outbuf, sizeof(outbuf), "w");
    assert(fp != NULL);

    TuiRuntimeConfig cfg = { .output = fp, .raw_mode = 0 };
    TuiRuntime *rt = tui_runtime_create(&view_stub_component, NULL, &cfg);
    assert(rt != NULL);

    /* Simulate inline mode with 2 lines rendered */
    reset_view_stub();
    s_view_to_return.render_mode = TUI_RENDER_INLINE;
    tui_runtime_start(rt);
    tui_runtime_flush(rt);
    rt->term.inline_lines_rendered = 2;

    size_t pos = ftell(fp);
    tui_runtime_stop(rt);
    fflush(fp);

    /* stop() should write \r\n to end the input line */
    assert(strstr(outbuf + pos, "\r\n") != NULL);

    tui_runtime_free(rt);
    fclose(fp);
}

static void test_stop_inline_no_exit_alt_screen(void)
{
    char outbuf[2048];
    memset(outbuf, 0, sizeof(outbuf));
    FILE *fp = fmemopen(outbuf, sizeof(outbuf), "w");
    assert(fp != NULL);

    TuiRuntimeConfig cfg = { .output = fp, .raw_mode = 0 };
    TuiRuntime *rt = tui_runtime_create(&view_stub_component, NULL, &cfg);
    assert(rt != NULL);

    reset_view_stub();
    s_view_to_return.render_mode = TUI_RENDER_INLINE;
    tui_runtime_start(rt);
    tui_runtime_flush(rt);
    tui_runtime_stop(rt);
    fflush(fp);

    assert(strstr(outbuf, "?1049l") == NULL);

    tui_runtime_free(rt);
    fclose(fp);
}

/* A mid-life switch from inline frames to alt frames must leave the
 * runtime on the ALT teardown path. The inline flag used to stay set
 * (the alt branch never cleared it), so stop() took the inline
 * teardown: no alt-buffer exit, a stray \r\n into the alt screen, and
 * no saved-cursor restore. */
static void test_alt_frame_clears_inline_mode(void)
{
    char outbuf[4096];
    memset(outbuf, 0, sizeof(outbuf));
    FILE *fp = fmemopen(outbuf, sizeof(outbuf), "w");
    assert(fp != NULL);

    TuiRuntimeConfig cfg = { .output = fp, .raw_mode = 0 };
    TuiRuntime *rt = tui_runtime_create(&view_stub_component, NULL, &cfg);
    assert(rt != NULL);

    /* Frame 1: inline — the flag is set, the runtime is on the inline
     * teardown path. */
    reset_view_stub();
    s_view_to_return.render_mode = TUI_RENDER_INLINE;
    tui_runtime_start(rt);
    tui_runtime_flush(rt);
    assert(rt->term.in_inline_mode == 1);

    /* Frame 2: alt — the flag is cleared with the switch. */
    size_t pos = ftell(fp);
    reset_view_stub();
    tui_runtime_flush(rt);
    fflush(fp);
    assert(rt->term.in_alt_screen == 1);
    assert(rt->term.in_inline_mode == 0);

    /* stop() then takes the ALT teardown: the buffer is exited and the
     * saved cursor restored — no inline teardown bytes. */
    tui_runtime_stop(rt);
    fflush(fp);
    const char *seg = outbuf + pos;
    assert(strstr(seg, "?1049l") != NULL);
    assert(strstr(seg, DECRC) != NULL);
    assert(strstr(seg, "\r\n") == NULL);

    tui_runtime_free(rt);
    fclose(fp);
}

/* Inline stop() must NOT emit DECRC (ESC 8) — that would restore the
 * cursor to the pre-inline position, erasing any output printed after
 * stop(). Instead, stop writes \r\n to move past the input. */
static void test_stop_inline_no_decrc(void)
{
    char outbuf[2048];
    memset(outbuf, 0, sizeof(outbuf));
    FILE *fp = fmemopen(outbuf, sizeof(outbuf), "w");
    assert(fp != NULL);

    TuiRuntimeConfig cfg = { .output = fp, .raw_mode = 0 };
    TuiRuntime *rt = tui_runtime_create(&view_stub_component, NULL, &cfg);
    assert(rt != NULL);

    reset_view_stub();
    s_view_to_return.render_mode = TUI_RENDER_INLINE;
    tui_runtime_start(rt);
    tui_runtime_flush(rt);
    size_t pos = ftell(fp);
    tui_runtime_stop(rt);
    fflush(fp);

    /* DECRC = ESC 8 = "\0338" — must not appear after the flush */
    assert(strstr(outbuf + pos, "\0338") == NULL);

    tui_runtime_free(rt);
    fclose(fp);
}

/* Inline start() must NOT emit DECSC (ESC 7) — there's no DECRC to
 * match it in stop(). Start should be a no-op for inline mode. */
static void test_start_inline_no_decsc(void)
{
    char outbuf[2048];
    memset(outbuf, 0, sizeof(outbuf));
    FILE *fp = fmemopen(outbuf, sizeof(outbuf), "w");
    assert(fp != NULL);

    TuiRuntimeConfig cfg = { .output = fp, .raw_mode = 0 };
    TuiRuntime *rt = tui_runtime_create(&view_stub_component, NULL, &cfg);
    assert(rt != NULL);

    /* First flush sets in_inline_mode = 1 */
    reset_view_stub();
    s_view_to_return.render_mode = TUI_RENDER_INLINE;
    tui_runtime_flush(rt);
    tui_runtime_stop(rt);

    /* Now start again — should NOT emit DECSC */
    size_t pos = ftell(fp);
    tui_runtime_start(rt);
    fflush(fp);

    /* DECSC = ESC 7 = "\0337" — must not appear */
    assert(strstr(outbuf + pos, "\0337") == NULL);

    tui_runtime_free(rt);
    fclose(fp);
}

/* After stop+start cycle in inline mode, inline_lines_rendered must be 0
 * so the next flush doesn't cursor-up into the old input/output. */
static void test_start_resets_inline_lines_rendered(void)
{
    char outbuf[2048];
    memset(outbuf, 0, sizeof(outbuf));
    FILE *fp = fmemopen(outbuf, sizeof(outbuf), "w");
    assert(fp != NULL);

    TuiRuntimeConfig cfg = { .output = fp, .raw_mode = 0 };
    TuiRuntime *rt = tui_runtime_create(&view_stub_component, NULL, &cfg);
    assert(rt != NULL);

    reset_view_stub();
    s_view_to_return.render_mode = TUI_RENDER_INLINE;
    tui_runtime_start(rt);
    tui_runtime_flush(rt);
    rt->term.inline_lines_rendered = 3; /* simulate 3 lines rendered */
    rt->term.inline_cursor_row = 2;     /* cursor on last line */
    tui_runtime_stop(rt);

    /* After stop, inline_lines_rendered should be 0 */
    assert(rt->term.inline_lines_rendered == 0);

    /* Start again — should still be 0 */
    tui_runtime_start(rt);
    assert(rt->term.inline_lines_rendered == 0);

    /* Next flush should NOT cursor-up (inline_lines_rendered == 0) */
    size_t pos = ftell(fp);
    reset_view_stub();
    s_view_to_return.render_mode = TUI_RENDER_INLINE;
    tui_runtime_flush(rt);
    fflush(fp);
    assert(strstr(outbuf + pos, "\x1b[3A") == NULL);
    assert(strstr(outbuf + pos, "\x1b[1A") == NULL);

    tui_runtime_free(rt);
    fclose(fp);
}

static void test_inline_resize_triggers_repaint(void)
{
    char outbuf[4096];
    memset(outbuf, 0, sizeof(outbuf));
    FILE *fp = fmemopen(outbuf, sizeof(outbuf), "w");
    assert(fp != NULL);

    TuiRuntimeConfig cfg = { .output = fp, .raw_mode = 0 };
    TuiRuntime *rt = tui_runtime_create(&view_stub_component, NULL, &cfg);
    assert(rt != NULL);

    /* Frame 1: inline mode with 2 lines */
    reset_view_stub();
    s_view_to_return.render_mode = TUI_RENDER_INLINE;
    tui_runtime_flush(rt);
    rt->term.inline_lines_rendered = 2;
    rt->term.inline_cursor_row = 1; /* cursor was on last line */
    fflush(fp);
    size_t pos1 = ftell(fp);

    /* Frame 2: after resize, should still cursor-up to repaint */
    reset_view_stub();
    s_view_to_return.render_mode = TUI_RENDER_INLINE;
    tui_runtime_flush(rt);
    fflush(fp);

    /* The second flush should emit cursor-up (1 line, N-1=1) to repaint */
    assert(strstr(outbuf + pos1, "\x1b[1A") != NULL);

    tui_runtime_free(rt);
    fclose(fp);
}

/* A terminal WIDTH change reflows the drawn frame: the old frame must be
 * erased reflow-aware (its physical extent changed), not by the recorded
 * row count, or its top rows are stranded — the "duplicated status line"
 * that reflowing terminals (kitty, portty) show and xterm does not. */
static void test_inline_width_change_erases_reflowed_frame(void)
{
    char outbuf[8192];
    memset(outbuf, 0, sizeof(outbuf));
    FILE *fp = fmemopen(outbuf, sizeof(outbuf), "w");
    assert(fp != NULL);

    TuiRuntimeConfig cfg = { .output = fp };
    TuiRuntime *rt = tui_runtime_create(&view_stub_component, NULL, &cfg);
    assert(rt != NULL);

    /* Frame 1 at 40 cols: a 40-cell row, then a short row; cursor on row 2. */
    reset_view_stub();
    s_view_content = "0000000000000000000000000000000000000000\n\xe2\x9d\xaf hi";
    s_view_to_return.render_mode = TUI_RENDER_INLINE;
    s_view_to_return.cursor = tui_cursor_at(2, 4);
    rt->term_width = 40;
    tui_runtime_flush(rt);
    fflush(fp);
    size_t pos1 = ftell(fp);

    /* Frame 2 after a shrink to 20: the first row reflows to TWO physical
     * rows, so the old frame now spans 3 rows and the cursor sits on
     * physical row 2 (after the two reflowed rows). */
    reset_view_stub();
    s_view_content = "00\n\xe2\x9d\xaf hi";
    s_view_to_return.render_mode = TUI_RENDER_INLINE;
    s_view_to_return.cursor = tui_cursor_at(2, 4);
    rt->term_width = 20;
    tui_runtime_flush(rt);
    fflush(fp);

    const char *out2 = outbuf + pos1;
    /* Up 2 to the reflowed frame's top, erase all 3 physical rows, return
     * to the top. */
    assert(strstr(out2, "\x1b[2A") != NULL);
    assert(strstr(out2, "\r\x1b[K\x1b[1B\r\x1b[K\x1b[1B\r\x1b[K") != NULL);

    tui_runtime_free(rt);
    fclose(fp);
}

/* ========================================================================
 * Terminal capability probe through the real event loop
 * ======================================================================== */

static int s_probe_reply_calls;
static int s_probe_sixel;
static int s_probe_kitty;
static int s_probe_clipboard;

static TuiInitResult probe_loop_init(void *config)
{
    (void)config;
    TestModel *m = calloc(1, sizeof(TestModel));
    m->base.type = 996;
    return tui_init_result_none((TuiModel *)m);
}

/* Never quits on its own: the run ends when stdin hits EOF. */
static TuiUpdateResult probe_loop_update(TuiModel *model, TuiMsg msg)
{
    (void)model;
    (void)msg;
    return tui_update_result_none();
}

static TuiView probe_loop_view(const TuiModel *model, DynamicBuffer *out)
{
    (void)model;
    dynamic_buffer_append_str(out, "p\r\n");
    TuiView v = tui_view_default(out);
    v.probe_terminal = 1;
    return v;
}

static TuiComponent probe_loop_component = {
    .init = probe_loop_init,
    .update = probe_loop_update,
    .view = probe_loop_view,
    .free = test_free,
};

static void probe_loop_on_reply(const TuiTerminalProfile *p, void *data)
{
    (void)data;
    s_probe_reply_calls++;
    s_probe_sixel = p->sixel;
    s_probe_kitty = p->kitty_graphics;
    s_probe_clipboard = p->clipboard_events;
}

/* Run the real loop with `reply` sitting in a stdin pipe; EOF (closing
 * the write end) ends the run, exactly like a terminal that went away.
 * Returns elapsed wall-clock ms. */
static long long probe_loop_run(const char *reply)
{
    int stdin_pipe[2];
    assert(pipe(stdin_pipe) == 0);
    int orig_stdin = dup(STDIN_FILENO);
    dup2(stdin_pipe[0], STDIN_FILENO);

    FILE *out = fopen(DEVNULL, "w");
    assert(out != NULL);

    s_probe_reply_calls = 0;
    s_probe_sixel = 0;
    s_probe_kitty = 0;
    s_probe_clipboard = 0;

    TuiRuntimeConfig cfg = {
        .raw_mode = 0,
        .output = out,
        .on_term_reply = probe_loop_on_reply,
    };
    TuiRuntime *rt = tui_runtime_create(&probe_loop_component, NULL, &cfg);
    assert(rt != NULL);

    /* The reply (or nothing) is already in the pipe. EOF follows. */
    if (reply && *reply)
        assert(write(stdin_pipe[1], reply, strlen(reply)) ==
               (ssize_t)strlen(reply));
    close(stdin_pipe[1]);

    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    assert(tui_runtime_run(rt) == 0);
    clock_gettime(CLOCK_MONOTONIC, &t1);

    /* teardown-time probe check must have fired (guaranteed one-shot) */
    assert(s_probe_reply_calls == 1);

    dup2(orig_stdin, STDIN_FILENO);
    close(orig_stdin);
    close(stdin_pipe[0]);
    tui_runtime_free(rt);
    fclose(out);

    return (long long)(t1.tv_sec - t0.tv_sec) * 1000 +
           (t1.tv_nsec - t0.tv_nsec) / 1000000;
}

/* A real terminal's answers, read through the parser, resolve the probe
 * and fire the callback once. */
static void test_probe_resolves_in_loop(void)
{
    probe_loop_run("\033_Gi=31;OK\033\\\033[?1;2;4c");
    assert(s_probe_reply_calls == 1);
    assert(s_probe_kitty == 1);
    assert(s_probe_sixel == 1);
}

/* The clipboard-events DECRQM answer reaches the profile through the
 * parser, alongside the other answers in the same stream. */
static void test_probe_clipboard_events_in_loop(void)
{
    probe_loop_run("\033_Gi=31;OK\033\\\033[?5522;2$y\033[?1;2;4c");
    assert(s_probe_reply_calls == 1);
    assert(s_probe_clipboard == 1);
}

/* Silence resolves conservatively at EOF — must not hang, and the
 * callback still fires (exactly once). */
static void test_probe_silent_loop_resolves_on_exit(void)
{
    probe_loop_run("");
    assert(s_probe_reply_calls == 1);
    assert(s_probe_kitty == 0 && s_probe_sixel == 0);
}

/* Clipboard paste events through the loop: the view declares them, the
 * runtime enables the mode and parser capture, a pasted event arrives
 * as one TUI_MSG_CLIPBOARD in update, and teardown disables the mode. */
static int s_clip_msgs;
static TuiClipboardKind s_clip_kind;
static char s_clip_data[128];
static char s_clip_pw[128];

static TuiUpdateResult clip_loop_update(TuiModel *model, TuiMsg msg)
{
    (void)model;
    if (msg.type == TUI_MSG_CLIPBOARD) {
        s_clip_msgs++;
        s_clip_kind = msg.data.clip.kind;
        if (msg.data.clip.data)
            snprintf(s_clip_data, sizeof(s_clip_data), "%s",
                     msg.data.clip.data);
        if (msg.data.clip.pw)
            snprintf(s_clip_pw, sizeof(s_clip_pw), "%s", msg.data.clip.pw);
    }
    return tui_update_result_none();
}

static TuiView clip_loop_view(const TuiModel *model, DynamicBuffer *out)
{
    (void)model;
    dynamic_buffer_append_str(out, "c\r\n");
    TuiView v = tui_view_default(out);
    v.clipboard_events = 1;
    return v;
}

static TuiComponent clip_loop_component = {
    .init = probe_loop_init,
    .update = clip_loop_update,
    .view = clip_loop_view,
    .free = test_free,
};

static void test_clipboard_events_in_loop(void)
{
    int stdin_pipe[2];
    assert(pipe(stdin_pipe) == 0);
    int orig_stdin = dup(STDIN_FILENO);
    dup2(stdin_pipe[0], STDIN_FILENO);

    FILE *out = tmpfile();
    assert(out != NULL);
    s_clip_msgs = 0;
    s_clip_kind = 0;
    s_clip_data[0] = '\0';
    s_clip_pw[0] = '\0';

    TuiRuntimeConfig cfg = { .raw_mode = 0, .output = out };
    TuiRuntime *rt = tui_runtime_create(&clip_loop_component, NULL, &cfg);
    assert(rt != NULL);

    const char *ev = "\033]5522;type=read:status=OK:pw="
                     "b3RwLTAxMjM0NTY3ODlhYmNkZWY=\033\\"
                     "\033]5522;type=read:status=DATA:mime=Lg==;"
                     "aW1hZ2UvcG5nIHRleHQvcGxhaW4K\033\\"
                     "\033]5522;type=read:status=DONE\033\\";
    assert(write(stdin_pipe[1], ev, strlen(ev)) == (ssize_t)strlen(ev));
    close(stdin_pipe[1]);

    assert(tui_runtime_run(rt) == 0);
    assert(s_clip_msgs == 1);
    assert(s_clip_kind == TUI_CLIP_TYPES);
    assert(strcmp(s_clip_data, "image/png text/plain") == 0);
    assert(strcmp(s_clip_pw, "otp-0123456789abcdef") == 0);

    fflush(out);
    rewind(out);
    char buf[16384];
    size_t n = fread(buf, 1, sizeof(buf) - 1, out);
    buf[n] = '\0';
    const char *en = strstr(buf, "\033[?5522h");
    const char *dis = strstr(buf, "\033[?5522l");
    assert(en != NULL);
    assert(dis != NULL);
    assert(en < dis);

    dup2(orig_stdin, STDIN_FILENO);
    close(orig_stdin);
    close(stdin_pipe[0]);
    tui_runtime_free(rt);
    fclose(out);
}

#endif /* _WIN32 */

/* ======================================================================== */

/* The declared mask is pushed onto the terminal's stack, once — a
 * steady declaration is not re-sent every frame. */
static void test_kbd_push_carries_declared_flags(void)
{
    FILE *out = tmpfile();
    assert(out != NULL);
    TuiRuntime *rt =
        kbd_rt(out,
               TUI_KBD_KITTY | TUI_KBD_KITTY_ALL_KEYS | TUI_KBD_KITTY_TEXT,
               TUI_RENDER_ALT_SCREEN);
    tui_runtime_flush(rt);
    tui_runtime_flush(rt);

    char buf[8192];
    /* 1 | 8 | 16 = 25 */
    assert(kbd_count(kbd_capture(out, buf, sizeof(buf)), "\033[>25u") == 1);

    tui_runtime_free(rt);
    fclose(out);
}

/* A changed declaration pops the entry it pushed, then pushes the new
 * one — one pop per push, so the terminal's stack is left as we found
 * it — and stop drops the last entry. */
static void test_kbd_change_pops_then_pushes(void)
{
    FILE *out = tmpfile();
    assert(out != NULL);
    TuiRuntime *rt = kbd_rt(out, TUI_KBD_KITTY, TUI_RENDER_ALT_SCREEN);
    tui_runtime_flush(rt);

    char buf[8192];
    assert(strstr(kbd_capture(out, buf, sizeof(buf)), "\033[>1u") != NULL);

    /* The terminal answered the probe: it grants the full tier, so the
     * app upgrades mid-session. */
    KbdModel *m = (KbdModel *)tui_runtime_model(rt);
    m->kbd = TUI_KBD_KITTY | TUI_KBD_KITTY_ALL_KEYS | TUI_KBD_KITTY_TEXT;
    tui_runtime_flush(rt);

    const char *data = kbd_capture(out, buf, sizeof(buf));
    const char *pop = strstr(data, "\033[<u");
    const char *push = strstr(data, "\033[>25u");
    assert(pop != NULL && push != NULL);
    assert(pop < push);

    tui_runtime_stop(rt);
    data = kbd_capture(out, buf, sizeof(buf));
    assert(kbd_count(data, "\033[<u") == 2);

    tui_runtime_free(rt);
    fclose(out);
}

/* Inline mode reconciles the keyboard flags too: the protocol is
 * independent of the screen buffer, and an inline app is exactly the
 * shape that wants Shift+Enter and an unambiguous Esc. The stop path
 * pops what it pushed — a terminal left with our flags would hand the
 * shell CSI u keys after exit. */
static void test_kbd_inline_declares_and_stops(void)
{
    FILE *out = tmpfile();
    assert(out != NULL);
    TuiRuntime *rt = kbd_rt(out, TUI_KBD_KITTY, TUI_RENDER_INLINE);
    tui_runtime_flush(rt);

    char buf[8192];
    assert(strstr(kbd_capture(out, buf, sizeof(buf)), "\033[>1u") != NULL);

    tui_runtime_stop(rt);
    const char *data = kbd_capture(out, buf, sizeof(buf));
    assert(kbd_count(data, "\033[>1u") == 1);
    assert(kbd_count(data, "\033[<u") == 1);

    tui_runtime_free(rt);
    fclose(out);
}

/* A legacy declaration pushes nothing, and neither does a TEXT-only one
 * (associated text is undefined without report-all-keys, so the runtime
 * drops the bit rather than pushing a flag set the terminal cannot
 * honour). Nothing pushed means nothing to pop at stop. */
static void test_kbd_legacy_and_text_only_declare_nothing(void)
{
    FILE *out = tmpfile();
    assert(out != NULL);
    TuiRuntime *rt = kbd_rt(out, TUI_KBD_NONE, TUI_RENDER_ALT_SCREEN);
    tui_runtime_flush(rt);

    char buf[8192];
    const char *data = kbd_capture(out, buf, sizeof(buf));
    assert(strstr(data, "\033[>") == NULL);
    assert(strstr(data, "\033[<") == NULL);

    KbdModel *m = (KbdModel *)tui_runtime_model(rt);
    m->kbd = TUI_KBD_KITTY_TEXT;
    tui_runtime_flush(rt);
    data = kbd_capture(out, buf, sizeof(buf));
    assert(strstr(data, "\033[>") == NULL);

    tui_runtime_stop(rt);
    data = kbd_capture(out, buf, sizeof(buf));
    assert(strstr(data, "\033[<") == NULL);

    tui_runtime_free(rt);
    fclose(out);
}

/* ========================================================================
 * The probe's deadline is the host's policy
 * ======================================================================== */

/* A host that feeds the terminal's own answers owns the ending: with no
 * deadline armed (a negative probe_timeout_ms), the probe stays
 * outstanding across as many flushes as the host takes and ends at
 * tui_runtime_probe_settle — with the replies that arrived. */
static void test_probe_settle_resolves_from_a_fed_reply(void)
{
    FILE *out = tmpfile();
    assert(out != NULL);
    TuiRuntimeConfig cfg = { .output = out, .probe_timeout_ms = -1 };
    TuiRuntime *rt = tui_runtime_create(&view_stub_component, NULL, &cfg);
    assert(rt != NULL);

    reset_view_stub();
    s_view_to_return.probe_terminal = 1;
    tui_runtime_flush(rt);

    /* Declared and outstanding: no verdict yet. */
    const TuiTerminalProfile *p = tui_runtime_terminal_profile(rt);
    assert(!p->resolved);

    /* The terminal's answers, through the runtime's own parser. */
    const char *reply = "\033_Gi=31;OK\033\\\033[?1;2;4c";
    assert(tui_runtime_process_input(rt, (const unsigned char *)reply,
                                     strlen(reply)) == 1);

    /* No deadline means no self-resolution: a flush and a check between
     * the reply and the host's word settle nothing. That is the point —
     * the verdict must follow the answer's arrival, not the first flush
     * after the probe started. */
    tui_runtime_flush(rt);
    tui_runtime_probe_check(rt);
    p = tui_runtime_terminal_profile(rt);
    assert(!p->resolved);

    tui_runtime_probe_settle(rt);
    p = tui_runtime_terminal_profile(rt);
    assert(p->resolved);
    assert(p->kitty_graphics == 1);
    assert(p->sixel == 1);

    /* Settling again is a no-op: one verdict, one callback. */
    tui_runtime_probe_settle(rt);

    tui_runtime_free(rt);
    fclose(out);
}

/* ...while the default (a zeroed config) still waits: a probe whose
 * reply has not landed does not resolve on the first check. The contrast
 * is the point — the deadline follows the config, not the call site. */
static void test_probe_default_deadline_still_waits(void)
{
    FILE *out = tmpfile();
    assert(out != NULL);
    TuiRuntimeConfig cfg = { .output = out };
    TuiRuntime *rt = tui_runtime_create(&view_stub_component, NULL, &cfg);
    assert(rt != NULL);

    reset_view_stub();
    s_view_to_return.probe_terminal = 1;
    tui_runtime_flush(rt);
    tui_runtime_probe_check(rt);

    const TuiTerminalProfile *p = tui_runtime_terminal_profile(rt);
    assert(!p->resolved);

    tui_runtime_free(rt);
    fclose(out);
}

/* The commit gate's guarantee holds under an unarmed deadline too: an
 * outstanding probe that nothing can end is settled rather than awaited,
 * so a staged IMAGE unit cannot be held forever. */
static void test_probe_ensure_settles_an_unarmed_probe(void)
{
    FILE *out = tmpfile();
    assert(out != NULL);
    TuiRuntimeConfig cfg = { .output = out, .probe_timeout_ms = -1 };
    TuiRuntime *rt = tui_runtime_create(&view_stub_component, NULL, &cfg);
    assert(rt != NULL);

    reset_view_stub();
    s_view_to_return.probe_terminal = 1;
    tui_runtime_flush(rt);
    tui_runtime_probe_ensure(rt);

    const TuiTerminalProfile *p = tui_runtime_terminal_profile(rt);
    assert(p->resolved);

    tui_runtime_free(rt);
    fclose(out);
}

/* ========================================================================
 * Cursor-visibility reconcile (the ConPTY strobe fix)
 *
 * A TUI repaints on its own cadence (a spinner tick is 10 Hz). When every
 * frame carries a hide/show pair, a transport that can split a frame's
 * bytes (ConPTY delivers on its own schedule) leaves the emulator showing
 * frames caught with the cursor off — a strobe. Reconciled, a steady
 * declaration emits ZERO visibility bytes, and there is no pair to tear.
 * ======================================================================== */

/* End-of-data offset of everything written so far. */
static long out_end(FILE *out)
{
    fflush(out);
    long pos = ftell(out);
    assert(pos >= 0);
    return pos;
}

/* Inline steady frames (nevermore's shape: cursor declared visible every
 * frame): establishment shows once, hides never; the frames after it carry
 * no ?25 byte at all; only actual transitions emit one. */
static void test_flush_cursor_reconcile_inline_steady(void)
{
    FILE *out = tmpfile();
    assert(out != NULL);
    TuiRuntimeConfig cfg = { .raw_mode = 0, .output = out };
    TuiRuntime *rt = tui_runtime_create(&view_stub_component, NULL, &cfg);
    assert(rt != NULL);
    tui_runtime_start(rt);

    char buf[8192];
    reset_view_stub();
    s_view_content = "frame\r\n";
    s_view_to_return.render_mode = TUI_RENDER_INLINE;
    s_view_to_return.cursor = tui_cursor_at(1, 1);

    /* Frame 1 establishes visibility: exactly one SHOW, no HIDE anywhere,
     * and the show lands in this frame's own bytes. */
    long end0 = out_end(out);
    tui_runtime_flush(rt);
    long end1 = out_end(out);
    const char *seg = kbd_capture(out, buf, sizeof(buf)) + end0;
    assert(kbd_count(seg, ANSI_HIDE_CURSOR) == 0);
    assert(kbd_count(seg, ANSI_SHOW_CURSOR) == 1);
    assert(rt->term.cur_cursor_visible == 1);

    /* The spinner keeps ticking (5 more frames, same declaration): no
     * visibility byte may appear between end1 and the new end. */
    for (int i = 0; i < 5; i++) {
        reset_view_stub();
        s_view_content = "frame\r\n";
        s_view_to_return.render_mode = TUI_RENDER_INLINE;
        s_view_to_return.cursor = tui_cursor_at(1, 1);
        tui_runtime_flush(rt);
        long end2 = out_end(out);
        seg = kbd_capture(out, buf, sizeof(buf)) + end1;
        assert(strstr(seg, "?25") == NULL);
        end1 = end2;
    }

    /* A transition to hidden emits exactly one HIDE (and no SHOW) — before
     * the frame's content moves the caret. */
    reset_view_stub();
    s_view_content = "frame\r\n";
    s_view_to_return.render_mode = TUI_RENDER_INLINE;
    /* cursor.visible = 0 */
    tui_runtime_flush(rt);
    long end3 = out_end(out);
    seg = kbd_capture(out, buf, sizeof(buf)) + end1;
    assert(kbd_count(seg, ANSI_HIDE_CURSOR) == 1);
    assert(kbd_count(seg, ANSI_SHOW_CURSOR) == 0);
    assert(rt->term.cur_cursor_visible == 0);

    /* Steady hidden frames emit nothing either. */
    reset_view_stub();
    s_view_content = "frame\r\n";
    s_view_to_return.render_mode = TUI_RENDER_INLINE;
    tui_runtime_flush(rt);
    long end4 = out_end(out);
    seg = kbd_capture(out, buf, sizeof(buf)) + end3;
    assert(strstr(seg, "?25") == NULL);
    end3 = end4;

    /* Back to visible: one SHOW, no HIDE. */
    reset_view_stub();
    s_view_content = "frame\r\n";
    s_view_to_return.render_mode = TUI_RENDER_INLINE;
    s_view_to_return.cursor = tui_cursor_at(1, 1);
    tui_runtime_flush(rt);
    end4 = out_end(out);
    seg = kbd_capture(out, buf, sizeof(buf)) + end3;
    assert(kbd_count(seg, ANSI_HIDE_CURSOR) == 0);
    assert(kbd_count(seg, ANSI_SHOW_CURSOR) == 1);
    assert(rt->term.cur_cursor_visible == 1);

    /* Stop shows the cursor for the shell (explicit, tracked). */
    tui_runtime_stop(rt);
    seg = kbd_capture(out, buf, sizeof(buf)) + end4;
    assert(kbd_count(seg, ANSI_SHOW_CURSOR) == 1);
    assert(rt->term.cur_cursor_visible == 1);

    tui_runtime_free(rt);
    fclose(out);
}

/* ========================================================================
 * Delivery atomicity: one paint = ONE write
 *
 * The invariant that byte-content tests cannot see. Under ConPTY the
 * presentation boundary IS the write boundary, so a paint that flushes
 * more than once publishes its intermediate cursor positions as frames
 * of their own — the caret hop between the prompt and the last
 * committed row. Assert on
 * rt->out_write_count, not on the bytes a frame carries: 6acd0b5
 * counted torn "?25" pairs (the wrong invariant) and shipped a worse
 * bug than the one it fixed.
 * ======================================================================== */

/* A plain inline frame: exactly one delivery, and the bytes still say
 * what the byte-content tests expect. */
static void test_paint_steady_flush_delivers_once(void)
{
    FILE *out = tmpfile();
    assert(out != NULL);
    TuiRuntimeConfig cfg = { .raw_mode = 0, .output = out };
    TuiRuntime *rt = tui_runtime_create(&view_stub_component, NULL, &cfg);
    assert(rt != NULL);
    tui_runtime_start(rt);

    reset_view_stub();
    s_view_content = "frame\r\n";
    s_view_to_return.render_mode = TUI_RENDER_INLINE;
    s_view_to_return.cursor = tui_cursor_at(1, 1);

    unsigned long before = rt->out_write_count;
    tui_runtime_flush(rt);
    assert(rt->out_write_count - before == 1);
    assert(rt->paint_depth == 0); /* the paint closed */

    /* The spinner keeps ticking: still one write per paint, and the
     * frame's content is there. */
    reset_view_stub();
    s_view_content = "frame\r\n";
    s_view_to_return.render_mode = TUI_RENDER_INLINE;
    s_view_to_return.cursor = tui_cursor_at(1, 1);
    before = rt->out_write_count;
    tui_runtime_flush(rt);
    assert(rt->out_write_count - before == 1);

    tui_runtime_stop(rt);
    tui_runtime_free(rt);
    fclose(out);
}

/* The streaming paint: transcript_write erases the live frame, writes
 * the bytes, and re-renders the live region through a NESTED flush.
 * Three emissions, one delivery — the nested paint must join the
 * enclosing one. */
static void test_paint_transcript_write_delivers_once(void)
{
    FILE *out = tmpfile();
    assert(out != NULL);
    TuiRuntimeConfig cfg = { .raw_mode = 0, .output = out };
    TuiRuntime *rt = tui_runtime_create(&view_stub_component, NULL, &cfg);
    assert(rt != NULL);
    tui_runtime_start(rt);

    reset_view_stub();
    s_view_content = "frame\r\n";
    s_view_to_return.render_mode = TUI_RENDER_INLINE;
    s_view_to_return.cursor = tui_cursor_at(1, 1);
    tui_runtime_flush(rt);

    unsigned long before = rt->out_write_count;
    tui_runtime_transcript_write(rt, "scrollback\r\n", 12, 0);
    assert(rt->out_write_count - before == 1);
    assert(rt->paint_depth == 0);

    /* A partial row (open) is the same paint shape: extend + write +
     * move below + nested repaint, still ONE delivery. */
    before = rt->out_write_count;
    tui_runtime_transcript_write(rt, "chunk", 5, 0);
    assert(rt->out_write_count - before == 1);

    tui_runtime_stop(rt);
    tui_runtime_free(rt);
    fclose(out);
}

/* The erase-only entry point too: a direct clear_inline is a paint of
 * its own (an embedding calls it outside any flush) — one delivery. */
static void test_paint_clear_inline_delivers_once(void)
{
    FILE *out = tmpfile();
    assert(out != NULL);
    TuiRuntimeConfig cfg = { .raw_mode = 0, .output = out };
    TuiRuntime *rt = tui_runtime_create(&view_stub_component, NULL, &cfg);
    assert(rt != NULL);
    tui_runtime_start(rt);

    reset_view_stub();
    s_view_content = "a\r\nb\r\nc\r\n";
    s_view_to_return.render_mode = TUI_RENDER_INLINE;
    s_view_to_return.cursor = tui_cursor_at(1, 1);
    tui_runtime_flush(rt);

    unsigned long before = rt->out_write_count;
    tui_runtime_clear_inline(rt);
    assert(rt->out_write_count - before == 1);

    tui_runtime_stop(rt);
    tui_runtime_free(rt);
    fclose(out);
}

/* One delivery even when the terminal's slice is not stdio's: a pipe (or
 * a console under ConPTY) is delivered through the descriptor, so the
 * stdio buffer cannot split the paint at a row terminator. The bytes
 * must still arrive, in order. */
static void test_paint_delivery_through_a_pipe(void)
{
#ifdef _WIN32
    int fds[2];
    assert(_pipe(fds, 65536, _O_BINARY) == 0);
    FILE *out = _fdopen(fds[1], "wb");
#else
    int fds[2];
    assert(pipe(fds) == 0);
    FILE *out = fdopen(fds[1], "w");
#endif
    assert(out != NULL);

    TuiRuntimeConfig cfg = { .raw_mode = 0, .output = out };
    TuiRuntime *rt = tui_runtime_create(&view_stub_component, NULL, &cfg);
    assert(rt != NULL);

    reset_view_stub();
    s_view_content = "pipe frame\r\n";
    s_view_to_return.render_mode = TUI_RENDER_INLINE;
    s_view_to_return.cursor = tui_cursor_at(1, 1);

    unsigned long before = rt->out_write_count;
    tui_runtime_flush(rt);
    assert(rt->out_write_count - before == 1);

    /* The staged bytes really left: read them back off the pipe. */
    char buf[512];
    memset(buf, 0, sizeof(buf));
#ifdef _WIN32
    int n = _read(fds[0], buf, sizeof(buf) - 1);
#else
    ssize_t n = read(fds[0], buf, sizeof(buf) - 1);
#endif
    assert(n > 0);
    assert(strstr(buf, "pipe frame") != NULL);

    /* A payload bigger than any stdio buffer is the case the descriptor
     * write exists for: one delivery, and every byte intact (not
     * truncated by a buffer-sized chunk). */
    static char big[20000];
    memset(big, 'x', sizeof(big));
    big[sizeof(big) - 3] = '\r';
    big[sizeof(big) - 2] = '\n';
    big[sizeof(big) - 1] = '\0';
    reset_view_stub();
    s_view_content = big;
    s_view_to_return.render_mode = TUI_RENDER_INLINE;
    s_view_to_return.cursor = tui_cursor_at(1, 1);
    before = rt->out_write_count;
    tui_runtime_flush(rt);
    assert(rt->out_write_count - before == 1);

    size_t total = strlen(big) + 1; /* +1: the plan's row-0 anchor CR */
    size_t want_x = total - 2;      /* the anchor, the x run, then \r\n */
    size_t got = 0;
    char sink[4096];
    while (got < total) {
#ifdef _WIN32
        int r = _read(fds[0], sink, sizeof(sink));
#else
        ssize_t r = read(fds[0], sink, sizeof(sink));
#endif
        assert(r > 0);
        for (int i = 0; i < r && got < total; i++, got++) {
            unsigned char c = (unsigned char)sink[i];
            if (got == 0)
                assert(c == '\r'); /* the plan's anchor, not content */
            else if (got < want_x)
                assert(c == 'x');
        }
    }

    tui_runtime_free(rt);
    fclose(out);
#ifdef _WIN32
    _close(fds[0]);
#else
    close(fds[0]);
#endif
}

/* ========================================================================
 * Synchronized output: a paint is bracketed in DECSET 2026
 *
 * The markers are staged with the paint, so they leave in the same ONE
 * write and nothing the application writes can come between them and
 * the bytes they enclose.
 * ======================================================================== */

/* One inline frame through a runtime configured with `mode`; returns
 * the bytes that frame wrote and, through *writes, how many deliveries
 * it took. */
static const char *sync_frame(TuiSyncOutput mode, int answered, char *buf,
                              size_t cap, unsigned long *writes)
{
    FILE *out = tmpfile();
    assert(out != NULL);
    TuiRuntimeConfig cfg = { .raw_mode = 0, .output = out, .sync_output = mode };
    TuiRuntime *rt = tui_runtime_create(&view_stub_component, NULL, &cfg);
    assert(rt != NULL);
    rt->profile.sync_output = answered;
    tui_runtime_start(rt);

    reset_view_stub();
    s_view_content = "frame\r\n";
    s_view_to_return.render_mode = TUI_RENDER_INLINE;
    s_view_to_return.cursor = tui_cursor_at(1, 1);

    long start = out_end(out);
    unsigned long before = rt->out_write_count;
    tui_runtime_flush(rt);
    *writes = rt->out_write_count - before;
    kbd_capture(out, buf, cap);
    memmove(buf, buf + start, strlen(buf + start) + 1);

    tui_runtime_stop(rt);
    tui_runtime_free(rt);
    fclose(out);
    return buf;
}

static void test_sync_output_brackets_one_write(void)
{
    char on[4096], off[4096];
    unsigned long writes_on, writes_off;
    sync_frame(TUI_SYNC_OUTPUT_ON, 0, on, sizeof(on), &writes_on);
    sync_frame(TUI_SYNC_OUTPUT_OFF, 0, off, sizeof(off), &writes_off);

    assert(writes_on == 1 && writes_off == 1);
    size_t n = strlen(on), b = strlen(ANSI_SYNC_BEGIN), e = strlen(ANSI_SYNC_END);
    assert(strncmp(on, ANSI_SYNC_BEGIN, b) == 0);
    assert(n >= b + e && strcmp(on + n - e, ANSI_SYNC_END) == 0);
    assert(kbd_count(on, ANSI_SYNC_BEGIN) == 1 && kbd_count(on, ANSI_SYNC_END) == 1);
    /* Between the markers: exactly the bytes of the unbracketed frame. */
    assert(n - b - e == strlen(off));
    assert(memcmp(on + b, off, strlen(off)) == 0);
}

/* Unprobed, not told, and not a terminal: the bytes are unchanged, even
 * when the environment names a terminal that supports the mode. */
static void test_sync_output_auto_needs_a_terminal_or_an_answer(void)
{
    char buf[4096];
    unsigned long writes;
    const char *saved = getenv("TERM");
    char *term = saved ? strdup(saved) : NULL;
    setenv("TERM", "xterm-kitty", 1);

    sync_frame(TUI_SYNC_OUTPUT_AUTO, 0, buf, sizeof(buf), &writes);
    assert(kbd_count(buf, ANSI_SYNC_BEGIN) == 0);

    /* The probe's DECRQM answer turns it on. */
    sync_frame(TUI_SYNC_OUTPUT_AUTO, 1, buf, sizeof(buf), &writes);
    assert(kbd_count(buf, ANSI_SYNC_BEGIN) == 1);
    assert(kbd_count(buf, ANSI_SYNC_END) == 1);

    /* An explicit OFF beats the answer. */
    sync_frame(TUI_SYNC_OUTPUT_OFF, 1, buf, sizeof(buf), &writes);
    assert(kbd_count(buf, ANSI_SYNC_BEGIN) == 0);

    if (term)
        setenv("TERM", term, 1);
    else
        unsetenv("TERM");
    free(term);
}

/* A commit pass nests paints; the markers frame the outermost one. */
static void test_sync_output_nested_paints_share_one_pair(void)
{
    FILE *out = tmpfile();
    assert(out != NULL);
    TuiRuntimeConfig cfg = { .raw_mode = 0,
                             .output = out,
                             .sync_output = TUI_SYNC_OUTPUT_ON };
    TuiRuntime *rt = tui_runtime_create(&view_stub_component, NULL, &cfg);
    assert(rt != NULL);
    tui_runtime_start(rt);

    reset_view_stub();
    s_view_content = "frame\r\n";
    s_view_to_return.render_mode = TUI_RENDER_INLINE;
    s_view_to_return.cursor = tui_cursor_at(1, 1);
    tui_runtime_flush(rt);

    long start = out_end(out);
    unsigned long before = rt->out_write_count;
    tui_runtime_transcript_write(rt, "scrollback\r\n", 12, 0);
    assert(rt->out_write_count - before == 1);

    char buf[8192];
    const char *seg = kbd_capture(out, buf, sizeof(buf)) + start;
    assert(strncmp(seg, ANSI_SYNC_BEGIN, strlen(ANSI_SYNC_BEGIN)) == 0);
    assert(kbd_count(seg, ANSI_SYNC_BEGIN) == 1);
    assert(kbd_count(seg, ANSI_SYNC_END) == 1);
    assert(strstr(seg, "scrollback") != NULL);

    tui_runtime_stop(rt);
    tui_runtime_free(rt);
    fclose(out);
}

/* A paint that emits nothing leaves no markers behind. */
static void test_sync_output_empty_paint_writes_nothing(void)
{
    FILE *out = tmpfile();
    assert(out != NULL);
    TuiRuntimeConfig cfg = { .raw_mode = 0,
                             .output = out,
                             .sync_output = TUI_SYNC_OUTPUT_ON };
    TuiRuntime *rt = tui_runtime_create(&view_stub_component, NULL, &cfg);
    assert(rt != NULL);

    long start = out_end(out);
    tui_runtime_clear_inline(rt); /* no frame is up: nothing to erase */
    assert(out_end(out) == start);

    tui_runtime_free(rt);
    fclose(out);
}

/* A screen-buffer swap (1049h/l) restores a visibility nacre never set, so
 * the tracked state is forgotten and the next frame re-establishes it with
 * an explicit byte. */
static void test_flush_cursor_alt_swap_reestablishes(void)
{
    FILE *out = tmpfile();
    assert(out != NULL);
    TuiRuntimeConfig cfg = { .raw_mode = 0, .output = out };
    TuiRuntime *rt = tui_runtime_create(&view_stub_component, NULL, &cfg);
    assert(rt != NULL);

    char buf[8192];

    /* Frame 1 (inline, primary buffer, cursor visible): one SHOW, no
     * HIDE. */
    reset_view_stub();
    s_view_content = "x\r\n";
    s_view_to_return.render_mode = TUI_RENDER_INLINE;
    s_view_to_return.cursor = tui_cursor_at(3, 4);
    long end0 = out_end(out);
    tui_runtime_flush(rt);
    long end1 = out_end(out);
    const char *seg = kbd_capture(out, buf, sizeof(buf)) + end0;
    assert(kbd_count(seg, ANSI_HIDE_CURSOR) == 0);
    assert(kbd_count(seg, ANSI_SHOW_CURSOR) == 1);

    /* Frame 2 switches to the alt screen (an ALT_SCREEN frame with the
     * terminal in the primary buffer): the swap restores a visibility
     * nacre never set, so the frame re-establishes it — one SHOW in
     * this frame's bytes, still no HIDE. */
    reset_view_stub();
    s_view_content = "x\r\n";
    s_view_to_return.cursor = tui_cursor_at(3, 4);
    tui_runtime_flush(rt);
    long end2 = out_end(out);
    seg = kbd_capture(out, buf, sizeof(buf)) + end1;
    assert(strstr(seg, ANSI_ENTER_ALT_SCREEN) != NULL);
    assert(kbd_count(seg, ANSI_HIDE_CURSOR) == 0);
    assert(kbd_count(seg, ANSI_SHOW_CURSOR) == 1);
    assert(rt->term.cur_cursor_visible == 1);

    /* Frame 3, same declaration: no visibility bytes at all. */
    reset_view_stub();
    s_view_content = "x\r\n";
    s_view_to_return.cursor = tui_cursor_at(3, 4);
    tui_runtime_flush(rt);
    seg = kbd_capture(out, buf, sizeof(buf)) + end2;
    assert(strstr(seg, "?25") == NULL);

    tui_runtime_free(rt);
    fclose(out);
}

/* ========================================================================
 * Width model installation
 * ======================================================================== */

typedef struct
{
    TuiModel base;
} WidthModel;

static TuiWidthModel s_init_width_model;
static int s_init_ran;

static TuiInitResult width_model_init(void *config)
{
    (void)config;
    s_init_ran = 1;
    s_init_width_model = tui_width_model();
    WidthModel *m = calloc(1, sizeof(WidthModel));
    if (!m)
        return tui_init_result_none(NULL);
    m->base.type = 998;
    return tui_init_result_none((TuiModel *)m);
}

static TuiUpdateResult width_model_update(TuiModel *model, TuiMsg msg)
{
    (void)model;
    (void)msg;
    return tui_update_result_none();
}

static TuiView width_model_view(const TuiModel *model, DynamicBuffer *out)
{
    (void)model;
    dynamic_buffer_append_str(out, "x\r\n");
    return tui_view_default(out);
}

static void width_model_free(TuiModel *model)
{
    free(model);
}

static TuiComponent width_model_component = {
    .init = width_model_init,
    .update = width_model_update,
    .view = width_model_view,
    .free = width_model_free,
};

static TuiInitResult fail_init(void *config)
{
    (void)config;
    s_init_ran = 1;
    return tui_init_result_none(NULL);
}

static TuiUpdateResult fail_update(TuiModel *model, TuiMsg msg)
{
    (void)model;
    (void)msg;
    return tui_update_result_none();
}

static TuiView fail_view(const TuiModel *model, DynamicBuffer *out)
{
    (void)model;
    dynamic_buffer_append_str(out, "x\r\n");
    return tui_view_default(out);
}

static void fail_free(TuiModel *model)
{
    free(model);
}

static TuiComponent fail_component = {
    .init = fail_init,
    .update = fail_update,
    .view = fail_view,
    .free = fail_free,
};

static void env_set(const char *name, const char *value)
{
#ifdef _WIN32
    _putenv_s(name, value ? value : "");
#else
    if (value)
        setenv(name, value, 1);
    else
        unsetenv(name);
#endif
}

static void env_save(const char *name, char *buf, size_t cap, int *had)
{
    const char *v = getenv(name);
    *had = v != NULL;
    if (v)
        snprintf(buf, cap, "%s", v);
    else
        buf[0] = '\0';
}

static void env_restore(const char *name, const char *value, int had)
{
    env_set(name, had ? value : NULL);
}

/* The model is installed BEFORE init(), so a component that composes (and
 * measures) eagerly inside init sees the terminal's rule, and it stays
 * pinned for the runtime's life. */
static void test_width_model_explicit_before_init(void)
{
    assert(tui_width_model_set(TUI_WIDTH_MODEL_GRID) == 1);

    FILE *out = tmpfile();
    assert(out != NULL);
    TuiRuntimeConfig cfg = { .raw_mode = 0,
                             .output = out,
                             .width_model = TUI_WIDTH_MODEL_UTS51 };
    s_init_ran = 0;
    TuiRuntime *rt = tui_runtime_create(&width_model_component, NULL, &cfg);
    assert(rt != NULL);
    assert(s_init_ran);
    assert(s_init_width_model == TUI_WIDTH_MODEL_UTS51);
    assert(tui_width_model() == TUI_WIDTH_MODEL_UTS51);
    assert(rt->width_model == TUI_WIDTH_MODEL_UTS51);
    assert(rt->owns_width_model_pin == 1);

    /* Committed geometry depends on the model: a live runtime refuses a
     * change. */
    assert(tui_width_model_set(TUI_WIDTH_MODEL_GRID) == 0);
    assert(tui_width_model() == TUI_WIDTH_MODEL_UTS51);

    tui_runtime_free(rt);
    assert(tui_width_model() == TUI_WIDTH_MODEL_GRID);
    fclose(out);
}

/* AUTO resolves from the environment before init: portty in the TERM is
 * the UTS51 contract. */
static void test_width_model_auto_detects_before_init(void)
{
    const char *names[] = { "TERM", "TMUX", "KITTY_WINDOW_ID", "PORTTY",
                            "PORTTY_WIDTH" };
    char saved[5][256];
    int had[5];
    for (size_t i = 0; i < 5; i++)
        env_save(names[i], saved[i], sizeof(saved[i]), &had[i]);

    env_set("TERM", "portty-vty-256color");
    env_set("TMUX", NULL);
    env_set("KITTY_WINDOW_ID", NULL);
    env_set("PORTTY", NULL);
    env_set("PORTTY_WIDTH", NULL);

    assert(tui_width_model_set(TUI_WIDTH_MODEL_GRID) == 1);
    FILE *out = tmpfile();
    assert(out != NULL);
    TuiRuntimeConfig cfg = { .raw_mode = 0, .output = out }; /* AUTO */
    s_init_ran = 0;
    TuiRuntime *rt = tui_runtime_create(&width_model_component, NULL, &cfg);
    assert(rt != NULL);
    assert(s_init_ran);
    assert(s_init_width_model == TUI_WIDTH_MODEL_UTS51);
    assert(rt->width_model == TUI_WIDTH_MODEL_UTS51);

    /* And the same environment under tmux is the grid: the multiplexer
     * owns the grid, not the terminal behind it. */
    tui_runtime_free(rt);
    fclose(out);
    assert(tui_width_model() == TUI_WIDTH_MODEL_GRID);

    env_set("TMUX", "/tmp/tmux-1000/default,123,0");
    out = tmpfile();
    assert(out != NULL);
    cfg.output = out;
    s_init_ran = 0;
    rt = tui_runtime_create(&width_model_component, NULL, &cfg);
    assert(rt != NULL);
    assert(s_init_width_model == TUI_WIDTH_MODEL_GRID);
    tui_runtime_free(rt);
    fclose(out);

    for (size_t i = 0; i < 5; i++)
        env_restore(names[i], saved[i], had[i]);
    assert(tui_width_model_set(TUI_WIDTH_MODEL_GRID) == 1);
}

/* Kitty's terminfo name selects its own model, installed before init. */
static void test_width_model_auto_detects_kitty(void)
{
    const char *names[] = { "TERM", "TMUX", "KITTY_WINDOW_ID", "PORTTY",
                            "PORTTY_WIDTH" };
    char saved[5][256];
    int had[5];
    for (size_t i = 0; i < 5; i++)
        env_save(names[i], saved[i], sizeof(saved[i]), &had[i]);

    env_set("TERM", "xterm-kitty");
    env_set("TMUX", NULL);
    env_set("KITTY_WINDOW_ID", NULL);
    env_set("PORTTY", NULL);
    env_set("PORTTY_WIDTH", NULL);

    assert(tui_width_model_set(TUI_WIDTH_MODEL_GRID) == 1);
    FILE *out = tmpfile();
    assert(out != NULL);
    TuiRuntimeConfig cfg = { .raw_mode = 0, .output = out }; /* AUTO */
    s_init_ran = 0;
    TuiRuntime *rt = tui_runtime_create(&width_model_component, NULL, &cfg);
    assert(rt != NULL);
    assert(s_init_ran);
    assert(s_init_width_model == TUI_WIDTH_MODEL_KITTY);
    assert(rt->width_model == TUI_WIDTH_MODEL_KITTY);

    tui_runtime_free(rt);
    fclose(out);
    for (size_t i = 0; i < 5; i++)
        env_restore(names[i], saved[i], had[i]);
    assert(tui_width_model_set(TUI_WIDTH_MODEL_GRID) == 1);
}

/* A second live runtime cannot re-model the process: it joins the model
 * already in force (and does not own the pin, so it does not restore it
 * on free). */
static void test_width_model_second_runtime_joins(void)
{
    assert(tui_width_model_set(TUI_WIDTH_MODEL_GRID) == 1);
    FILE *out1 = tmpfile(), *out2 = tmpfile();
    assert(out1 && out2);

    TuiRuntimeConfig cfg1 = { .raw_mode = 0,
                              .output = out1,
                              .width_model = TUI_WIDTH_MODEL_UTS51 };
    TuiRuntime *rt1 = tui_runtime_create(&width_model_component, NULL, &cfg1);
    assert(rt1 != NULL);
    assert(rt1->owns_width_model_pin == 1);

    TuiRuntimeConfig cfg2 = { .raw_mode = 0,
                              .output = out2,
                              .width_model = TUI_WIDTH_MODEL_GRID };
    TuiRuntime *rt2 = tui_runtime_create(&width_model_component, NULL, &cfg2);
    assert(rt2 != NULL);
    assert(rt2->owns_width_model_pin == 0);
    assert(rt2->width_model == TUI_WIDTH_MODEL_UTS51);

    tui_runtime_free(rt2);
    assert(tui_width_model() == TUI_WIDTH_MODEL_UTS51); /* rt1 still owns */
    tui_runtime_free(rt1);
    assert(tui_width_model() == TUI_WIDTH_MODEL_GRID);
    fclose(out1);
    fclose(out2);
}

/* A failed init must not leak the pin: the next runtime can install its
 * own model. */
static void test_width_model_failed_create_restores(void)
{
    assert(tui_width_model_set(TUI_WIDTH_MODEL_GRID) == 1);
    TuiRuntimeConfig cfg = { .raw_mode = 0,
                             .output = tmpfile(),
                             .width_model = TUI_WIDTH_MODEL_UTS51 };
    assert(cfg.output != NULL);
    s_init_ran = 0;
    TuiRuntime *rt = tui_runtime_create(&fail_component, NULL, &cfg);
    assert(rt == NULL);
    assert(s_init_ran);
    assert(tui_width_model() == TUI_WIDTH_MODEL_GRID);
    assert(tui_width_model_set(TUI_WIDTH_MODEL_UTS51) == 1); /* not pinned */
    assert(tui_width_model_set(TUI_WIDTH_MODEL_GRID) == 1);
    fclose(cfg.output);
}

int main(void)
{
    printf("runtime tests:\n");
    RUN_TEST(test_config_stores_callbacks);
    RUN_TEST(test_start_idempotent);
    RUN_TEST(test_stop_idempotent);
    RUN_TEST(test_start_stop_cycle);
    RUN_TEST(test_get_dimensions);
    RUN_TEST(test_kbd_push_carries_declared_flags);
    RUN_TEST(test_kbd_change_pops_then_pushes);
    RUN_TEST(test_kbd_inline_declares_and_stops);
    RUN_TEST(test_kbd_legacy_and_text_only_declare_nothing);
    RUN_TEST(test_probe_settle_resolves_from_a_fed_reply);
    RUN_TEST(test_probe_default_deadline_still_waits);
    RUN_TEST(test_probe_ensure_settles_an_unarmed_probe);
    RUN_TEST(test_flush_cursor_reconcile_inline_steady);
    RUN_TEST(test_flush_cursor_alt_swap_reestablishes);
    RUN_TEST(test_paint_steady_flush_delivers_once);
    RUN_TEST(test_paint_transcript_write_delivers_once);
    RUN_TEST(test_paint_clear_inline_delivers_once);
    RUN_TEST(test_paint_delivery_through_a_pipe);
    RUN_TEST(test_sync_output_brackets_one_write);
    RUN_TEST(test_sync_output_auto_needs_a_terminal_or_an_answer);
    RUN_TEST(test_sync_output_nested_paints_share_one_pair);
    RUN_TEST(test_sync_output_empty_paint_writes_nothing);
    RUN_TEST(test_width_model_explicit_before_init);
    RUN_TEST(test_width_model_auto_detects_before_init);
    RUN_TEST(test_width_model_auto_detects_kitty);
    RUN_TEST(test_width_model_second_runtime_joins);
    RUN_TEST(test_width_model_failed_create_restores);
    RUN_TEST(test_get_dimensions_null);
    RUN_TEST(test_null_callbacks_in_config);
    RUN_TEST(test_default_config_raw_mode);
    RUN_TEST(test_window_size_message);
    RUN_TEST(test_runtime_quit);
    RUN_TEST(test_started_initially_zero);

    /* Scheduling API tests */
    RUN_TEST(test_queue_initialized);
    RUN_TEST(test_post_and_drain);
    RUN_TEST(test_schedule_and_drain);
    RUN_TEST(test_drain_empty);
    RUN_TEST(test_drain_null);
    RUN_TEST(test_post_null);
    RUN_TEST(test_schedule_null);
    RUN_TEST(test_post_ordering);
    RUN_TEST(test_post_from_update_is_delivered_by_the_next_round);
    RUN_TEST(test_commands_before_messages);
    RUN_TEST(test_queue_growth);
    RUN_TEST(test_schedule_quit);
    RUN_TEST(test_free_with_pending_commands);
    RUN_TEST(test_double_drain);

#ifndef _WIN32
    RUN_TEST(test_runtime_run_immediate_quit);
    RUN_TEST(test_a_ticks_post_is_delivered_by_the_next_turn);
    RUN_TEST(test_tick_follows_the_configured_interval);
    RUN_TEST(test_zero_eta_fires_now);
    RUN_TEST(test_tick_ignores_early_wakes);
    RUN_TEST(test_loop_paints_a_tick_that_never_wakes_it);
    RUN_TEST(test_one_delivery_per_dispatched_tick);
    RUN_TEST(test_lone_esc_is_escape_after_timeout);
    RUN_TEST(test_esc_sequence_in_time_is_not_escape);
#ifndef _WIN32
    RUN_TEST(test_run_delivers_lone_esc);
    RUN_TEST(test_tick_without_an_eta_is_never_due);
#endif
    RUN_TEST(test_fill_zero_in_run);
    RUN_TEST(test_fill_overflow_clamps);
    RUN_TEST(test_fill_three_in_run);
    RUN_TEST(test_two_socket_subscriptions);
#endif

#ifdef _WIN32
    RUN_TEST(test_handle_source_dispatch);
    RUN_TEST(test_socket_write_interest_on_a_connected_socket);
    RUN_TEST(test_socket_read_interest_with_pending_data);
#endif

    /* TuiRenderMode tests (cross-platform — no fmemopen needed) */
    RUN_TEST(test_view_default_render_mode_alt_screen);
    RUN_TEST(test_view_can_set_inline_mode);

    /* TuiView / flush tests (require fmemopen — POSIX only) */
#ifndef _WIN32
    RUN_TEST(test_flush_emits_cursor_when_visible);
    RUN_TEST(test_flush_keeps_cursor_hidden_when_view_abstains);
    RUN_TEST(test_flush_alt_screen_transition);
    RUN_TEST(test_flush_window_title);
    RUN_TEST(test_flush_mouse_mode_transition);

    /* Inline mode flush tests (require fmemopen — POSIX only) */
    RUN_TEST(test_runtime_inline_lines_starts_zero);
    RUN_TEST(test_flush_inline_no_alt_screen);
    RUN_TEST(test_flush_inline_first_frame_no_cursor_up);
    RUN_TEST(test_flush_inline_cursor_up_on_second_flush);
    RUN_TEST(test_flush_inline_emits_erase);
    RUN_TEST(test_flush_inline_counts_lines);
    RUN_TEST(test_flush_inline_counts_visual_lines);
    RUN_TEST(test_flush_inline_cursor_up_from_non_last_row);
    RUN_TEST(test_flush_inline_cursor_up_from_middle_row);
    RUN_TEST(test_flush_inline_erases_stale_lines_on_shrink);
    RUN_TEST(test_finish_inline_moves_past_content_from_last_row);
    RUN_TEST(test_finish_inline_moves_past_content_from_first_row);
    RUN_TEST(test_finish_inline_resets_tracking);
    RUN_TEST(test_clear_inline_erases_frame_and_keeps_lines);
    RUN_TEST(test_clear_inline_stale_erase_still_fires);
    RUN_TEST(test_clear_inline_before_first_flush_noop);
    RUN_TEST(test_transcript_write_erases_writes_renders);
    RUN_TEST(test_transcript_write_twice_no_drift);
    RUN_TEST(test_transcript_write_before_first_flush);
    RUN_TEST(test_stop_inline_moves_cursor_down);
    RUN_TEST(test_stop_inline_no_exit_alt_screen);
    RUN_TEST(test_stop_inline_no_decrc);
    RUN_TEST(test_alt_frame_clears_inline_mode);
    RUN_TEST(test_start_inline_no_decsc);
    RUN_TEST(test_start_resets_inline_lines_rendered);
    RUN_TEST(test_inline_resize_triggers_repaint);
    RUN_TEST(test_inline_width_change_erases_reflowed_frame);
    RUN_TEST(test_probe_resolves_in_loop);
    RUN_TEST(test_probe_clipboard_events_in_loop);
    RUN_TEST(test_probe_silent_loop_resolves_on_exit);
    RUN_TEST(test_clipboard_events_in_loop);
#endif

    printf("\n%d/%d tests passed.\n", tests_passed, tests_run);
    return (tests_passed == tests_run) ? 0 : 1;
}
