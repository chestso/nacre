/* test_clipboard.c - Tests for clipboard command + OSC 52 emission
 *
 * Covers:
 * - tui_cmd_clipboard_copy() constructor + free roundtrip
 * - ansi_format_osc52() against known base64 vectors
 * - Runtime dispatch via TuiClipboardHandler override
 */

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#define DEVNULL "NUL"
#else
#define DEVNULL "/dev/null"
#endif

#include <nacre/ansi_sequences.h>
#include <nacre/cmd.h>
#include <nacre/component.h>
#include <nacre/msg.h>
#include <nacre/runtime.h>

/* Tests use tui_runtime_exec() to drive clipboard commands directly,
 * outside the update() loop, since that's the path under test. */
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

/* ---------- cmd ctor / free ---------- */

static void test_cmd_ctor_copies_text(void)
{
    const char *src = "hello, clipboard";
    size_t len = strlen(src);
    TuiCmd *cmd = tui_cmd_clipboard_copy(src, len);
    assert(cmd != NULL);
    assert(cmd->type == TUI_CMD_CLIPBOARD_COPY);
    assert(cmd->payload.clipboard.len == len);
    /* Must be a copy, not the same pointer. */
    assert(cmd->payload.clipboard.text != src);
    assert(memcmp(cmd->payload.clipboard.text, src, len) == 0);
    tui_cmd_free(cmd);
}

static void test_cmd_ctor_empty_text(void)
{
    TuiCmd *cmd = tui_cmd_clipboard_copy(NULL, 0);
    assert(cmd != NULL);
    assert(cmd->type == TUI_CMD_CLIPBOARD_COPY);
    assert(cmd->payload.clipboard.len == 0);
    assert(cmd->payload.clipboard.text == NULL);
    tui_cmd_free(cmd);
}

static void test_cmd_clipboard_read_ctor(void)
{
    char mimes[32];
    snprintf(mimes, sizeof(mimes), "image/png");
    char pw[] = "otp";
    char name[] = "Paste event";
    TuiCmd *cmd = tui_cmd_clipboard_read(mimes, pw, name, 1);
    assert(cmd != NULL);
    assert(cmd->type == TUI_CMD_CLIPBOARD_READ);
    assert(cmd->payload.clip_read.mimes != mimes);
    assert(strcmp(cmd->payload.clip_read.mimes, "image/png") == 0);
    assert(cmd->payload.clip_read.password != pw);
    assert(strcmp(cmd->payload.clip_read.password, "otp") == 0);
    assert(cmd->payload.clip_read.name != name);
    assert(strcmp(cmd->payload.clip_read.name, "Paste event") == 0);
    assert(cmd->payload.clip_read.primary == 1);
    tui_cmd_free(cmd);

    cmd = tui_cmd_clipboard_read("image/png", NULL, NULL, 0);
    assert(cmd != NULL);
    assert(cmd->payload.clip_read.password == NULL);
    assert(cmd->payload.clip_read.name == NULL);
    assert(cmd->payload.clip_read.primary == 0);
    tui_cmd_free(cmd);
}

/* ---------- clipboard event message ---------- */

static char *dup_str(const char *s)
{
    size_t n = strlen(s);
    char *p = malloc(n + 1);
    assert(p != NULL);
    memcpy(p, s, n + 1);
    return p;
}

static void test_clipboard_msg_roundtrip(void)
{
    TuiClipboardMsg clip = { 0 };
    clip.kind = TUI_CLIP_DATA;
    clip.primary = 1;
    clip.id = dup_str("req-1");
    clip.pw = dup_str("otp");
    clip.mime = dup_str("text/plain");
    clip.data = dup_str("hello");
    clip.len = 5;

    TuiMsg msg = tui_msg_clipboard(&clip);
    assert(msg.type == TUI_MSG_CLIPBOARD);
    assert(msg.data.clip.kind == TUI_CLIP_DATA);
    assert(msg.data.clip.primary == 1);
    assert(strcmp(msg.data.clip.id, "req-1") == 0);
    assert(strcmp(msg.data.clip.pw, "otp") == 0);
    assert(strcmp(msg.data.clip.mime, "text/plain") == 0);
    assert(strcmp(msg.data.clip.data, "hello") == 0);
    assert(msg.data.clip.len == 5);

    tui_msg_free(&msg);
    assert(msg.data.clip.id == NULL);
    assert(msg.data.clip.pw == NULL);
    assert(msg.data.clip.mime == NULL);
    assert(msg.data.clip.data == NULL);
    assert(msg.data.clip.len == 0);
    tui_msg_free(&msg); /* safe twice */
}

static void test_clipboard_msg_error_shape(void)
{
    TuiClipboardMsg clip = { 0 };
    clip.kind = TUI_CLIP_ERROR;
    clip.data = dup_str("EPERM");
    clip.len = 5;

    TuiMsg msg = tui_msg_clipboard(&clip);
    assert(msg.type == TUI_MSG_CLIPBOARD);
    assert(msg.data.clip.kind == TUI_CLIP_ERROR);
    assert(msg.data.clip.primary == 0);
    assert(msg.data.clip.id == NULL);
    assert(msg.data.clip.pw == NULL);
    assert(msg.data.clip.mime == NULL);
    assert(strcmp(msg.data.clip.data, "EPERM") == 0);
    assert(msg.data.clip.len == 5);
    tui_msg_free(&msg);
}

/* ---------- OSC 52 formatter ---------- */

static void test_osc52_known_vector(void)
{
    /* Base64 of "hello" is "aGVsbG8=" */
    char buf[ANSI_OSC52_BUFSIZE(5)];
    size_t n = ansi_format_osc52(buf, sizeof(buf), "hello", 5);
    /* prefix(7) + base64(8) + suffix(2) = 17 */
    assert(n == 17);
    /* Check framing */
    static const char prefix[] = "\033]52;c;";
    static const char suffix[] = "\033\\";
    assert(memcmp(buf, prefix, sizeof(prefix) - 1) == 0);
    assert(memcmp(buf + 7, "aGVsbG8=", 8) == 0);
    assert(memcmp(buf + 15, suffix, sizeof(suffix) - 1) == 0);
}

static void test_osc52_buffer_too_small(void)
{
    char tiny[4];
    size_t n = ansi_format_osc52(tiny, sizeof(tiny), "hello", 5);
    assert(n == 0); /* Refuses to write a partial sequence */
}

/* ---------- OSC 5522 clipboard read formatter ---------- */

static void test_clipboard_event_sequences(void)
{
    assert(strcmp(ANSI_ENABLE_CLIPBOARD_EVENTS, "\033[?5522h") == 0);
    assert(strcmp(ANSI_DISABLE_CLIPBOARD_EVENTS, "\033[?5522l") == 0);
    assert(strcmp(ANSI_QUERY_CLIPBOARD_EVENTS, "\033[?5522$p") == 0);
}

static void test_clipboard_read_plain(void)
{
    char buf[ANSI_CLIPBOARD_READ_BUFSIZE(sizeof("image/png") - 1, 0, 0)];
    size_t n = ansi_format_clipboard_read(buf, sizeof(buf), "image/png", NULL,
                                          NULL, 0);
    static const char want[] = "\033]5522;type=read;aW1hZ2UvcG5n\033\\";
    assert(n == sizeof(want) - 1);
    assert(memcmp(buf, want, n) == 0);
}

static void test_clipboard_read_pw_name(void)
{
    static const char mimes[] = "image/png";
    static const char pw[] = "otp-0123456789abcdef";
    static const char name[] = "Paste event";
    char buf[ANSI_CLIPBOARD_READ_BUFSIZE(sizeof(mimes) - 1, sizeof(pw) - 1,
                                         sizeof(name) - 1)];
    size_t n = ansi_format_clipboard_read(buf, sizeof(buf), mimes, pw, name,
                                          0);
    static const char want[] =
        "\033]5522;type=read:pw=b3RwLTAxMjM0NTY3ODlhYmNkZWY=:name=UGFzdGUg"
        "ZXZlbnQ=;aW1hZ2UvcG5n\033\\";
    assert(n == sizeof(want) - 1);
    assert(memcmp(buf, want, n) == 0);
}

static void test_clipboard_read_primary(void)
{
    char buf[ANSI_CLIPBOARD_READ_BUFSIZE(sizeof("image/png") - 1, 0, 0)];
    size_t n = ansi_format_clipboard_read(buf, sizeof(buf), "image/png", NULL,
                                          NULL, 1);
    static const char want[] =
        "\033]5522;type=read:loc=primary;aW1hZ2UvcG5n\033\\";
    assert(n == sizeof(want) - 1);
    assert(memcmp(buf, want, n) == 0);
}

static void test_clipboard_read_refusals(void)
{
    char buf[64];
    memset(buf, 'x', sizeof(buf));
    assert(ansi_format_clipboard_read(NULL, sizeof(buf), "image/png", NULL,
                                      NULL, 0) == 0);
    assert(ansi_format_clipboard_read(buf, sizeof(buf), NULL, NULL, NULL,
                                      0) == 0);
    assert(ansi_format_clipboard_read(buf, sizeof(buf), "", NULL, NULL, 0) ==
           0);
    assert(ansi_format_clipboard_read(buf, sizeof(buf), "image/png",
                                      "otp-0123456789abcdef", NULL, 0) == 0);
    assert(ansi_format_clipboard_read(buf, sizeof(buf), "image/png",
                                      "otp-0123456789abcdef", "", 0) == 0);

    char tiny[8];
    memset(tiny, 'x', sizeof(tiny));
    assert(ansi_format_clipboard_read(tiny, 4, "image/png", NULL, NULL, 0) ==
           0);
    /* Nothing at all is written, inside or past the declared size. */
    for (size_t i = 0; i < sizeof(tiny); i++)
        assert(tiny[i] == 'x');
}

static void test_clipboard_read_bufsize(void)
{
    static const char *mimes[] = { "image/png", "image/png text/plain",
                                   "text/uri-list",
                                   "text/plain;charset=utf-8" };
    static const char *pws[] = { "", "x", "otp-0123456789abcdef",
                                 "a-longer-password-0123" };
    static const char *names[] = { "", "Paste event", "a",
                                   "a longer request name" };
    for (size_t i = 0; i < sizeof(mimes) / sizeof(mimes[0]); i++) {
        for (size_t j = 0; j < sizeof(pws) / sizeof(pws[0]); j++) {
            for (size_t k = 0; k < sizeof(names) / sizeof(names[0]); k++) {
                const char *pw = pws[j][0] ? pws[j] : NULL;
                const char *nm = names[k][0] ? names[k] : NULL;
                if (pw && !nm)
                    nm = "Paste event";
                size_t cap = ANSI_CLIPBOARD_READ_BUFSIZE(
                    strlen(mimes[i]), pw ? strlen(pw) : 0,
                    nm ? strlen(nm) : 0);
                char buf[256];
                assert(cap <= sizeof(buf));
                size_t n = ansi_format_clipboard_read(
                    buf, cap, mimes[i], pw, nm, (int)((i + j) & 1));
                assert(n > 0);
                assert(cap >= n + 1);
                assert(buf[n] == '\0');
            }
        }
    }
}

/* ---------- runtime dispatch via clipboard handler ---------- */

static int handler_calls;
static char handler_text[64];
static size_t handler_len;

static void capture_handler(const char *text, size_t len, void *user_data)
{
    (void)user_data;
    handler_calls++;
    if (len < sizeof(handler_text)) {
        memcpy(handler_text, text, len);
        handler_text[len] = '\0';
        handler_len = len;
    }
}

/* Minimal model + component for spinning up the runtime. */
typedef struct
{
    TuiModel base;
} StubModel;

static TuiInitResult stub_init(void *config)
{
    (void)config;
    StubModel *m = (StubModel *)calloc(1, sizeof(StubModel));
    return tui_init_result_none((TuiModel *)m);
}

static TuiUpdateResult stub_update(TuiModel *model, TuiMsg msg)
{
    (void)model;
    (void)msg;
    return tui_update_result_none();
}

static TuiView stub_view(const TuiModel *model, DynamicBuffer *out)
{
    (void)model;
    return tui_view_default(out);
}

static void stub_free(TuiModel *model) { free(model); }

static TuiComponent stub_component = {
    .init = stub_init,
    .update = stub_update,
    .view = stub_view,
    .free = stub_free,
};

static void test_runtime_dispatches_to_handler(void)
{
    handler_calls = 0;
    handler_len = 0;
    handler_text[0] = '\0';

    /* Build runtime with a clipboard_handler installed. raw_mode/output set
     * to harmless defaults so we never touch the terminal. */
    FILE *devnull = fopen(DEVNULL, "w");
    assert(devnull != NULL);

    TuiRuntimeConfig cfg = { 0 };
    cfg.raw_mode = 0;
    cfg.output = devnull;
    cfg.clipboard_handler = capture_handler;

    TuiRuntime *rt = tui_runtime_create(&stub_component, NULL, &cfg);
    assert(rt != NULL);

    /* Schedule the clipboard cmd and drain. */
    TuiCmd *cmd = tui_cmd_clipboard_copy("xyz", 3);
    tui_runtime_exec(rt, cmd);

    assert(handler_calls == 1);
    assert(handler_len == 3);
    assert(strcmp(handler_text, "xyz") == 0);

    tui_runtime_free(rt);
    fclose(devnull);
}

static void test_runtime_default_emits_osc52(void)
{
    /* Without a clipboard_handler, the runtime should emit OSC 52 to the
     * configured output. We capture by writing to a tmpfile. */
    FILE *tmp = tmpfile();
    assert(tmp != NULL);

    TuiRuntimeConfig cfg = { 0 };
    cfg.raw_mode = 0;
    cfg.output = tmp;
    cfg.clipboard_handler = NULL;

    TuiRuntime *rt = tui_runtime_create(&stub_component, NULL, &cfg);
    assert(rt != NULL);

    TuiCmd *cmd = tui_cmd_clipboard_copy("hi", 2);
    tui_runtime_exec(rt, cmd);
    fflush(tmp);

    /* Read back and check for OSC 52 framing. */
    rewind(tmp);
    char buf[256];
    size_t n = fread(buf, 1, sizeof(buf) - 1, tmp);
    buf[n] = '\0';
    assert(strstr(buf, "\033]52;c;") != NULL);
    /* Base64 of "hi" is "aGk=" */
    assert(strstr(buf, "aGk=") != NULL);
    assert(strstr(buf, "\033\\") != NULL);

    tui_runtime_free(rt);
    fclose(tmp);
}

static void test_runtime_clipboard_read_emits_request(void)
{
    FILE *tmp = tmpfile();
    assert(tmp != NULL);
    TuiRuntimeConfig cfg = { 0 };
    cfg.raw_mode = 0;
    cfg.output = tmp;
    TuiRuntime *rt = tui_runtime_create(&stub_component, NULL, &cfg);
    assert(rt != NULL);
    TuiCmd *cmd = tui_cmd_clipboard_read("image/png", "otp-0123456789abcdef",
                                         "Paste event", 0);
    tui_runtime_exec(rt, cmd);
    fflush(tmp);
    rewind(tmp);
    char buf[512];
    size_t n = fread(buf, 1, sizeof(buf) - 1, tmp);
    buf[n] = '\0';
    static const char want[] =
        "\033]5522;type=read:pw=b3RwLTAxMjM0NTY3ODlhYmNkZWY=:name=UGFzdGUg"
        "ZXZlbnQ=;aW1hZ2UvcG5n\033\\";
    assert(strstr(buf, want) != NULL);
    tui_runtime_free(rt);
    fclose(tmp);

    /* A formatter failure (password without a name) emits nothing. */
    tmp = tmpfile();
    assert(tmp != NULL);
    cfg.output = tmp;
    rt = tui_runtime_create(&stub_component, NULL, &cfg);
    assert(rt != NULL);
    cmd = tui_cmd_clipboard_read("image/png", "otp", NULL, 0);
    tui_runtime_exec(rt, cmd);
    fflush(tmp);
    rewind(tmp);
    n = fread(buf, 1, sizeof(buf) - 1, tmp);
    buf[n] = '\0';
    assert(n == 0);
    tui_runtime_free(rt);
    fclose(tmp);
}

int main(void)
{
    printf("Running clipboard tests...\n");

    RUN_TEST(test_cmd_ctor_copies_text);
    RUN_TEST(test_cmd_ctor_empty_text);
    RUN_TEST(test_cmd_clipboard_read_ctor);
    RUN_TEST(test_clipboard_msg_roundtrip);
    RUN_TEST(test_clipboard_msg_error_shape);
    RUN_TEST(test_clipboard_event_sequences);
    RUN_TEST(test_osc52_known_vector);
    RUN_TEST(test_osc52_buffer_too_small);
    RUN_TEST(test_clipboard_read_plain);
    RUN_TEST(test_clipboard_read_pw_name);
    RUN_TEST(test_clipboard_read_primary);
    RUN_TEST(test_clipboard_read_refusals);
    RUN_TEST(test_clipboard_read_bufsize);
    RUN_TEST(test_runtime_dispatches_to_handler);
    RUN_TEST(test_runtime_default_emits_osc52);
    RUN_TEST(test_runtime_clipboard_read_emits_request);

    printf("\n%d/%d tests passed\n", tests_passed, tests_run);
    return tests_passed == tests_run ? 0 : 1;
}
