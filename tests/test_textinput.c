/* test_textinput.c - Unit tests for the textinput component */

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <nacre/ansi_sequences.h>
#include <nacre/cmd.h>
#include <nacre/components/textinput.h>
#include <nacre/dynamic_buffer.h>
#include <nacre/msg.h>

static int tests_run = 0;
static int tests_passed = 0;

#define RUN_TEST(fn)                 \
    do {                             \
        tests_run++;                 \
        fn();                        \
        tests_passed++;              \
        printf("  PASS: %s\n", #fn); \
    } while (0)

/* ---------- helpers ---------- */

/* The model is opaque now, so the few derived values these tests assert on
 * are read the way an app would read them. */

/* Resize the box without disturbing its placement/caps. */
static void set_width(TuiTextInput *input, int width)
{
    TuiTextInputGeometry g = tui_textinput_geometry(input);
    g.width = width;
    tui_textinput_set_geometry(input, &g);
}

/* The horizontal window (CLIP mode), left and right display columns. */
static int hoff(TuiTextInput *input)
{
    return tui_textinput_scroll_state(input).offset_left;
}

static int hoff_right(TuiTextInput *input)
{
    return tui_textinput_scroll_state(input).offset_right;
}

static const char *kill_text(TuiTextInput *input)
{
    return tui_textinput_kill_buffer(input, NULL);
}

static size_t kill_len(TuiTextInput *input)
{
    size_t n = 0;
    (void)tui_textinput_kill_buffer(input, &n);
    return n;
}

/* Run an update through the component interface and return the result so
 * the test can inspect (and free) any returned cmd. */
static TuiUpdateResult run_update(TuiTextInput *input, TuiMsg msg)
{
    const TuiComponent *c = tui_textinput_component();
    return c->update((TuiModel *)input, msg);
}

/* Send a string of ASCII characters to the input */
static void send_string(TuiTextInput *input, const char *s)
{
    for (const char *p = s; *p; p++) {
        tui_textinput_update(input, tui_msg_char((uint32_t)*p, 0));
    }
}

static void send_key(TuiTextInput *input, int key)
{
    TuiUpdateResult r = tui_textinput_update(input, tui_msg_key(key, 0, 0));
    if (r.cmd)
        tui_cmd_free(r.cmd);
}

/* Free any command returned by update (avoid leaks in tests) */
static void send_char(TuiTextInput *input, char c)
{
    TuiUpdateResult r = tui_textinput_update(input, tui_msg_char((uint32_t)c, 0));
    if (r.cmd)
        tui_cmd_free(r.cmd);
}

/* Send a Ctrl+<letter> chord */
static void send_ctrl(TuiTextInput *input, char c)
{
    TuiUpdateResult r = tui_textinput_update(
        input, tui_msg_key(TUI_KEY_NONE, (uint32_t)c, TUI_MOD_CTRL));
    if (r.cmd)
        tui_cmd_free(r.cmd);
}

/* Clipboard hook sink: records the last event the component reported. */
typedef struct
{
    int calls;
    TuiTextInputClipKind kind;
    char text[64];
    size_t len;
    int null_text;
} ClipSink;

static void clip_sink(TuiTextInput *input, TuiTextInputClipKind kind,
                      const char *text, size_t len, void *ud)
{
    (void)input;
    ClipSink *sink = (ClipSink *)ud;
    sink->calls++;
    sink->kind = kind;
    sink->len = len;
    sink->null_text = (text == NULL);
    size_t n = len < sizeof(sink->text) - 1 ? len : sizeof(sink->text) - 1;
    if (text)
        memcpy(sink->text, text, n);
    sink->text[n] = '\0';
}

/* Send a bracketed-paste payload of explicit length. The message owns
 * its text, so it is freed here (the component copies what it inserts). */
static void send_paste_len(TuiTextInput *input, const char *text, size_t len)
{
    char *copy = (char *)malloc(len + 1);
    assert(copy != NULL);
    memcpy(copy, text, len);
    copy[len] = '\0';
    TuiMsg m = tui_msg_paste(copy, len);
    tui_textinput_update(input, m);
    tui_msg_free(&m);
}

static void send_paste(TuiTextInput *input, const char *text)
{
    send_paste_len(input, text, strlen(text));
}

/* ---------- tests ---------- */

static void test_create_and_free(void)
{
    TuiTextInput *input = tui_textinput_create(NULL);
    assert(input != NULL);
    assert(strcmp(tui_textinput_text(input), "") == 0);
    assert(tui_textinput_len(input) == 0);
    assert(tui_textinput_cursor(input) == 0);
    tui_textinput_free(input);
}

static void test_create_with_config(void)
{
    TuiTextInputConfig cfg = {
        .prompt = "> ",
        .geometry = { .width = 40, .rows = 1 },
        .multiline = 0,
    };
    TuiTextInput *input = tui_textinput_create(&cfg);
    assert(input != NULL);
    assert(tui_textinput_geometry(input).width == 40);
    tui_textinput_free(input);
}

static void test_char_insertion(void)
{
    TuiTextInput *input = tui_textinput_create(NULL);
    run_update(input, tui_msg_focus());

    send_char(input, 'h');
    send_char(input, 'e');
    send_char(input, 'l');
    send_char(input, 'l');
    send_char(input, 'o');

    assert(strcmp(tui_textinput_text(input), "hello") == 0);
    assert(tui_textinput_len(input) == 5);
    assert(tui_textinput_cursor(input) == 5);
    tui_textinput_free(input);
}

static void test_backspace(void)
{
    TuiTextInput *input = tui_textinput_create(NULL);
    run_update(input, tui_msg_focus());

    send_string(input, "hello");
    send_key(input, TUI_KEY_BACKSPACE);

    assert(strcmp(tui_textinput_text(input), "hell") == 0);
    assert(tui_textinput_cursor(input) == 4);
    tui_textinput_free(input);
}

static void test_backspace_at_start(void)
{
    TuiTextInput *input = tui_textinput_create(NULL);
    run_update(input, tui_msg_focus());

    /* Backspace on empty input should do nothing */
    send_key(input, TUI_KEY_BACKSPACE);
    assert(strcmp(tui_textinput_text(input), "") == 0);
    assert(tui_textinput_cursor(input) == 0);
    tui_textinput_free(input);
}

static void test_delete_key(void)
{
    TuiTextInput *input = tui_textinput_create(NULL);
    run_update(input, tui_msg_focus());

    send_string(input, "hello");
    /* Move cursor to start */
    send_key(input, TUI_KEY_HOME);
    /* Delete first character */
    send_key(input, TUI_KEY_DELETE);

    assert(strcmp(tui_textinput_text(input), "ello") == 0);
    assert(tui_textinput_cursor(input) == 0);
    tui_textinput_free(input);
}

static void test_cursor_left_right(void)
{
    TuiTextInput *input = tui_textinput_create(NULL);
    run_update(input, tui_msg_focus());

    send_string(input, "abc");
    assert(tui_textinput_cursor(input) == 3);

    send_key(input, TUI_KEY_LEFT);
    assert(tui_textinput_cursor(input) == 2);

    send_key(input, TUI_KEY_LEFT);
    assert(tui_textinput_cursor(input) == 1);

    send_key(input, TUI_KEY_RIGHT);
    assert(tui_textinput_cursor(input) == 2);

    tui_textinput_free(input);
}

static void test_cursor_left_at_start(void)
{
    TuiTextInput *input = tui_textinput_create(NULL);
    run_update(input, tui_msg_focus());

    /* Left on empty input should stay at 0 */
    send_key(input, TUI_KEY_LEFT);
    assert(tui_textinput_cursor(input) == 0);
    tui_textinput_free(input);
}

static void test_cursor_right_at_end(void)
{
    TuiTextInput *input = tui_textinput_create(NULL);
    run_update(input, tui_msg_focus());

    send_string(input, "ab");
    assert(tui_textinput_cursor(input) == 2);

    /* Right at end should stay put */
    send_key(input, TUI_KEY_RIGHT);
    assert(tui_textinput_cursor(input) == 2);
    tui_textinput_free(input);
}

static void test_home_end(void)
{
    TuiTextInput *input = tui_textinput_create(NULL);
    run_update(input, tui_msg_focus());

    send_string(input, "hello");
    assert(tui_textinput_cursor(input) == 5);

    send_key(input, TUI_KEY_HOME);
    assert(tui_textinput_cursor(input) == 0);

    send_key(input, TUI_KEY_END);
    assert(tui_textinput_cursor(input) == 5);

    tui_textinput_free(input);
}

static void test_insert_in_middle(void)
{
    TuiTextInput *input = tui_textinput_create(NULL);
    run_update(input, tui_msg_focus());

    send_string(input, "hllo");
    /* Move cursor after 'h' */
    send_key(input, TUI_KEY_HOME);
    send_key(input, TUI_KEY_RIGHT);
    /* Insert 'e' */
    send_char(input, 'e');

    assert(strcmp(tui_textinput_text(input), "hello") == 0);
    assert(tui_textinput_cursor(input) == 2);
    tui_textinput_free(input);
}

static void test_set_text(void)
{
    TuiTextInput *input = tui_textinput_create(NULL);
    run_update(input, tui_msg_focus());

    tui_textinput_set_text(input, "preset");
    assert(strcmp(tui_textinput_text(input), "preset") == 0);
    assert(tui_textinput_len(input) == 6);
    tui_textinput_free(input);
}

static void test_clear(void)
{
    TuiTextInput *input = tui_textinput_create(NULL);
    run_update(input, tui_msg_focus());

    send_string(input, "hello");
    tui_textinput_clear(input);
    assert(strcmp(tui_textinput_text(input), "") == 0);
    assert(tui_textinput_len(input) == 0);
    tui_textinput_free(input);
}

static void test_focus(void)
{
    TuiTextInput *input = tui_textinput_create(NULL);

    /* Default is focused */
    assert(tui_textinput_is_focused(input) == 1);
    run_update(input, tui_msg_blur());
    assert(tui_textinput_is_focused(input) == 0);
    run_update(input, tui_msg_focus());
    assert(tui_textinput_is_focused(input) == 1);
    tui_textinput_free(input);
}

static void test_unfocused_ignores_input(void)
{
    TuiTextInput *input = tui_textinput_create(NULL);
    /* Explicitly unfocus (default is focused) */
    run_update(input, tui_msg_blur());

    send_char(input, 'a');
    assert(strcmp(tui_textinput_text(input), "") == 0);
    tui_textinput_free(input);
}

static void test_release_event_ignored(void)
{
    /* Release events (only emitted under Kitty kbd protocol) must not
     * insert text, even though the message type is TUI_MSG_KEY_PRESS. */
    TuiTextInput *input = tui_textinput_create(NULL);
    run_update(input, tui_msg_focus());

    tui_textinput_update(input, tui_msg_key_release(TUI_KEY_NONE, 'a', 0));
    assert(strcmp(tui_textinput_text(input), "") == 0);

    /* Press still inserts. */
    send_char(input, 'a');
    assert(strcmp(tui_textinput_text(input), "a") == 0);
    tui_textinput_free(input);
}

/* ---------- bracketed paste ---------- */

static void test_paste_keeps_newlines(void)
{
    TuiTextInputConfig cfg = { .multiline = 1 };
    TuiTextInput *input = tui_textinput_create(&cfg);

    send_paste(input, "line1\nline2\n");
    assert(strcmp(tui_textinput_text(input), "line1\nline2\n") == 0);
    assert(tui_textinput_len(input) == 12);
    assert(tui_textinput_cursor(input) == 12);
    assert(tui_textinput_line_count(input) == 3);
    tui_textinput_free(input);
}

static void test_paste_normalizes_line_endings(void)
{
    TuiTextInputConfig cfg = { .multiline = 1 };
    TuiTextInput *input = tui_textinput_create(&cfg);

    /* The same copied text arrives CRLF from one terminal and CR from
     * another: both are one line break, never two. */
    send_paste(input, "a\r\nb\rc");
    assert(strcmp(tui_textinput_text(input), "a\nb\nc") == 0);
    tui_textinput_free(input);
}

static void test_paste_single_line_joins_lines_with_spaces(void)
{
    TuiTextInput *input = tui_textinput_create(NULL); /* single-line */

    send_paste(input, "line1\r\nline2\nline3");
    assert(strcmp(tui_textinput_text(input), "line1 line2 line3") == 0);
    assert(tui_textinput_visible_rows(input) == 1);
    tui_textinput_free(input);
}

static void test_paste_inserts_at_cursor(void)
{
    TuiTextInputConfig cfg = { .multiline = 1 };
    TuiTextInput *input = tui_textinput_create(&cfg);

    send_string(input, "ac");
    send_key(input, TUI_KEY_LEFT);
    send_paste(input, "b\n");
    assert(strcmp(tui_textinput_text(input), "ab\nc") == 0);
    tui_textinput_free(input);
}

static void test_paste_drops_control_bytes(void)
{
    TuiTextInputConfig cfg = { .multiline = 1 };
    TuiTextInput *input = tui_textinput_create(&cfg);

    /* BEL and ESC are not text: the buffer is what the view paints. */
    send_paste(input, "a\x07\x1b b");
    assert(strcmp(tui_textinput_text(input), "a b") == 0);
    tui_textinput_free(input);
}

static void test_paste_drops_truncated_utf8_tail(void)
{
    TuiTextInputConfig cfg = { .multiline = 1 };
    TuiTextInput *input = tui_textinput_create(&cfg);

    /* "a" then the first two bytes of a 3-byte codepoint: the tail is
     * dropped whole, never inserted half-decoded. */
    send_paste_len(input, "a\xe2\x82", 3);
    assert(strcmp(tui_textinput_text(input), "a") == 0);
    tui_textinput_free(input);
}

static void test_paste_is_one_undo_entry(void)
{
    TuiTextInputConfig cfg = { .multiline = 1 };
    TuiTextInput *input = tui_textinput_create(&cfg);

    send_char(input, 'x');        /* one undo entry */
    send_paste(input, "a\nb\nc"); /* one more, whatever its length */

    /* C-x C-u restores the buffer the paste landed on — "x", never a
     * prefix of the payload. */
    send_ctrl(input, 'x');
    send_ctrl(input, 'u');
    assert(strcmp(tui_textinput_text(input), "x") == 0);

    send_ctrl(input, 'x');
    send_ctrl(input, 'u');
    assert(strcmp(tui_textinput_text(input), "") == 0);
    tui_textinput_free(input);
}

static void test_paste_ignored_when_unfocused(void)
{
    TuiTextInput *input = tui_textinput_create(NULL);
    run_update(input, tui_msg_blur());

    send_paste(input, "a\nb");
    assert(strcmp(tui_textinput_text(input), "") == 0);
    tui_textinput_free(input);
}

static void test_paste_empty_payload_is_a_noop(void)
{
    TuiTextInputConfig cfg = { .multiline = 1 };
    TuiTextInput *input = tui_textinput_create(&cfg);

    send_string(input, "seed");
    send_paste(input, "");
    assert(strcmp(tui_textinput_text(input), "seed") == 0);
    tui_textinput_free(input);
}

/* A big paste used to hang the UI. insert_paste() called insert_text()
 * once per cluster, and insert_text() ends in recalculate_cursor_position()
 * — a scan of the buffer to the cursor, a rebuild of the visual-row
 * layout and a re-anchor of the scroll window — so a many-line paste was
 * O(n^2): 1600 wrapped lines took ~36 s on the developer box. The paste
 * path now normalises once and inserts in one call.
 *
 * The watchdog (NACRE_TEST_TIMEOUT, 10 s) is the performance guard: the
 * old path could not finish this payload inside it. The asserts are the
 * correctness guard a bulk insert needs anyway — a paste that lost,
 * reordered or re-encoded text would still be fast. */
static void test_paste_many_lines_is_linear(void)
{
    enum
    {
        LINES = 2000,
        LINE_LEN = 40
    };
    TuiTextInputConfig cfg = {
        .multiline = 1,
        .wrap = TUI_TEXTINPUT_WRAP,
        .geometry = { .width = 80 },
    };
    TuiTextInput *input = tui_textinput_create(&cfg);
    run_update(input, tui_msg_focus());

    size_t len = (size_t)LINES * (LINE_LEN + 1);
    char *payload = (char *)malloc(len + 1);
    assert(payload != NULL);
    size_t n = 0;
    for (int i = 0; i < LINES; i++) {
        for (int j = 0; j < LINE_LEN; j++)
            payload[n++] = (char)('a' + (j % 26));
        payload[n++] = '\n';
    }
    payload[n] = '\0';

    send_paste_len(input, payload, n);
    assert(tui_textinput_len(input) == n);
    assert(tui_textinput_cursor(input) == n);
    assert(tui_textinput_line_count(input) == LINES + 1);
    assert(strcmp(tui_textinput_text(input), payload) == 0);

    free(payload);
    tui_textinput_free(input);
}

/* ---------- associated text (kitty flag 16) ---------- */

/* Send a key press carrying the text the key produced. */
static void send_key_text(TuiTextInput *input, uint32_t rune, int mods,
                          const char *text)
{
    TuiMsg m = tui_msg_key(TUI_KEY_NONE, rune, mods);
    size_t len = strlen(text);
    assert(len <= TUI_KEY_TEXT_MAX);
    memcpy(m.data.key.text, text, len);
    m.data.key.text_len = (int)len;
    TuiUpdateResult r = tui_textinput_update(input, m);
    if (r.cmd)
        tui_cmd_free(r.cmd);
}

/* The reported text is what the key PRODUCED, so it wins over the key
 * code: shift+a is key code 97 plus SHIFT and text "A". */
static void test_key_text_is_inserted(void)
{
    TuiTextInput *input = tui_textinput_create(NULL);

    send_key_text(input, 'a', TUI_MOD_SHIFT, "A");
    assert(strcmp(tui_textinput_text(input), "A") == 0);

    /* And a grapheme arrives whole (a dead key plus its base). */
    send_key_text(input, 'e', TUI_MOD_NONE, "e\xcc\x81");
    assert(strcmp(tui_textinput_text(input), "Ae\xcc\x81") == 0);
    assert(tui_textinput_len(input) == 4);

    tui_textinput_free(input);
}

/* A terminal that reports keys as escape codes WITHOUT their text (the
 * "report all keys" flag without the associated-text one) sends shift+a
 * as key code 97 plus SHIFT: the capital is recovered rather than
 * inserting the unshifted letter. */
static void test_shifted_letter_without_text_recovers_capital(void)
{
    TuiTextInput *input = tui_textinput_create(NULL);

    TuiUpdateResult r = tui_textinput_update(
        input, tui_msg_key(TUI_KEY_NONE, 'b', TUI_MOD_SHIFT));
    if (r.cmd)
        tui_cmd_free(r.cmd);
    assert(strcmp(tui_textinput_text(input), "B") == 0);

    /* Shift+digit has no layout-independent answer: the unshifted key
     * stands (a terminal that reports its text sends that instead). */
    r = tui_textinput_update(input,
                             tui_msg_key(TUI_KEY_NONE, '5', TUI_MOD_SHIFT));
    if (r.cmd)
        tui_cmd_free(r.cmd);
    assert(strcmp(tui_textinput_text(input), "B5") == 0);

    tui_textinput_free(input);
}

/* Ctrl+letter carries no text (control codes are excluded from
 * associated text), so the bindings keep working under the flag. */
static void test_ctrl_binding_survives_associated_text(void)
{
    TuiTextInput *input = tui_textinput_create(NULL);
    send_string(input, "ab");
    send_ctrl(input, 'a'); /* line start */
    assert(tui_textinput_cursor(input) == 0);
    send_key_text(input, 'a', TUI_MOD_CTRL, "");
    assert(strcmp(tui_textinput_text(input), "ab") == 0);
    tui_textinput_free(input);
}

/* Render the textinput view to a buffer and return its data as a malloc'd
 * copy (caller frees). */
static char *render_view(TuiTextInput *input)
{
    DynamicBuffer *buf = dynamic_buffer_create(256);
    tui_textinput_view(input, buf);
    size_t n = dynamic_buffer_len(buf);
    char *out = malloc(n + 1);
    memcpy(out, dynamic_buffer_data(buf), n);
    out[n] = '\0';
    dynamic_buffer_destroy(buf);
    return out;
}

static void test_focused_blurred_styles_differ(void)
{
    TuiTextInputConfig cfg = { .prompt = "> ", .multiline = 0 };
    TuiTextInput *input = tui_textinput_create(&cfg);
    tui_textinput_set_placement(input, 1);
    set_width(input, 20);

    /* Bold focused, faint blurred. */
    tui_textinput_set_focused_prompt_style(
        input, tui_style_bold(tui_style_new(), 1));
    tui_textinput_set_blurred_prompt_style(
        input, tui_style_faint(tui_style_new(), 1));

    run_update(input, tui_msg_focus());
    char *focused = render_view(input);
    assert(strstr(focused, "\033[1m") != NULL); /* bold open */
    free(focused);

    run_update(input, tui_msg_blur());
    char *blurred = render_view(input);
    assert(strstr(blurred, "\033[2m") != NULL); /* faint open */
    free(blurred);

    tui_textinput_free(input);
}

static void test_prompt_style_applies_in_multiline_mode(void)
{
    /* Regression: the multiline render paths used to read the legacy raw
     * ANSI color and ignore focused/blurred_prompt_style (nevermore's chat
     * is a multiline input, so its styled prompt had no effect). */
    TuiTextInputConfig cfg = { .prompt = "> ", .multiline = 1 };
    TuiTextInput *input = tui_textinput_create(&cfg);
    tui_textinput_set_placement(input, 1);
    set_width(input, 20);
    tui_textinput_set_focused_prompt_style(
        input, tui_style_bold(tui_style_new(), 1));
    run_update(input, tui_msg_focus());

    char *out = render_view(input);
    assert(strstr(out, "\033[1m> ") != NULL); /* bold prompt */
    free(out);

    tui_textinput_free(input);
}

static void test_history_navigation(void)
{
    TuiTextInput *input = tui_textinput_create(NULL);
    run_update(input, tui_msg_focus());
    tui_textinput_set_history_size(input, 10);

    tui_textinput_history_add(input, "first");
    tui_textinput_history_add(input, "second");

    /* Start with empty input — history uses prefix filter, empty matches all */

    /* Up arrow -> most recent history entry */
    send_key(input, TUI_KEY_UP);
    assert(strcmp(tui_textinput_text(input), "second") == 0);

    /* Up again -> older entry */
    send_key(input, TUI_KEY_UP);
    assert(strcmp(tui_textinput_text(input), "first") == 0);

    /* Down -> back to most recent */
    send_key(input, TUI_KEY_DOWN);
    assert(strcmp(tui_textinput_text(input), "second") == 0);

    /* Down again -> back to saved (empty) input */
    send_key(input, TUI_KEY_DOWN);
    assert(strcmp(tui_textinput_text(input), "") == 0);

    tui_textinput_free(input);
}

/* Read access to the ring: index 0 is what Up reaches first */
static void test_history_accessors(void)
{
    TuiTextInput *input = tui_textinput_create(NULL);

    /* Empty ring: no entries, no index valid */
    assert(tui_textinput_history_count(input) == 0);
    assert(tui_textinput_history_entry(input, 0) == NULL);

    tui_textinput_set_history_size(input, 10);
    tui_textinput_history_add(input, "first");
    tui_textinput_history_add(input, "second");

    assert(tui_textinput_history_count(input) == 2);
    assert(strcmp(tui_textinput_history_entry(input, 0), "second") == 0);
    assert(strcmp(tui_textinput_history_entry(input, 1), "first") == 0);
    assert(tui_textinput_history_entry(input, 2) == NULL);
    assert(tui_textinput_history_entry(input, -1) == NULL);

    /* The same line again moves to index 0 instead of piling up */
    tui_textinput_history_add(input, "first");
    assert(tui_textinput_history_count(input) == 2);
    assert(strcmp(tui_textinput_history_entry(input, 0), "first") == 0);
    assert(strcmp(tui_textinput_history_entry(input, 1), "second") == 0);

    /* Shrinking the ring drops the oldest entries */
    tui_textinput_set_history_size(input, 1);
    assert(tui_textinput_history_count(input) == 1);
    assert(strcmp(tui_textinput_history_entry(input, 0), "first") == 0);

    tui_textinput_free(input);
}

static void test_tab_emits_command(void)
{
    TuiTextInput *input = tui_textinput_create(NULL);
    run_update(input, tui_msg_focus());

    send_string(input, "he");

    /* Press Tab -> should emit TUI_CMD_TAB_COMPLETE */
    TuiUpdateResult r = tui_textinput_update(input, tui_msg_key(TUI_KEY_TAB, 0, 0));
    assert(r.cmd != NULL);
    assert(r.cmd->type == TUI_CMD_TAB_COMPLETE);
    assert(strcmp(r.cmd->payload.tab_complete.prefix, "he") == 0);
    assert(r.cmd->payload.tab_complete.word_start == 0);
    tui_cmd_free(r.cmd);

    /* Text should be unchanged (app does the insertion) */
    assert(strcmp(tui_textinput_text(input), "he") == 0);

    tui_textinput_free(input);
}

static void test_tab_word_start(void)
{
    TuiTextInput *input = tui_textinput_create(NULL);
    run_update(input, tui_msg_focus());

    send_string(input, "foo he");

    /* Tab should extract "he" starting at byte 4 */
    TuiUpdateResult r = tui_textinput_update(input, tui_msg_key(TUI_KEY_TAB, 0, 0));
    assert(r.cmd != NULL);
    assert(r.cmd->type == TUI_CMD_TAB_COMPLETE);
    assert(strcmp(r.cmd->payload.tab_complete.prefix, "he") == 0);
    assert(r.cmd->payload.tab_complete.word_start == 4);
    tui_cmd_free(r.cmd);

    tui_textinput_free(input);
}

static void test_tab_with_shift_is_noop(void)
{
    TuiTextInput *input = tui_textinput_create(NULL);
    run_update(input, tui_msg_focus());

    send_string(input, "foo");
    size_t cursor_before = tui_textinput_cursor(input);

    /* Shift+Tab is not bound by textinput. It must not emit a
     * tab-complete command and must not modify the buffer — that
     * view is verified by test_tab_with_shift_is_noop below. */
    TuiUpdateResult r = tui_textinput_update(input, tui_msg_key(TUI_KEY_TAB, 0, TUI_MOD_SHIFT));
    assert(r.cmd == NULL);
    assert(tui_textinput_cursor(input) == cursor_before);
    assert(strcmp(tui_textinput_text(input), "foo") == 0);

    tui_textinput_free(input);
}

/* ----- word_at_cursor tests ----- */

static void test_word_at_cursor_simple(void)
{
    TuiTextInput *input = tui_textinput_create(NULL);
    run_update(input, tui_msg_focus());
    tui_textinput_set_word_chars(input,
                                 "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-*!?");

    send_string(input, "hello");
    int word_start = -1;
    char *word = tui_textinput_word_at_cursor(input, &word_start);
    assert(word != NULL);
    assert(strcmp(word, "hello") == 0);
    assert(word_start == 0);
    free(word);

    tui_textinput_free(input);
}

static void test_word_at_cursor_mid_word(void)
{
    TuiTextInput *input = tui_textinput_create(NULL);
    run_update(input, tui_msg_focus());
    tui_textinput_set_word_chars(input,
                                 "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-*!?");

    send_string(input, "hello");
    tui_textinput_set_cursor(input, 2); /* cursor between 'e' and 'l' */

    int word_start = -1;
    char *word = tui_textinput_word_at_cursor(input, &word_start);
    assert(word != NULL);
    /* Returns prefix from word_start to cursor, not the full word */
    assert(strcmp(word, "he") == 0);
    assert(word_start == 0);
    free(word);

    tui_textinput_free(input);
}

static void test_word_at_cursor_after_space(void)
{
    TuiTextInput *input = tui_textinput_create(NULL);
    run_update(input, tui_msg_focus());
    tui_textinput_set_word_chars(input,
                                 "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-*!?");

    send_string(input, "foo bar");

    /* Cursor at end, word is "bar" */
    int word_start = -1;
    char *word = tui_textinput_word_at_cursor(input, &word_start);
    assert(word != NULL);
    assert(strcmp(word, "bar") == 0);
    assert(word_start == 4);
    free(word);

    tui_textinput_free(input);
}

static void test_word_at_cursor_empty_input(void)
{
    TuiTextInput *input = tui_textinput_create(NULL);
    run_update(input, tui_msg_focus());
    tui_textinput_set_word_chars(input,
                                 "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-*!?");

    int word_start = -1;
    char *word = tui_textinput_word_at_cursor(input, &word_start);
    assert(word == NULL);
    assert(word_start == -1);

    tui_textinput_free(input);
}

static void test_word_at_cursor_not_in_word(void)
{
    TuiTextInput *input = tui_textinput_create(NULL);
    run_update(input, tui_msg_focus());
    tui_textinput_set_word_chars(input,
                                 "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-*!?");

    send_string(input, "foo  "); /* two spaces after word */
    /* cursor is on a space, not in a word */
    int word_start = -1;
    char *word = tui_textinput_word_at_cursor(input, &word_start);
    assert(word == NULL);
    assert(word_start == -1);

    tui_textinput_free(input);
}

static void test_word_at_cursor_null_safe(void)
{
    int word_start = -1;
    char *word = tui_textinput_word_at_cursor(NULL, &word_start);
    assert(word == NULL);
    assert(word_start == -1);
}

static void test_word_at_cursor_after_paren(void)
{
    TuiTextInput *input = tui_textinput_create(NULL);
    run_update(input, tui_msg_focus());
    tui_textinput_set_word_chars(input,
                                 "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-*!?");

    send_string(input, "(str");
    int word_start = -1;
    char *word = tui_textinput_word_at_cursor(input, &word_start);
    assert(word != NULL);
    assert(strcmp(word, "str") == 0);
    assert(word_start == 1);
    free(word);

    tui_textinput_free(input);
}

static void test_insert_completion(void)
{
    TuiTextInput *input = tui_textinput_create(NULL);
    run_update(input, tui_msg_focus());

    send_string(input, "he");

    /* Simulate app inserting a completion */
    tui_textinput_insert_completion(input, 0, "hello");
    assert(strcmp(tui_textinput_text(input), "hello") == 0);
    assert(tui_textinput_cursor(input) == 5);

    tui_textinput_free(input);
}

static void test_view_output(void)
{
    TuiTextInput *input = tui_textinput_create(NULL);
    run_update(input, tui_msg_focus());

    send_string(input, "hello");

    DynamicBuffer *buf = dynamic_buffer_create(256);
    tui_textinput_view(input, buf);

    /* View output should contain the text */
    assert(dynamic_buffer_len(buf) > 0);
    assert(strstr(dynamic_buffer_data(buf), "hello") != NULL);

    dynamic_buffer_destroy(buf);
    tui_textinput_free(input);
}

static void test_set_cursor(void)
{
    TuiTextInput *input = tui_textinput_create(NULL);
    run_update(input, tui_msg_focus());

    send_string(input, "hello");
    tui_textinput_set_cursor(input, 2);
    assert(tui_textinput_cursor(input) == 2);

    /* Insert at cursor position */
    send_char(input, 'X');
    assert(strcmp(tui_textinput_text(input), "heXllo") == 0);

    tui_textinput_free(input);
}

static void test_line_count(void)
{
    TuiTextInputConfig cfg = { .multiline = 1 };
    TuiTextInput *input = tui_textinput_create(&cfg);
    run_update(input, tui_msg_focus());

    send_string(input, "line1");
    assert(tui_textinput_line_count(input) == 1);

    /* Ctrl+J in multiline mode inserts newline (Enter submits) */
    tui_textinput_update(input, tui_msg_key(TUI_KEY_NONE, 'j', TUI_MOD_CTRL));
    send_string(input, "line2");
    assert(tui_textinput_line_count(input) == 2);

    tui_textinput_free(input);
}

static void test_prompt(void)
{
    TuiTextInput *input = tui_textinput_create(NULL);
    run_update(input, tui_msg_focus());
    tui_textinput_set_prompt(input, "$ ");
    tui_textinput_set_show_prompt(input, 1);

    send_string(input, "cmd");

    DynamicBuffer *buf = dynamic_buffer_create(256);
    tui_textinput_view(input, buf);

    assert(strstr(dynamic_buffer_data(buf), "$ ") != NULL);
    assert(strstr(dynamic_buffer_data(buf), "cmd") != NULL);

    dynamic_buffer_destroy(buf);
    tui_textinput_free(input);
}

static void test_get_height_single_line(void)
{
    TuiTextInput *input = tui_textinput_create(NULL);
    assert(tui_textinput_visible_rows(input) == 1);
    tui_textinput_free(input);
}

static void test_get_height_multiline(void)
{
    TuiTextInputConfig cfg = { .multiline = 1 };
    TuiTextInput *input = tui_textinput_create(&cfg);
    run_update(input, tui_msg_focus());
    assert(tui_textinput_visible_rows(input) == 1);
    /* Insert a newline (Ctrl+J in multiline) — height grows to 2. */
    tui_textinput_update(input, tui_msg_key(TUI_KEY_NONE, 'j', TUI_MOD_CTRL));
    assert(tui_textinput_visible_rows(input) == 2);
    tui_textinput_free(input);
}

/* ---------- selection / clipboard tests ---------- */

/* Cmd (META) + rune */
static void send_meta(TuiTextInput *input, char c)
{
    TuiUpdateResult r = tui_textinput_update(
        input, tui_msg_key(TUI_KEY_NONE, (uint32_t)c, TUI_MOD_META));
    if (r.cmd)
        tui_cmd_free(r.cmd);
}

/* Alt + rune */
static void send_alt(TuiTextInput *input, char c)
{
    TuiUpdateResult r = tui_textinput_update(
        input, tui_msg_key(TUI_KEY_NONE, (uint32_t)c, TUI_MOD_ALT));
    if (r.cmd)
        tui_cmd_free(r.cmd);
}

/* A multiline input holding `text`, cursor at the end. */
static TuiTextInput *multiline_input(const char *text)
{
    TuiTextInputConfig cfg = { 0 };
    cfg.multiline = 1;
    TuiTextInput *input = tui_textinput_create(&cfg);
    run_update(input, tui_msg_focus());
    tui_textinput_set_text(input, text);
    return input;
}

static void test_ctrl_space_toggles_mark(void)
{
    TuiTextInput *input = tui_textinput_create(NULL);
    run_update(input, tui_msg_focus());
    send_string(input, "hello");

    /* C-SPC sets mark at cursor (cursor is at byte 5 after "hello"). */
    TuiUpdateResult r = run_update(
        input, tui_msg_key(TUI_KEY_NONE, ' ', TUI_MOD_CTRL));
    assert(tui_textinput_has_mark(input) == 1);
    assert(tui_textinput_mark(input) == 5);
    assert(r.cmd == NULL);

    /* Second C-SPC clears the mark. */
    r = run_update(input, tui_msg_key(TUI_KEY_NONE, ' ', TUI_MOD_CTRL));
    assert(tui_textinput_has_mark(input) == 0);
    assert(r.cmd == NULL);

    tui_textinput_free(input);
}

static void test_m_w_no_mark_copies_whole_input(void)
{
    TuiTextInput *input = tui_textinput_create(NULL);
    run_update(input, tui_msg_focus());
    ClipSink sink = { 0 };
    tui_textinput_set_clipboard_hook(input, clip_sink, &sink);
    send_string(input, "hello");

    TuiUpdateResult r = run_update(
        input, tui_msg_key(TUI_KEY_NONE, 'w', TUI_MOD_ALT));
    /* Reported, never emitted: a copy is the app's to route. */
    assert(r.cmd == NULL);
    assert(sink.calls == 1);
    assert(sink.kind == TUI_TEXTINPUT_CLIP_COPY);
    assert(sink.len == 5);
    assert(strcmp(sink.text, "hello") == 0);
    /* A copy is kill-ring-save: the region joins the ring (a plain
     * REPLACE, not a chain), so a following C-y yanks it. */
    assert(kill_len(input) == 5);
    assert(memcmp(kill_text(input), "hello", 5) == 0);

    tui_textinput_free(input);
}

static void test_m_w_with_mark_copies_region(void)
{
    TuiTextInput *input = tui_textinput_create(NULL);
    run_update(input, tui_msg_focus());
    ClipSink sink = { 0 };
    tui_textinput_set_clipboard_hook(input, clip_sink, &sink);
    send_string(input, "hello world");

    /* Place cursor at byte 5, set mark at 0, then move cursor back to 5
     * (already there). Use the public set_cursor and direct mark assignment. */
    tui_textinput_set_cursor(input, 0);
    /* Set mark at byte 0 via C-SPC */
    run_update(input, tui_msg_key(TUI_KEY_NONE, ' ', TUI_MOD_CTRL));
    assert(tui_textinput_has_mark(input) == 1);
    assert(tui_textinput_mark(input) == 0);

    /* Move cursor right by 5 chars via C-F */
    for (int i = 0; i < 5; i++)
        run_update(input, tui_msg_key(TUI_KEY_NONE, 'f', TUI_MOD_CTRL));
    assert(tui_textinput_cursor(input) == 5);
    assert(tui_textinput_has_mark(input) == 1); /* motion preserves mark */

    /* M-w reports "hello" and clears mark */
    TuiUpdateResult r = run_update(
        input, tui_msg_key(TUI_KEY_NONE, 'w', TUI_MOD_ALT));
    assert(r.cmd == NULL);
    assert(sink.calls == 1);
    assert(sink.kind == TUI_TEXTINPUT_CLIP_COPY);
    assert(sink.len == 5);
    assert(strcmp(sink.text, "hello") == 0);
    assert(tui_textinput_has_mark(input) == 0);
    /* The region joined the kill ring. */
    assert(kill_len(input) == 5);
    assert(memcmp(kill_text(input), "hello", 5) == 0);

    /* C-y yanks the saved region back at the cursor (byte 5). */
    run_update(input, tui_msg_key(TUI_KEY_NONE, 'y', TUI_MOD_CTRL));
    assert(strcmp(tui_textinput_text(input), "hellohello world") == 0);

    tui_textinput_free(input);
}

static void test_ctrl_w_kills_region_when_mark_set(void)
{
    TuiTextInput *input = tui_textinput_create(NULL);
    run_update(input, tui_msg_focus());
    ClipSink sink = { 0 };
    tui_textinput_set_clipboard_hook(input, clip_sink, &sink);
    send_string(input, "abcdef");

    tui_textinput_set_cursor(input, 1);
    run_update(input, tui_msg_key(TUI_KEY_NONE, ' ', TUI_MOD_CTRL));
    /* Mark at 1; move cursor to 4 */
    for (int i = 0; i < 3; i++)
        run_update(input, tui_msg_key(TUI_KEY_NONE, 'f', TUI_MOD_CTRL));
    assert(tui_textinput_cursor(input) == 4);

    /* C-W with mark: kills region [1,4) = "bcd" */
    TuiUpdateResult r = run_update(
        input, tui_msg_key(TUI_KEY_NONE, 'w', TUI_MOD_CTRL));
    assert(strcmp(tui_textinput_text(input), "aef") == 0);
    assert(tui_textinput_has_mark(input) == 0);
    /* kill-ring filled */
    assert(kill_len(input) == 3);
    assert(memcmp(kill_text(input), "bcd", 3) == 0);
    /* reported through the hook, not emitted */
    assert(r.cmd == NULL);
    assert(sink.calls == 1);
    assert(sink.kind == TUI_TEXTINPUT_CLIP_KILL);
    assert(sink.len == 3);
    assert(strcmp(sink.text, "bcd") == 0);

    tui_textinput_free(input);
}

static void test_ctrl_k_reports_kill(void)
{
    TuiTextInput *input = tui_textinput_create(NULL);
    run_update(input, tui_msg_focus());
    ClipSink sink = { 0 };
    tui_textinput_set_clipboard_hook(input, clip_sink, &sink);
    send_string(input, "hello");
    tui_textinput_set_cursor(input, 0);

    TuiUpdateResult r = run_update(
        input, tui_msg_key(TUI_KEY_NONE, 'k', TUI_MOD_CTRL));
    assert(r.cmd == NULL);
    assert(sink.calls == 1);
    assert(sink.kind == TUI_TEXTINPUT_CLIP_KILL);
    assert(sink.len == 5);
    assert(strcmp(sink.text, "hello") == 0);

    /* Buffer is now empty */
    assert(tui_textinput_len(input) == 0);

    tui_textinput_free(input);
}

static void test_ctrl_u_reports_kill(void)
{
    TuiTextInput *input = tui_textinput_create(NULL);
    run_update(input, tui_msg_focus());
    ClipSink sink = { 0 };
    tui_textinput_set_clipboard_hook(input, clip_sink, &sink);
    send_string(input, "hello");
    /* Cursor at end. C-U kills back to start of line. */

    TuiUpdateResult r = run_update(
        input, tui_msg_key(TUI_KEY_NONE, 'u', TUI_MOD_CTRL));
    assert(r.cmd == NULL);
    assert(sink.calls == 1);
    assert(sink.kind == TUI_TEXTINPUT_CLIP_KILL);
    assert(sink.len == 5);
    assert(strcmp(sink.text, "hello") == 0);

    assert(tui_textinput_len(input) == 0);

    tui_textinput_free(input);
}

/* The pre-0.7 behaviour, opt-in: KILL and CUT also RETURN the command. */
static void test_clipboard_cmd_opt_in_restores_kill(void)
{
    TuiTextInput *input = tui_textinput_create(NULL);
    run_update(input, tui_msg_focus());
    tui_textinput_set_clipboard_cmd(input, 1);
    send_string(input, "hello");
    tui_textinput_set_cursor(input, 0);

    TuiUpdateResult r = run_update(
        input, tui_msg_key(TUI_KEY_NONE, 'k', TUI_MOD_CTRL));
    assert(r.cmd != NULL);
    assert(r.cmd->type == TUI_CMD_CLIPBOARD_COPY);
    assert(r.cmd->payload.clipboard.len == 5);
    assert(memcmp(r.cmd->payload.clipboard.text, "hello", 5) == 0);
    tui_cmd_free(r.cmd);

    /* ...but a COPY still emits nothing, however the flag is set: a copy
     * can never be silently hijacked onto the terminal clipboard. */
    tui_textinput_set_cursor(input, 0);
    send_string(input, "hello");
    r = run_update(input, tui_msg_key(TUI_KEY_NONE, 'w', TUI_MOD_ALT));
    assert(r.cmd == NULL);

    tui_textinput_free(input);
}

/* The hook sees the kind, the bytes and the length; the pull-style ring
 * accessor agrees with what the hook was handed. */
static void test_clipboard_hook_kind_and_text(void)
{
    TuiTextInput *input = tui_textinput_create(NULL);
    run_update(input, tui_msg_focus());
    ClipSink sink = { 0 };
    tui_textinput_set_clipboard_hook(input, clip_sink, &sink);

    size_t n = 123;
    assert(tui_textinput_kill_buffer(input, &n) == NULL);
    assert(n == 0);

    send_string(input, "abc");
    tui_textinput_set_cursor(input, 0);
    run_update(input, tui_msg_key(TUI_KEY_NONE, 'k', TUI_MOD_CTRL));
    assert(sink.calls == 1);
    assert(sink.kind == TUI_TEXTINPUT_CLIP_KILL);
    assert(sink.len == 3);
    assert(!sink.null_text);
    assert(strcmp(sink.text, "abc") == 0);

    const char *ring = tui_textinput_kill_buffer(input, &n);
    assert(ring != NULL);
    assert(n == 3);
    assert(memcmp(ring, "abc", 3) == 0);

    /* Kill again with another key: the ring accumulates (REPLACE, since
     * the chain was broken by typing) and the hook reports the ring. */
    send_string(input, "xy");
    tui_textinput_set_cursor(input, 0);
    run_update(input, tui_msg_key(TUI_KEY_NONE, 'k', TUI_MOD_CTRL));
    assert(sink.calls == 2);
    assert(sink.kind == TUI_TEXTINPUT_CLIP_KILL);
    assert(sink.len == 2);
    assert(strcmp(sink.text, "xy") == 0);
    ring = tui_textinput_kill_buffer(input, &n);
    assert(n == 2);
    assert(memcmp(ring, "xy", 2) == 0);

    tui_textinput_free(input);
}

/* ---------- shift-selection (emacs shift-select-mode) ---------- */

static void test_shift_motion_selects(void)
{
    TuiTextInput *input = tui_textinput_create(NULL);
    run_update(input, tui_msg_focus());
    send_string(input, "abcdef");
    tui_textinput_set_cursor(input, 0);

    for (int i = 0; i < 3; i++)
        run_update(input, tui_msg_key(TUI_KEY_RIGHT, 0, TUI_MOD_SHIFT));

    assert(tui_textinput_has_mark(input) == 1);
    assert(tui_textinput_mark(input) == 0);
    assert(tui_textinput_cursor(input) == 3);

    tui_textinput_free(input);
}

static void test_unshifted_motion_collapses_shift_selection(void)
{
    TuiTextInput *input = tui_textinput_create(NULL);
    run_update(input, tui_msg_focus());
    send_string(input, "abcdef");
    tui_textinput_set_cursor(input, 0);

    for (int i = 0; i < 3; i++)
        run_update(input, tui_msg_key(TUI_KEY_RIGHT, 0, TUI_MOD_SHIFT));
    assert(tui_textinput_has_mark(input) == 1);

    /* Plain motion collapses the shift-made selection and still moves. */
    run_update(input, tui_msg_key(TUI_KEY_LEFT, 0, TUI_MOD_NONE));
    assert(tui_textinput_has_mark(input) == 0);
    assert(tui_textinput_cursor(input) == 2);

    tui_textinput_free(input);
}

static void test_typing_replaces_shift_selection(void)
{
    TuiTextInput *input = tui_textinput_create(NULL);
    run_update(input, tui_msg_focus());
    send_string(input, "abcdef");
    tui_textinput_set_cursor(input, 0);

    for (int i = 0; i < 3; i++)
        run_update(input, tui_msg_key(TUI_KEY_RIGHT, 0, TUI_MOD_SHIFT));
    int undo_before = tui_textinput_undo_depth(input);

    send_char(input, 'X');
    assert(strcmp(tui_textinput_text(input), "Xdef") == 0);
    assert(tui_textinput_cursor(input) == 1);
    assert(tui_textinput_has_mark(input) == 0);
    /* Replace + insert is ONE undoable edit. */
    assert(tui_textinput_undo_depth(input) == undo_before + 1);

    run_update(input, tui_msg_key(TUI_KEY_NONE, '_', TUI_MOD_CTRL));
    assert(strcmp(tui_textinput_text(input), "abcdef") == 0);

    tui_textinput_free(input);
}

/* The kitty keyboard protocol reports a text key by its UNSHIFTED
 * codepoint, so the minus/underscore chord that means C-_ arrives as
 * Ctrl+Shift+'-' (`CSI 45;6u`), not as Ctrl+'_' — the shifted form only
 * rides along under the alternate-keys flag, which nacre does not push.
 * The binding must accept the protocol's identity of the chord. */
static void test_ctrl_shift_minus_is_undo(void)
{
    TuiTextInput *input = tui_textinput_create(NULL);
    run_update(input, tui_msg_focus());
    send_string(input, "abc");
    send_char(input, 'X');
    assert(strcmp(tui_textinput_text(input), "abcX") == 0);

    run_update(input, tui_msg_key(TUI_KEY_NONE, '-',
                                  TUI_MOD_CTRL | TUI_MOD_SHIFT));
    assert(strcmp(tui_textinput_text(input), "abc") == 0);

    /* Plain Ctrl+minus is not the chord: the key passes through
     * unbound and must not undo. */
    send_char(input, 'Y');
    run_update(input, tui_msg_key(TUI_KEY_NONE, '-', TUI_MOD_CTRL));
    assert(strcmp(tui_textinput_text(input), "abcY") == 0);

    tui_textinput_free(input);
}

static void test_backspace_replaces_shift_selection(void)
{
    TuiTextInput *input = tui_textinput_create(NULL);
    run_update(input, tui_msg_focus());
    send_string(input, "abcdef");
    tui_textinput_set_cursor(input, 1);

    for (int i = 0; i < 2; i++)
        run_update(input, tui_msg_key(TUI_KEY_RIGHT, 0, TUI_MOD_SHIFT));
    assert(tui_textinput_mark(input) == 1);
    assert(tui_textinput_cursor(input) == 3);

    run_update(input, tui_msg_key(TUI_KEY_BACKSPACE, 0, TUI_MOD_NONE));
    assert(strcmp(tui_textinput_text(input), "adef") == 0);
    assert(tui_textinput_cursor(input) == 1);
    assert(tui_textinput_has_mark(input) == 0);
    /* A replace is not a kill: the ring stays empty. */
    assert(kill_len(input) == 0);

    tui_textinput_free(input);
}

static void test_ctrl_space_mark_is_not_collapsed_by_plain_motion(void)
{
    TuiTextInput *input = tui_textinput_create(NULL);
    run_update(input, tui_msg_focus());
    send_string(input, "abcdef");
    tui_textinput_set_cursor(input, 0);

    run_update(input, tui_msg_key(TUI_KEY_NONE, ' ', TUI_MOD_CTRL));
    assert(tui_textinput_has_mark(input) == 1);

    for (int i = 0; i < 2; i++)
        run_update(input, tui_msg_key(TUI_KEY_NONE, 'f', TUI_MOD_CTRL));
    assert(tui_textinput_cursor(input) == 2);

    /* An emacs mark survives plain motion: motion EXTENDS it. */
    run_update(input, tui_msg_key(TUI_KEY_RIGHT, 0, TUI_MOD_NONE));
    assert(tui_textinput_has_mark(input) == 1);
    assert(tui_textinput_mark(input) == 0);
    assert(tui_textinput_cursor(input) == 3);

    tui_textinput_free(input);
}

/* ---------- kill semantics ---------- */

static void test_ctrl_k_takes_the_newline_at_eol(void)
{
    TuiTextInput *input = multiline_input("foo\nbar");
    ClipSink sink = { 0 };
    tui_textinput_set_clipboard_hook(input, clip_sink, &sink);
    tui_textinput_set_cursor(input, 0);

    /* First: kill to EOL. */
    run_update(input, tui_msg_key(TUI_KEY_NONE, 'k', TUI_MOD_CTRL));
    assert(strcmp(tui_textinput_text(input), "\nbar") == 0);

    /* Second: at EOL the '\n' goes too, joining the next line — the chain
     * accumulates so C-y restores both. */
    run_update(input, tui_msg_key(TUI_KEY_NONE, 'k', TUI_MOD_CTRL));
    assert(strcmp(tui_textinput_text(input), "bar") == 0);
    assert(kill_len(input) == 4);
    assert(memcmp(kill_text(input), "foo\n", 4) == 0);
    assert(sink.kind == TUI_TEXTINPUT_CLIP_KILL);
    assert(sink.len == 4);

    /* C-y puts the whole kill back. */
    run_update(input, tui_msg_key(TUI_KEY_NONE, 'y', TUI_MOD_CTRL));
    assert(strcmp(tui_textinput_text(input), "foo\nbar") == 0);

    tui_textinput_free(input);
}

static void test_ctrl_k_at_end_of_buffer_is_noop(void)
{
    TuiTextInput *input = tui_textinput_create(NULL);
    run_update(input, tui_msg_focus());
    ClipSink sink = { 0 };
    tui_textinput_set_clipboard_hook(input, clip_sink, &sink);
    send_string(input, "abc");
    /* cursor at end (3) */

    TuiUpdateResult r = run_update(
        input, tui_msg_key(TUI_KEY_NONE, 'k', TUI_MOD_CTRL));
    assert(r.cmd == NULL);
    assert(strcmp(tui_textinput_text(input), "abc") == 0);
    assert(sink.calls == 0);
    assert(kill_text(input) == NULL);
    /* A no-op kill does not extend the chain. */

    tui_textinput_free(input);
}

static void test_consecutive_backward_kills_prepend(void)
{
    TuiTextInput *input = tui_textinput_create(NULL);
    run_update(input, tui_msg_focus());
    send_string(input, "aaa bbb ccc");
    /* cursor at end (11) */

    run_update(input, tui_msg_key(TUI_KEY_NONE, 'w', TUI_MOD_CTRL));
    run_update(input, tui_msg_key(TUI_KEY_NONE, 'w', TUI_MOD_CTRL));

    /* Kills backward, but the ring reads in document order. */
    assert(kill_len(input) == 7);
    assert(memcmp(kill_text(input), "bbb ccc", 7) == 0);
    assert(strcmp(tui_textinput_text(input), "aaa ") == 0);

    tui_textinput_free(input);
}

/* ---------- Windows / macOS editing keys ---------- */

static void test_meta_left_right_is_line_start_end(void)
{
    TuiTextInput *input = multiline_input("foo\nbar baz");
    assert(tui_textinput_cursor(input) == 11);

    run_update(input, tui_msg_key(TUI_KEY_LEFT, 0, TUI_MOD_META));
    assert(tui_textinput_cursor(input) == 4); /* start of the second line */

    run_update(input, tui_msg_key(TUI_KEY_RIGHT, 0, TUI_MOD_META));
    assert(tui_textinput_cursor(input) == 11); /* end of it */

    tui_textinput_free(input);
}

static void test_meta_up_down_is_buffer_start_end(void)
{
    TuiTextInput *input = multiline_input("aaa\nbbb\nccc");
    tui_textinput_set_cursor(input, 5); /* middle of line 2 */

    run_update(input, tui_msg_key(TUI_KEY_UP, 0, TUI_MOD_META));
    assert(tui_textinput_cursor(input) == 0);

    tui_textinput_set_cursor(input, 5);
    run_update(input, tui_msg_key(TUI_KEY_DOWN, 0, TUI_MOD_META));
    assert(tui_textinput_cursor(input) == 11);

    tui_textinput_free(input);
}

static void test_ctrl_home_end_is_buffer_start_end(void)
{
    TuiTextInput *input = multiline_input("aaa\nbbb\nccc");
    tui_textinput_set_cursor(input, 5);

    run_update(input, tui_msg_key(TUI_KEY_HOME, 0, TUI_MOD_CTRL));
    assert(tui_textinput_cursor(input) == 0);

    tui_textinput_set_cursor(input, 5);
    run_update(input, tui_msg_key(TUI_KEY_END, 0, TUI_MOD_CTRL));
    assert(tui_textinput_cursor(input) == 11);

    /* Plain Home/End still mean the LINE, as they always did. */
    run_update(input, tui_msg_key(TUI_KEY_HOME, 0, TUI_MOD_NONE));
    assert(tui_textinput_cursor(input) == 8);
    run_update(input, tui_msg_key(TUI_KEY_END, 0, TUI_MOD_NONE));
    assert(tui_textinput_cursor(input) == 11);

    tui_textinput_free(input);
}

static void test_meta_backspace_kills_to_line_start(void)
{
    TuiTextInput *input = tui_textinput_create(NULL);
    run_update(input, tui_msg_focus());
    send_string(input, "foo bar");

    TuiUpdateResult r = run_update(
        input, tui_msg_key(TUI_KEY_BACKSPACE, 0, TUI_MOD_META));
    assert(r.cmd == NULL);
    assert(strcmp(tui_textinput_text(input), "") == 0);
    assert(kill_len(input) == 7);
    assert(memcmp(kill_text(input), "foo bar", 7) == 0);
    tui_textinput_free(input);

    /* On line 2 only that line's prefix dies; the '\n' before it stays. */
    input = multiline_input("one\ntwo");
    run_update(input, tui_msg_key(TUI_KEY_BACKSPACE, 0, TUI_MOD_META));
    assert(strcmp(tui_textinput_text(input), "one\n") == 0);
    assert(kill_len(input) == 3);
    assert(memcmp(kill_text(input), "two", 3) == 0);
    tui_textinput_free(input);
}

static void test_alt_backspace_kills_word_backward(void)
{
    TuiTextInput *input = tui_textinput_create(NULL);
    run_update(input, tui_msg_focus());
    send_string(input, "foo bar");

    /* ESC DEL in iTerm2 / Terminal.app, CSI 127;3u under kitty: the same
     * message either way, and the same kill. */
    TuiUpdateResult r = run_update(
        input, tui_msg_key(TUI_KEY_BACKSPACE, 0, TUI_MOD_ALT));
    assert(r.cmd == NULL);
    assert(strcmp(tui_textinput_text(input), "foo ") == 0);
    assert(kill_len(input) == 3);
    assert(memcmp(kill_text(input), "bar", 3) == 0);

    tui_textinput_free(input);
}

static void test_alt_b_f_d_word_motion_and_kill(void)
{
    TuiTextInput *input = tui_textinput_create(NULL);
    run_update(input, tui_msg_focus());
    send_string(input, "foo bar baz");

    send_alt(input, 'b');
    assert(tui_textinput_cursor(input) == 8);
    send_alt(input, 'b');
    assert(tui_textinput_cursor(input) == 4);
    send_alt(input, 'f');
    assert(tui_textinput_cursor(input) == 8);

    send_alt(input, 'd');
    assert(strcmp(tui_textinput_text(input), "foo bar ") == 0);
    assert(kill_len(input) == 3);
    assert(memcmp(kill_text(input), "baz", 3) == 0);

    tui_textinput_free(input);
}

static void test_meta_a_selects_all_then_typing_replaces(void)
{
    TuiTextInput *input = tui_textinput_create(NULL);
    run_update(input, tui_msg_focus());
    send_string(input, "abc");

    send_meta(input, 'a');
    assert(tui_textinput_has_mark(input) == 1);
    assert(tui_textinput_mark(input) == 0);
    assert(tui_textinput_cursor(input) == 3);

    send_char(input, 'x');
    assert(strcmp(tui_textinput_text(input), "x") == 0);

    tui_textinput_free(input);
}

static void test_meta_c_copies_selection_only(void)
{
    TuiTextInput *input = tui_textinput_create(NULL);
    run_update(input, tui_msg_focus());
    ClipSink sink = { 0 };
    tui_textinput_set_clipboard_hook(input, clip_sink, &sink);
    send_string(input, "abcdef");
    tui_textinput_set_cursor(input, 0);
    for (int i = 0; i < 2; i++)
        run_update(input, tui_msg_key(TUI_KEY_RIGHT, 0, TUI_MOD_SHIFT));

    TuiUpdateResult r = run_update(
        input, tui_msg_key(TUI_KEY_NONE, 'c', TUI_MOD_META));
    assert(r.cmd == NULL);
    assert(sink.calls == 1);
    assert(sink.kind == TUI_TEXTINPUT_CLIP_COPY);
    assert(sink.len == 2);
    assert(strcmp(sink.text, "ab") == 0);
    /* A copy is not an edit: text and selection survive. */
    assert(strcmp(tui_textinput_text(input), "abcdef") == 0);
    assert(tui_textinput_has_mark(input) == 1);
    assert(kill_len(input) == 0);

    tui_textinput_free(input);

    /* No selection: copies nothing at all (no whole-input fallback). */
    input = tui_textinput_create(NULL);
    run_update(input, tui_msg_focus());
    ClipSink empty = { 0 };
    tui_textinput_set_clipboard_hook(input, clip_sink, &empty);
    send_string(input, "abc");
    r = run_update(input, tui_msg_key(TUI_KEY_NONE, 'c', TUI_MOD_META));
    assert(r.cmd == NULL);
    assert(empty.calls == 0);
    assert(strcmp(tui_textinput_text(input), "abc") == 0);
    tui_textinput_free(input);
}

static void test_meta_x_cuts_selection(void)
{
    TuiTextInput *input = tui_textinput_create(NULL);
    run_update(input, tui_msg_focus());
    ClipSink sink = { 0 };
    tui_textinput_set_clipboard_hook(input, clip_sink, &sink);
    send_string(input, "abcdef");
    tui_textinput_set_cursor(input, 1);
    for (int i = 0; i < 2; i++)
        run_update(input, tui_msg_key(TUI_KEY_RIGHT, 0, TUI_MOD_SHIFT));

    TuiUpdateResult r = run_update(
        input, tui_msg_key(TUI_KEY_NONE, 'x', TUI_MOD_META));
    assert(r.cmd == NULL);
    assert(strcmp(tui_textinput_text(input), "adef") == 0);
    assert(sink.calls == 1);
    assert(sink.kind == TUI_TEXTINPUT_CLIP_CUT);
    assert(sink.len == 2);
    assert(strcmp(sink.text, "bc") == 0);
    /* A cut enters the ring, and it is exactly the cut bytes. */
    assert(kill_len(input) == 2);
    assert(memcmp(kill_text(input), "bc", 2) == 0);

    tui_textinput_free(input);
}

static void test_meta_x_without_selection_is_noop(void)
{
    TuiTextInput *input = tui_textinput_create(NULL);
    run_update(input, tui_msg_focus());
    ClipSink sink = { 0 };
    tui_textinput_set_clipboard_hook(input, clip_sink, &sink);
    send_string(input, "abc");

    TuiUpdateResult r = run_update(
        input, tui_msg_key(TUI_KEY_NONE, 'x', TUI_MOD_META));
    assert(r.cmd == NULL);
    assert(strcmp(tui_textinput_text(input), "abc") == 0);
    assert(sink.calls == 0);
    assert(kill_text(input) == NULL);

    tui_textinput_free(input);
}

static void test_ctrl_delete_kills_word_forward(void)
{
    TuiTextInput *input = tui_textinput_create(NULL);
    run_update(input, tui_msg_focus());
    send_string(input, "foo bar");
    tui_textinput_set_cursor(input, 0);

    run_update(input, tui_msg_key(TUI_KEY_DELETE, 0, TUI_MOD_CTRL));
    assert(strcmp(tui_textinput_text(input), "bar") == 0);
    assert(kill_len(input) == 4);
    assert(memcmp(kill_text(input), "foo ", 4) == 0);

    tui_textinput_free(input);
}

static void test_shift_delete_cuts_the_selection(void)
{
    TuiTextInput *input = tui_textinput_create(NULL);
    run_update(input, tui_msg_focus());
    ClipSink sink = { 0 };
    tui_textinput_set_clipboard_hook(input, clip_sink, &sink);
    send_string(input, "abcdef");
    tui_textinput_set_cursor(input, 3);
    for (int i = 0; i < 2; i++)
        run_update(input, tui_msg_key(TUI_KEY_RIGHT, 0, TUI_MOD_SHIFT));

    run_update(input, tui_msg_key(TUI_KEY_DELETE, 0, TUI_MOD_SHIFT));
    assert(strcmp(tui_textinput_text(input), "abcf") == 0);
    assert(tui_textinput_cursor(input) == 3);
    assert(sink.calls == 1);
    assert(sink.kind == TUI_TEXTINPUT_CLIP_CUT);
    assert(strcmp(sink.text, "de") == 0);

    /* Without a selection Shift+Delete is a no-op, not a forward delete. */
    run_update(input, tui_msg_key(TUI_KEY_DELETE, 0, TUI_MOD_SHIFT));
    assert(strcmp(tui_textinput_text(input), "abcf") == 0);
    assert(sink.calls == 1);

    tui_textinput_free(input);
}

static void test_meta_v_and_shift_insert_request_paste(void)
{
    TuiTextInput *input = tui_textinput_create(NULL);
    run_update(input, tui_msg_focus());
    ClipSink sink = { 0 };
    tui_textinput_set_clipboard_hook(input, clip_sink, &sink);
    send_string(input, "abc");

    TuiUpdateResult r = run_update(
        input, tui_msg_key(TUI_KEY_NONE, 'v', TUI_MOD_META));
    assert(r.cmd == NULL);
    assert(sink.calls == 1);
    assert(sink.kind == TUI_TEXTINPUT_CLIP_PASTE_REQUEST);
    assert(sink.null_text);
    assert(sink.len == 0);

    r = run_update(input, tui_msg_key(TUI_KEY_INSERT, 0, TUI_MOD_SHIFT));
    assert(r.cmd == NULL);
    assert(sink.calls == 2);
    assert(sink.kind == TUI_TEXTINPUT_CLIP_PASTE_REQUEST);
    assert(sink.null_text);
    /* The component never inserts anything on its own: the app owns the
     * clipboard read. */
    assert(strcmp(tui_textinput_text(input), "abc") == 0);

    tui_textinput_free(input);
}

static void test_meta_q_inserts_nothing(void)
{
    TuiTextInput *input = tui_textinput_create(NULL);
    run_update(input, tui_msg_focus());
    ClipSink sink = { 0 };
    tui_textinput_set_clipboard_hook(input, clip_sink, &sink);
    send_string(input, "abc");

    send_meta(input, 'q');
    assert(strcmp(tui_textinput_text(input), "abc") == 0);
    assert(tui_textinput_cursor(input) == 3);
    assert(sink.calls == 0);

    tui_textinput_free(input);
}

static void test_ctrl_z_undo_leaves_stack_shallow(void)
{
    TuiTextInput *input = tui_textinput_create(NULL);
    run_update(input, tui_msg_focus());
    send_char(input, 'a');
    send_char(input, 'b');
    assert(tui_textinput_undo_depth(input) == 2);

    run_update(input, tui_msg_key(TUI_KEY_NONE, 'z', TUI_MOD_CTRL));
    assert(strcmp(tui_textinput_text(input), "a") == 0);
    assert(tui_textinput_undo_depth(input) == 1);

    run_update(input, tui_msg_key(TUI_KEY_NONE, 'z', TUI_MOD_CTRL));
    assert(strcmp(tui_textinput_text(input), "") == 0);
    /* Undo did not grow the stack: the snapshot it took was dropped. */
    assert(tui_textinput_undo_depth(input) == 0);

    /* Cmd+Z behaves identically. */
    send_char(input, 'x');
    send_char(input, 'y');
    assert(tui_textinput_undo_depth(input) == 2);
    send_meta(input, 'z');
    assert(strcmp(tui_textinput_text(input), "x") == 0);
    assert(tui_textinput_undo_depth(input) == 1);
    send_meta(input, 'z');
    assert(strcmp(tui_textinput_text(input), "") == 0);
    assert(tui_textinput_undo_depth(input) == 0);

    tui_textinput_free(input);
}

static void test_ctrl_shift_c_copies(void)
{
    TuiTextInput *input = tui_textinput_create(NULL);
    run_update(input, tui_msg_focus());
    ClipSink sink = { 0 };
    tui_textinput_set_clipboard_hook(input, clip_sink, &sink);
    send_string(input, "hello");
    tui_textinput_set_cursor(input, 0);
    for (int i = 0; i < 5; i++)
        run_update(input, tui_msg_key(TUI_KEY_RIGHT, 0, TUI_MOD_SHIFT));

    run_update(input, tui_msg_key(TUI_KEY_NONE, 'C',
                                  TUI_MOD_CTRL | TUI_MOD_SHIFT));
    assert(sink.calls == 1);
    assert(sink.kind == TUI_TEXTINPUT_CLIP_COPY);
    assert(sink.len == 5);
    assert(strcmp(sink.text, "hello") == 0);

    /* Ctrl+Shift+V requests a paste. */
    run_update(input, tui_msg_key(TUI_KEY_NONE, 'V',
                                  TUI_MOD_CTRL | TUI_MOD_SHIFT));
    assert(sink.calls == 2);
    assert(sink.kind == TUI_TEXTINPUT_CLIP_PASTE_REQUEST);

    tui_textinput_free(input);
}

static void test_ctrl_insert_copies(void)
{
    TuiTextInput *input = tui_textinput_create(NULL);
    run_update(input, tui_msg_focus());
    ClipSink sink = { 0 };
    tui_textinput_set_clipboard_hook(input, clip_sink, &sink);
    send_string(input, "hello");
    tui_textinput_set_cursor(input, 2);
    for (int i = 0; i < 3; i++)
        run_update(input, tui_msg_key(TUI_KEY_RIGHT, 0, TUI_MOD_SHIFT));

    run_update(input, tui_msg_key(TUI_KEY_INSERT, 0, TUI_MOD_CTRL));
    assert(sink.calls == 1);
    assert(sink.kind == TUI_TEXTINPUT_CLIP_COPY);
    assert(sink.len == 3);
    assert(strcmp(sink.text, "llo") == 0);

    tui_textinput_free(input);
}

static void test_plain_ctrl_v_is_untouched(void)
{
    TuiTextInput *input = tui_textinput_create(NULL);
    run_update(input, tui_msg_focus());
    ClipSink sink = { 0 };
    tui_textinput_set_clipboard_hook(input, clip_sink, &sink);
    send_string(input, "abc");

    /* readline wins: Ctrl+V has no binding and must stay that way. */
    run_update(input, tui_msg_key(TUI_KEY_NONE, 'v', TUI_MOD_CTRL));
    assert(sink.calls == 0);
    assert(strcmp(tui_textinput_text(input), "abc") == 0);
    assert(tui_textinput_cursor(input) == 3);

    tui_textinput_free(input);
}

static void test_ctrl_a_moves_to_line_start_by_default(void)
{
    TuiTextInput *input = multiline_input("aaa\nbbb");
    assert(tui_textinput_cursor(input) == 7);

    run_update(input, tui_msg_key(TUI_KEY_NONE, 'a', TUI_MOD_CTRL));
    assert(tui_textinput_cursor(input) == 4);
    assert(tui_textinput_has_mark(input) == 0);

    tui_textinput_free(input);
}

static void test_ctrl_a_select_all_when_enabled(void)
{
    TuiTextInput *input = multiline_input("aaa\nbbb");
    tui_textinput_set_ctrl_a_select_all(input, 1);

    run_update(input, tui_msg_key(TUI_KEY_NONE, 'a', TUI_MOD_CTRL));
    assert(tui_textinput_has_mark(input) == 1);
    assert(tui_textinput_mark(input) == 0);
    assert(tui_textinput_cursor(input) == tui_textinput_len(input));
    /* Same selection semantics as Cmd+A, not a second select-all. */

    send_char(input, 'x');
    assert(strcmp(tui_textinput_text(input), "x") == 0);
    tui_textinput_free(input);

    /* ...and a plain motion collapses it instead of moving past it. */
    input = multiline_input("aaa\nbbb");
    tui_textinput_set_ctrl_a_select_all(input, 1);
    run_update(input, tui_msg_key(TUI_KEY_NONE, 'a', TUI_MOD_CTRL));
    run_update(input, tui_msg_key(TUI_KEY_LEFT, 0, TUI_MOD_NONE));
    assert(tui_textinput_has_mark(input) == 0);
    assert(tui_textinput_cursor(input) == 6);
    tui_textinput_free(input);
}

static void test_meta_a_selects_all_without_the_knob(void)
{
    TuiTextInput *input = multiline_input("abc");

    send_meta(input, 'a');
    assert(tui_textinput_has_mark(input) == 1);
    assert(tui_textinput_mark(input) == 0);
    assert(tui_textinput_cursor(input) == 3);

    tui_textinput_free(input);
}

/* Every kind the hook can report, in one table. */
static void test_clipboard_hook_kinds(void)
{
    ClipSink sink = { 0 };

    /* KILL */
    TuiTextInput *input = tui_textinput_create(NULL);
    run_update(input, tui_msg_focus());
    tui_textinput_set_clipboard_hook(input, clip_sink, &sink);
    send_string(input, "abc");
    tui_textinput_set_cursor(input, 0);
    run_update(input, tui_msg_key(TUI_KEY_NONE, 'k', TUI_MOD_CTRL));
    assert(sink.kind == TUI_TEXTINPUT_CLIP_KILL);
    assert(sink.len == 3);
    assert(strcmp(sink.text, "abc") == 0);
    tui_textinput_free(input);

    /* COPY */
    input = tui_textinput_create(NULL);
    run_update(input, tui_msg_focus());
    tui_textinput_set_clipboard_hook(input, clip_sink, &sink);
    send_string(input, "abc");
    tui_textinput_set_cursor(input, 0);
    run_update(input, tui_msg_key(TUI_KEY_RIGHT, 0, TUI_MOD_SHIFT));
    run_update(input, tui_msg_key(TUI_KEY_NONE, 'c', TUI_MOD_META));
    assert(sink.kind == TUI_TEXTINPUT_CLIP_COPY);
    assert(sink.len == 1);
    assert(strcmp(sink.text, "a") == 0);
    tui_textinput_free(input);

    /* CUT */
    input = tui_textinput_create(NULL);
    run_update(input, tui_msg_focus());
    tui_textinput_set_clipboard_hook(input, clip_sink, &sink);
    send_string(input, "abc");
    tui_textinput_set_cursor(input, 0);
    run_update(input, tui_msg_key(TUI_KEY_RIGHT, 0, TUI_MOD_SHIFT));
    run_update(input, tui_msg_key(TUI_KEY_NONE, 'x', TUI_MOD_META));
    assert(sink.kind == TUI_TEXTINPUT_CLIP_CUT);
    assert(sink.len == 1);
    assert(strcmp(sink.text, "a") == 0);
    tui_textinput_free(input);

    /* PASTE_REQUEST: no text at all. */
    input = tui_textinput_create(NULL);
    run_update(input, tui_msg_focus());
    tui_textinput_set_clipboard_hook(input, clip_sink, &sink);
    send_meta(input, 'v');
    assert(sink.kind == TUI_TEXTINPUT_CLIP_PASTE_REQUEST);
    assert(sink.null_text);
    assert(sink.len == 0);
    tui_textinput_free(input);
}

static void test_edit_clears_mark(void)
{
    TuiTextInput *input = tui_textinput_create(NULL);
    run_update(input, tui_msg_focus());
    send_string(input, "abc");
    run_update(input, tui_msg_key(TUI_KEY_NONE, ' ', TUI_MOD_CTRL));
    assert(tui_textinput_has_mark(input) == 1);

    /* Insert a character — mark should clear. */
    send_char(input, 'x');
    assert(tui_textinput_has_mark(input) == 0);

    tui_textinput_free(input);
}

static void test_escape_clears_mark(void)
{
    TuiTextInput *input = tui_textinput_create(NULL);
    run_update(input, tui_msg_focus());
    send_string(input, "abc");
    run_update(input, tui_msg_key(TUI_KEY_NONE, ' ', TUI_MOD_CTRL));
    assert(tui_textinput_has_mark(input) == 1);

    run_update(input, tui_msg_key(TUI_KEY_ESCAPE, 0, 0));
    assert(tui_textinput_has_mark(input) == 0);

    tui_textinput_free(input);
}

static void test_view_renders_selection_with_reverse(void)
{
    TuiTextInput *input = tui_textinput_create(NULL);
    run_update(input, tui_msg_focus());
    send_string(input, "hello");
    tui_textinput_set_cursor(input, 0);
    run_update(input, tui_msg_key(TUI_KEY_NONE, ' ', TUI_MOD_CTRL));
    /* Move cursor to byte 3 → selection [0,3) = "hel" */
    for (int i = 0; i < 3; i++)
        run_update(input, tui_msg_key(TUI_KEY_NONE, 'f', TUI_MOD_CTRL));

    DynamicBuffer *buf = dynamic_buffer_create(256);
    tui_textinput_view(input, buf);
    const char *out = dynamic_buffer_data(buf);
    /* SGR_REVERSE is "\033[7m" */
    assert(strstr(out, "\033[7m") != NULL);
    dynamic_buffer_destroy(buf);

    tui_textinput_free(input);
}

/* ---------- horizontal scroll / overflow ---------- */

static void test_overflow_single_line(void)
{
    TuiTextInputConfig cfg = { 0 };
    TuiTextInput *input = tui_textinput_create(&cfg);
    tui_textinput_set_show_prompt(input, 0);
    set_width(input, 20);

    for (int i = 0; i < 30; i++)
        send_char(input, 'a' + (i % 26));

    /* Window must have shifted right and stay within content_width */
    assert(hoff(input) > 0);
    assert(hoff_right(input) - hoff(input) <= 20);
    assert(hoff_right(input) >= 30); /* cursor visible at right edge */

    tui_textinput_free(input);
}

static void test_overflow_multiline_cursor_line(void)
{
    TuiTextInputConfig cfg = { .multiline = 1 };
    TuiTextInput *input = tui_textinput_create(&cfg);
    tui_textinput_set_show_prompt(input, 0);
    set_width(input, 20);

    /* Short first line, then a long second line. In multiline mode
     * plain Enter submits (clears the buffer); Shift+Enter inserts
     * a literal newline — see src/components/textinput.c:886. */
    send_string(input, "short");
    TuiUpdateResult r = tui_textinput_update(
        input, tui_msg_key(TUI_KEY_ENTER, 0, TUI_MOD_SHIFT));
    if (r.cmd)
        tui_cmd_free(r.cmd);
    for (int i = 0; i < 40; i++)
        send_char(input, 'a' + (i % 26));

    /* Offsets reflect cursor's logical line (the long second line),
     * not a global codepoint index across the whole buffer. */
    assert(hoff(input) > 0);
    assert(hoff_right(input) - hoff(input) <= 20);
    /* offset_right is in line-local codepoint space and includes the
     * cursor sentinel (one past the last character). For a 40-char
     * second line that's 41 — see the single-line case at line 677
     * (30 chars → offset_right == 31). If offsets were global it
     * would land in the 40s+ once you count "short\n" prefix bytes. */
    assert(hoff_right(input) <= 41);

    tui_textinput_free(input);
}

static void test_overflow_resize_recomputes(void)
{
    TuiTextInputConfig cfg = { 0 };
    TuiTextInput *input = tui_textinput_create(&cfg);
    tui_textinput_set_show_prompt(input, 0);
    set_width(input, 80);

    for (int i = 0; i < 50; i++)
        send_char(input, 'a' + (i % 26));

    /* All 50 chars fit within 80 cols → no scroll yet */
    assert(hoff(input) == 0);

    /* Resize narrower without further input — offsets must update */
    set_width(input, 20);
    assert(hoff(input) > 0);
    assert(hoff_right(input) - hoff(input) <= 20);

    tui_textinput_free(input);
}

static void test_overflow_cursor_left_scrolls_back(void)
{
    TuiTextInputConfig cfg = { 0 };
    TuiTextInput *input = tui_textinput_create(&cfg);
    tui_textinput_set_show_prompt(input, 0);
    set_width(input, 20);

    for (int i = 0; i < 40; i++)
        send_char(input, 'a' + (i % 26));
    assert(hoff(input) > 0);

    /* Move cursor to start of line — offset must reset to 0 */
    run_update(input, tui_msg_key(TUI_KEY_NONE, 'a', TUI_MOD_CTRL));
    assert(hoff(input) == 0);

    tui_textinput_free(input);
}

/* ---------- cursor() tests ---------- */

static void test_cursor_pos_focused_absolute(void)
{
    TuiTextInputConfig cfg = { .prompt = "> ", .multiline = 0 };
    TuiTextInput *input = tui_textinput_create(&cfg);
    run_update(input, tui_msg_focus());
    set_width(input, 80);
    tui_textinput_set_placement(input, 5);

    send_string(input, "abc");

    TuiCursor c = tui_textinput_cursor_pos(input);
    assert(c.visible == 1);
    assert(c.row == 5);
    /* prompt_len(2) + cursor_cp(3) + 1 (1-indexed) = 6 */
    assert(c.col == 6);

    tui_textinput_free(input);
}

static void test_cursor_pos_blurred(void)
{
    TuiTextInputConfig cfg = { .prompt = "> ", .multiline = 0 };
    TuiTextInput *input = tui_textinput_create(&cfg);
    set_width(input, 80);
    tui_textinput_set_placement(input, 5);
    run_update(input, tui_msg_blur());

    TuiCursor c = tui_textinput_cursor_pos(input);
    assert(c.visible == 0);

    tui_textinput_free(input);
}

static void test_cursor_pos_relative_abstains(void)
{
    /* No terminal_row set → inline mode → cursor is visible with
     * row 1 as relative reference. The runtime converts this to
     * relative cursor movement in inline flush. */
    TuiTextInput *input = tui_textinput_create(NULL);
    run_update(input, tui_msg_focus());
    send_string(input, "hello");

    TuiCursor c = tui_textinput_cursor_pos(input);
    assert(c.visible == 1);
    assert(c.row == 1); /* relative reference row */
    /* col = 0 prompt + 5 chars + 1 (1-indexed) = 6 */
    assert(c.col == 6);

    tui_textinput_free(input);
}

static void test_cursor_pos_multiline(void)
{
    TuiTextInputConfig cfg = { .prompt = ">>> ", .multiline = 1 };
    TuiTextInput *input = tui_textinput_create(&cfg);
    run_update(input, tui_msg_focus());
    set_width(input, 80);
    tui_textinput_set_placement(input, 10);

    /* Build "ab\ncd" with cursor at end (row=1, col=2). Newline insertion
     * in multiline mode goes through Ctrl+J, the same path used when the
     * parser sees a literal 0x0A byte from the terminal. */
    send_char(input, 'a');
    send_char(input, 'b');
    tui_textinput_update(input,
                         tui_msg_key(TUI_KEY_NONE, 'j', TUI_MOD_CTRL));
    send_char(input, 'c');
    send_char(input, 'd');

    TuiCursor c = tui_textinput_cursor_pos(input);
    assert(c.visible == 1);
    /* row: terminal_row(10) + cursor_row(1) = 11
     * col: cursor_col(2) - offset(0) + prompt_len(4) + 1 = 7 */
    assert(c.row == 11);
    assert(c.col == 7);

    tui_textinput_free(input);
}

static void test_view_no_longer_emits_trailing_cup(void)
{
    /* With Bubbletea v2 alignment, view() must not emit cursor positioning.
     * Single-line absolute mode used to emit "CSI <row>;<col>H" after the
     * prompt; verify it no longer appears. */
    TuiTextInputConfig cfg = { .prompt = "> ", .multiline = 0 };
    TuiTextInput *input = tui_textinput_create(&cfg);
    run_update(input, tui_msg_focus());
    set_width(input, 80);
    tui_textinput_set_placement(input, 7);
    send_string(input, "hi");

    DynamicBuffer *buf = dynamic_buffer_create(256);
    tui_textinput_view(input, buf);

    const char *data = dynamic_buffer_data(buf);
    /* The single CUP we expect is the row-positioning at start ("\x1b[7;1H"),
     * not a cursor-placement at the prompt. There must be exactly one ";1H"
     * (the line start) — cursor_visual_col would have been ";4H". */
    int found_row_start = strstr(data, "\x1b[7;1H") != NULL;
    int found_cursor_at_4 = strstr(data, "\x1b[7;4H") != NULL;
    assert(found_row_start == 1);
    assert(found_cursor_at_4 == 0);

    dynamic_buffer_destroy(buf);
    tui_textinput_free(input);
}

/* --- Styled-text highlight callback tests --- */

static char *mock_highlight(const char *text, size_t len, void *ud)
{
    (void)ud;
    char *out = malloc(len + 9);
    memcpy(out, "\033[1m", 4);
    memcpy(out + 4, text, len);
    memcpy(out + 4 + len, "\033[0m", 4);
    out[8 + len] = '\0';
    return out;
}

static void test_textinput_text_renderer_called(void)
{
    TuiTextInput *input = tui_textinput_create(NULL);
    tui_textinput_set_text_renderer(input, mock_highlight, NULL);
    send_string(input, "hello");
    DynamicBuffer *buf = dynamic_buffer_create(0);
    tui_textinput_view(input, buf);
    const char *rendered = dynamic_buffer_data(buf);
    assert(strstr(rendered, "\033[1m") != NULL);
    assert(strstr(rendered, "hello") != NULL);
    assert(strstr(rendered, "\033[0m") != NULL);
    dynamic_buffer_destroy(buf);
    tui_textinput_free(input);
}

static void test_textinput_no_renderer_plain_text(void)
{
    TuiTextInput *input = tui_textinput_create(NULL);
    send_string(input, "hello");
    DynamicBuffer *buf = dynamic_buffer_create(0);
    tui_textinput_view(input, buf);
    const char *rendered = dynamic_buffer_data(buf);
    assert(strstr(rendered, "hello") != NULL);
    /* No SGR color/bold sequences in the text (only erase/cursor ok) */
    assert(strstr(rendered, "\033[1m") == NULL);
    assert(strstr(rendered, "\033[0m") == NULL);
    dynamic_buffer_destroy(buf);
    tui_textinput_free(input);
}

/* --- Inline cursor positioning tests --- */

static void test_textinput_inline_cursor_visible(void)
{
    TuiTextInput *input = tui_textinput_create(NULL);
    tui_textinput_set_placement(input, 5);
    send_string(input, "hello");
    TuiCursor c = tui_textinput_cursor_pos(input);
    assert(c.visible == 1);
    assert(c.row >= 5);
    tui_textinput_free(input);
}

static void test_textinput_inline_cursor_column(void)
{
    TuiTextInputConfig cfg = { .prompt = ">>> " };
    TuiTextInput *input = tui_textinput_create(&cfg);
    tui_textinput_set_placement(input, 1);
    send_string(input, "hi");
    /* cursor after "hi" = col 7 (4 prompt + 2 text + 1 for 1-indexed) */
    TuiCursor c = tui_textinput_cursor_pos(input);
    assert(c.visible == 1);
    assert(c.col == 7);
    tui_textinput_free(input);
}

/* --- Newline insertion tests --- */

/* Ctrl+D on empty input is a no-op (textinput never decides to quit) */
static void test_ctrl_d_empty_is_noop(void)
{
    TuiTextInput *input = tui_textinput_create(NULL);
    TuiUpdateResult r = tui_textinput_update(input,
                                             tui_msg_key(TUI_KEY_NONE, 'd', TUI_MOD_CTRL));
    assert(r.cmd == NULL);
    assert(tui_textinput_len(input) == 0);
    tui_textinput_free(input);
}

/* Ctrl+D on non-empty input deletes char under cursor */
static void test_ctrl_d_nonempty_deletes_char(void)
{
    TuiTextInput *input = tui_textinput_create(NULL);
    send_string(input, "hello");
    /* Move cursor to middle (between 'l' and 'l') */
    tui_textinput_set_cursor(input, 3);
    TuiUpdateResult r = tui_textinput_update(input,
                                             tui_msg_key(TUI_KEY_NONE, 'd', TUI_MOD_CTRL));
    assert(r.cmd == NULL);
    /* "hello" with cursor at 3 → delete 'l' at pos 3 → "helo" */
    assert(strcmp(tui_textinput_text(input), "helo") == 0);
    tui_textinput_free(input);
}

/* Ctrl+D on empty multiline input is also a no-op (no quit) */
static void test_ctrl_d_empty_multiline_is_noop(void)
{
    TuiTextInputConfig cfg = { .multiline = 1 };
    TuiTextInput *input = tui_textinput_create(&cfg);
    TuiUpdateResult r = tui_textinput_update(input,
                                             tui_msg_key(TUI_KEY_NONE, 'd', TUI_MOD_CTRL));
    assert(r.cmd == NULL);
    tui_textinput_free(input);
}

/* The parser sends Ctrl+D as TUI_MSG_EOF, not as a key press: the component
 * has to act on the message itself, or Ctrl+D does nothing in every app that
 * forwards what it is given. */
static void test_eof_message_deletes_char_under_cursor(void)
{
    TuiTextInput *input = tui_textinput_create(NULL);
    run_update(input, tui_msg_focus());
    send_string(input, "hello");
    tui_textinput_set_cursor(input, 3);
    run_update(input, tui_msg_eof());
    assert(strcmp(tui_textinput_text(input), "helo") == 0);
    assert(tui_textinput_cursor(input) == 3);
    tui_textinput_free(input);
}

/* At end of line there is nothing under the cursor: the message is a no-op. */
static void test_eof_message_at_end_of_line_is_noop(void)
{
    TuiTextInput *input = tui_textinput_create(NULL);
    run_update(input, tui_msg_focus());
    send_string(input, "hello");
    run_update(input, tui_msg_eof());
    assert(strcmp(tui_textinput_text(input), "hello") == 0);
    assert(tui_textinput_cursor(input) == 5);
    tui_textinput_free(input);
}

/* Empty input: an end-of-input the textinput does not act on. Quitting is
 * the app's decision (see tui_msg_eof), and this component never makes it. */
static void test_eof_message_on_empty_input_is_noop(void)
{
    TuiTextInput *input = tui_textinput_create(NULL);
    run_update(input, tui_msg_focus());
    run_update(input, tui_msg_eof());
    assert(tui_textinput_len(input) == 0);
    tui_textinput_free(input);
}

/* The EOF edit is an edit: one undo entry, and Ctrl+Z puts the character
 * back. */
static void test_eof_message_is_undoable(void)
{
    TuiTextInput *input = tui_textinput_create(NULL);
    run_update(input, tui_msg_focus());
    send_string(input, "hello");
    tui_textinput_set_cursor(input, 0);
    run_update(input, tui_msg_eof());
    assert(strcmp(tui_textinput_text(input), "ello") == 0);

    send_ctrl(input, 'z');
    assert(strcmp(tui_textinput_text(input), "hello") == 0);
    /* Undo did not grow the stack. */
    assert(tui_textinput_undo_depth(input) == 5);
    tui_textinput_free(input);
}

/* tui_msg_char('\n') sends a char message with rune 0x0A which is < 0x20,
 * so the textinput should NOT insert it — control characters are ignored
 * except Tab. Use TUI_KEY_ENTER + TUI_MOD_SHIFT for newline insertion. */
static void test_msg_char_newline_is_noop(void)
{
    TuiTextInputConfig cfg = { .multiline = 1 };
    TuiTextInput *input = tui_textinput_create(&cfg);
    send_string(input, "hello");
    /* Try to insert \n via char message — should be a no-op */
    TuiUpdateResult r = tui_textinput_update(input, tui_msg_char('\n', 0));
    if (r.cmd)
        tui_cmd_free(r.cmd);
    /* Text should still be "hello" with no newline */
    assert(strcmp(tui_textinput_text(input), "hello") == 0);
    assert(tui_textinput_line_count(input) == 1);
    tui_textinput_free(input);
}

/* Shift+Enter in multiline mode inserts a real newline */
static void test_shift_enter_inserts_newline(void)
{
    TuiTextInputConfig cfg = { .multiline = 1 };
    TuiTextInput *input = tui_textinput_create(&cfg);
    send_string(input, "hello");
    TuiUpdateResult r = tui_textinput_update(input,
                                             tui_msg_key(TUI_KEY_ENTER, 0, TUI_MOD_SHIFT));
    if (r.cmd)
        tui_cmd_free(r.cmd);
    send_string(input, "world");
    /* Text should be "hello\nworld" */
    assert(strcmp(tui_textinput_text(input), "hello\nworld") == 0);
    assert(tui_textinput_line_count(input) == 2);
    tui_textinput_free(input);
}

/* --- Multi-line relative rendering prefix tests --- */

/* In relative mode (terminal_row == 0), view() must emit EL_TO_END at
 * the start so each frame replaces the previous content instead of
 * appending to it. The row-0 column return is the RUNTIME's (the plan's
 * anchor CR), not the component's; without the EL, stale text would
 * still accumulate from wherever the cursor landed. */
static void test_multiline_relative_emits_clear_prefix(void)
{
    TuiTextInputConfig cfg = { .multiline = 1 };
    TuiTextInput *input = tui_textinput_create(&cfg);
    send_string(input, "hello");
    DynamicBuffer *buf = dynamic_buffer_create(0);
    tui_textinput_view(input, buf);
    const char *data = dynamic_buffer_data(buf);
    /* The row opens with EL_TO_END (CSI K) directly — no leading \r. */
    assert(strncmp(data, "\033[K", 3) == 0);
    dynamic_buffer_destroy(buf);
    tui_textinput_free(input);
}

/* In relative mode with multi-line content, each line after the first
 * should also get \r\n + EL_TO_END so wrapped lines don't accumulate */
static void test_multiline_relative_clears_between_lines(void)
{
    TuiTextInputConfig cfg = { .multiline = 1 };
    TuiTextInput *input = tui_textinput_create(&cfg);
    send_string(input, "hello");
    TuiUpdateResult r = tui_textinput_update(input,
                                             tui_msg_key(TUI_KEY_ENTER, 0, TUI_MOD_SHIFT));
    if (r.cmd)
        tui_cmd_free(r.cmd);
    send_string(input, "world");
    DynamicBuffer *buf = dynamic_buffer_create(0);
    tui_textinput_view(input, buf);
    const char *data = dynamic_buffer_data(buf);
    /* Should contain \r\n between lines, with EL_TO_END after */
    assert(strstr(data, "\r\n\033[K") != NULL);
    dynamic_buffer_destroy(buf);
    tui_textinput_free(input);
}

/* --- Soft wrapping tests --- */

static void test_soft_wrap_height(void)
{
    TuiTextInput *input = tui_textinput_create(NULL);
    set_width(input, 10);
    tui_textinput_set_wrap(input, TUI_TEXTINPUT_WRAP);
    send_string(input, "abcdefghijklmno"); /* 15 chars, width 10 → 2 visual rows */
    assert(tui_textinput_visible_rows(input) == 2);
    tui_textinput_free(input);
}

static void test_soft_wrap_height_short(void)
{
    TuiTextInput *input = tui_textinput_create(NULL);
    set_width(input, 10);
    tui_textinput_set_wrap(input, TUI_TEXTINPUT_WRAP);
    send_string(input, "hello"); /* 5 chars fits in 10 → 1 row */
    assert(tui_textinput_visible_rows(input) == 1);
    tui_textinput_free(input);
}

static void test_soft_wrap_height_exact(void)
{
    TuiTextInput *input = tui_textinput_create(NULL);
    set_width(input, 10);
    tui_textinput_set_wrap(input, TUI_TEXTINPUT_WRAP);
    send_string(input, "abcdefghij"); /* exactly 10 → 1 row */
    assert(tui_textinput_visible_rows(input) == 1);
    tui_textinput_free(input);
}

static void test_soft_wrap_height_multiline(void)
{
    TuiTextInputConfig cfg = { .multiline = 1 };
    TuiTextInput *input = tui_textinput_create(&cfg);
    set_width(input, 10);
    tui_textinput_set_wrap(input, TUI_TEXTINPUT_WRAP);
    send_string(input, "hello");
    TuiUpdateResult r = tui_textinput_update(input, tui_msg_key(TUI_KEY_ENTER, 0, TUI_MOD_SHIFT));
    if (r.cmd)
        tui_cmd_free(r.cmd);
    send_string(input, "world!");
    assert(tui_textinput_visible_rows(input) == 2);
    tui_textinput_free(input);
}

static void test_soft_wrap_height_multiline_wrap(void)
{
    TuiTextInputConfig cfg = { .multiline = 1 };
    TuiTextInput *input = tui_textinput_create(&cfg);
    set_width(input, 10);
    tui_textinput_set_wrap(input, TUI_TEXTINPUT_WRAP);
    send_string(input, "abcdefghijklmno");
    TuiUpdateResult r = tui_textinput_update(input, tui_msg_key(TUI_KEY_ENTER, 0, TUI_MOD_SHIFT));
    if (r.cmd)
        tui_cmd_free(r.cmd);
    send_string(input, "xy");
    assert(tui_textinput_visible_rows(input) == 3);
    tui_textinput_free(input);
}

static void test_soft_wrap_cursor_row(void)
{
    TuiTextInput *input = tui_textinput_create(NULL);
    set_width(input, 10);
    tui_textinput_set_placement(input, 1);
    tui_textinput_set_wrap(input, TUI_TEXTINPUT_WRAP);
    send_string(input, "abcdefghijklmno"); /* 15 chars → 2 visual rows */
    TuiCursor c = tui_textinput_cursor_pos(input);
    assert(c.visible == 1);
    assert(c.row == 2);
    assert(c.col == 6);
    tui_textinput_free(input);
}

static void test_soft_wrap_disabled_default(void)
{
    TuiTextInput *input = tui_textinput_create(NULL);
    set_width(input, 10);
    send_string(input, "abcdefghijklmno");
    assert(tui_textinput_visible_rows(input) == 1);
    tui_textinput_free(input);
}

/* In multiline absolute mode, soft-wrap must split a long logical line
 * across visual rows (continuation-indented) instead of emitting the whole
 * line on one row for the terminal to auto-wrap. Regression: previously the
 * absolute multiline path ignored soft_wrap entirely and rendered each
 * logical line on a single row, so content past the terminal width spilled
 * (and garbled the screen with autowrap). */
static void test_soft_wrap_absolute_splits_into_visual_rows(void)
{
    TuiTextInputConfig cfg = { .multiline = 1 };
    TuiTextInput *input = tui_textinput_create(&cfg);
    tui_textinput_set_prompt(input, "> ");
    set_width(input, 10); /* content width = 8 */
    tui_textinput_set_placement(input, 1);
    tui_textinput_set_wrap(input, TUI_TEXTINPUT_WRAP);
    send_string(input, "abcdefghijklmno"); /* 15 chars -> 2 visual rows */

    DynamicBuffer *buf = dynamic_buffer_create(0);
    tui_textinput_view(input, buf);
    const char *data = dynamic_buffer_data(buf);

    /* Two absolute rows, the second indented under the text column. */
    assert(strstr(data, "\x1b[1;1H") != NULL);
    assert(strstr(data, "\x1b[2;1H") != NULL);
    assert(strstr(data, "> abcdefgh") != NULL);
    assert(strstr(data, "  ijklmno") != NULL);

    /* Cursor lands on the second visual row, after the 7 wrapped chars:
     * prompt width (2) + 7 + 1 (1-indexed) = 10. */
    TuiCursor c = tui_textinput_cursor_pos(input);
    assert(c.visible == 1);
    assert(c.row == 2);
    assert(c.col == 10);

    dynamic_buffer_destroy(buf);
    tui_textinput_free(input);
}

/* Row count emitted by soft-wrapped absolute rendering must match the height
 * reported by tui_textinput_visible_rows(), and the cursor's row must fall
 * within that range — otherwise the parent under-reserves space. */
static void test_soft_wrap_absolute_rows_match_height(void)
{
    TuiTextInputConfig cfg = { .multiline = 1 };
    TuiTextInput *input = tui_textinput_create(&cfg);
    tui_textinput_set_prompt(input, "> ");
    set_width(input, 12); /* content width = 10 */
    tui_textinput_set_placement(input, 1);
    tui_textinput_set_wrap(input, TUI_TEXTINPUT_WRAP);

    /* Two logical lines, both long enough to wrap. */
    send_string(input, "hello foo bar baz"); /* 18 chars, line 0 */
    TuiUpdateResult r = tui_textinput_update(
        input, tui_msg_key(TUI_KEY_ENTER, 0, TUI_MOD_SHIFT));
    if (r.cmd)
        tui_cmd_free(r.cmd);
    send_string(input, "second line"); /* 11 chars, line 1 */

    int height = tui_textinput_visible_rows(input);
    assert(height == 4); /* 2 + 2 visual rows */

    DynamicBuffer *buf = dynamic_buffer_create(0);
    tui_textinput_view(input, buf);
    const char *data = dynamic_buffer_data(buf);

    /* Count absolute row placements: CSI <n>;1H */
    int rows = 0;
    for (const char *p = data; (p = strstr(p, "\x1b[")) != NULL; p++) {
        if (p[2] >= '1' && p[2] <= '9')
            rows++;
    }
    assert(rows == height);

    /* Cursor must fall on one of the rendered rows. */
    TuiCursor c = tui_textinput_cursor_pos(input);
    assert(c.row >= 1 && c.row <= height);

    dynamic_buffer_destroy(buf);
    tui_textinput_free(input);
}

/* Single-line soft-wrap in absolute mode also spreads across visual rows. */
static void test_soft_wrap_absolute_single_line(void)
{
    TuiTextInput *input = tui_textinput_create(NULL);
    tui_textinput_set_prompt(input, "> ");
    set_width(input, 10);
    tui_textinput_set_placement(input, 1);
    tui_textinput_set_wrap(input, TUI_TEXTINPUT_WRAP);
    send_string(input, "abcdefghijklmno");

    DynamicBuffer *buf = dynamic_buffer_create(0);
    tui_textinput_view(input, buf);
    const char *data = dynamic_buffer_data(buf);

    assert(strstr(data, "\x1b[2;1H") != NULL);
    assert(strstr(data, "> abcdefgh") != NULL);
    assert(strstr(data, "  ijklmno") != NULL);

    dynamic_buffer_destroy(buf);
    tui_textinput_free(input);
}

/* With soft_wrap OFF, multiline absolute rendering keeps one row per
 * logical line and horizontally scrolls (unchanged behavior). */
static void test_no_soft_wrap_absolute_stays_single_row(void)
{
    TuiTextInputConfig cfg = { .multiline = 1 };
    TuiTextInput *input = tui_textinput_create(&cfg);
    tui_textinput_set_prompt(input, "> ");
    set_width(input, 10);
    tui_textinput_set_placement(input, 1);
    send_string(input, "abcdefghijklmno");

    DynamicBuffer *buf = dynamic_buffer_create(0);
    tui_textinput_view(input, buf);
    const char *data = dynamic_buffer_data(buf);

    assert(tui_textinput_visible_rows(input) == 1);
    assert(strstr(data, "\x1b[1;1H") != NULL);
    assert(strstr(data, "\x1b[2;1H") == NULL);

    dynamic_buffer_destroy(buf);
    tui_textinput_free(input);
}

/* When a soft-wrapped line shrinks back to fewer visual rows, the next frame
 * must erase the leftover rows (the runtime does not clear stale alt-screen
 * rows). Regression: backspacing across a wrap boundary used to leave the
 * vacated row rendered. */
static void test_soft_wrap_absolute_erases_surplus_rows(void)
{
    TuiTextInputConfig cfg = { .multiline = 1 };
    TuiTextInput *input = tui_textinput_create(&cfg);
    tui_textinput_set_prompt(input, "> ");
    set_width(input, 10); /* content width = 8 */
    tui_textinput_set_placement(input, 1);
    tui_textinput_set_wrap(input, TUI_TEXTINPUT_WRAP);
    send_string(input, "abcdefghijklmno"); /* 2 visual rows */

    DynamicBuffer *buf = dynamic_buffer_create(0);
    tui_textinput_view(input, buf); /* frame 1: two rows */
    dynamic_buffer_clear(buf);

    for (int i = 0; i < 10; i++)
        send_key(input, TUI_KEY_BACKSPACE);
    tui_textinput_view(input, buf); /* frame 2: one row */
    const char *data = dynamic_buffer_data(buf);

    /* Row 2 must be cleared (positioned + EL_TO_END), even though the current
     * frame only has one row of content. */
    assert(strstr(data, "\x1b[2;1H\x1b[K") != NULL);

    dynamic_buffer_destroy(buf);
    tui_textinput_free(input);
}

/* In RELATIVE mode (terminal_row unset — inline rendering) a soft-wrapped
 * logical line must be split into explicit visual rows separated by "\r\n"
 * + EL, with the continuation prompt indenting the wrapped rows. Regression:
 * relative mode emitted the whole line and let the terminal auto-wrap, so
 * the runtime (which counts frame rows by '\n') tracked fewer rows than were
 * painted and walked the cursor one row too far up on every frame. */
static void test_soft_wrap_relative_splits_into_rows(void)
{
    TuiTextInputConfig cfg = { .multiline = 1 };
    TuiTextInput *input = tui_textinput_create(&cfg);
    run_update(input, tui_msg_focus());
    tui_textinput_set_prompt(input, "> ");
    set_width(input, 10); /* content width = 8 */
    tui_textinput_set_wrap(input, TUI_TEXTINPUT_WRAP);
    send_string(input, "abcdefghijklmno"); /* 15 chars → 2 visual rows */

    assert(tui_textinput_visible_rows(input) == 2);

    DynamicBuffer *buf = dynamic_buffer_create(0);
    tui_textinput_view(input, buf);
    const char *data = dynamic_buffer_data(buf);

    /* Two explicit rows: prompt + 8 cells, then continuation + remainder. */
    assert(strstr(data, "\r\n\033[K") != NULL);
    assert(strstr(data, "> abcdefgh") != NULL);
    assert(strstr(data, "  ijklmno") != NULL);

    dynamic_buffer_destroy(buf);
    tui_textinput_free(input);
}

/* The runtime derives the inline frame height from the count of '\n' bytes
 * in the rendered content. For soft-wrapped relative output that count (+1)
 * must equal tui_textinput_visible_rows(), or the tracked and painted row
 * counts diverge. */
static void test_soft_wrap_relative_rows_match_height(void)
{
    TuiTextInputConfig cfg = { .multiline = 1 };
    TuiTextInput *input = tui_textinput_create(&cfg);
    run_update(input, tui_msg_focus());
    tui_textinput_set_prompt(input, "> ");
    set_width(input, 12); /* content width = 10 */
    tui_textinput_set_wrap(input, TUI_TEXTINPUT_WRAP);

    /* Two logical lines, both long enough to wrap. */
    send_string(input, "hello foo bar baz"); /* 18 chars → 2 rows */
    TuiUpdateResult r = tui_textinput_update(
        input, tui_msg_key(TUI_KEY_ENTER, 0, TUI_MOD_SHIFT));
    if (r.cmd)
        tui_cmd_free(r.cmd);
    send_string(input, "second line"); /* 11 chars → 2 rows */

    int height = tui_textinput_visible_rows(input);
    assert(height == 4);

    DynamicBuffer *buf = dynamic_buffer_create(0);
    tui_textinput_view(input, buf);
    const char *data = dynamic_buffer_data(buf);

    int newlines = 0;
    for (const char *p = data; *p; p++)
        if (*p == '\n')
            newlines++;
    /* Explicit row separators: visual rows = newlines + 1. */
    assert(newlines + 1 == height);

    dynamic_buffer_destroy(buf);
    tui_textinput_free(input);
}

/* A cursor at the end of a line whose length exactly fills the last visual
 * row belongs to that row's end, not a phantom next row. Reporting the
 * phantom row made the inline runtime move the cursor up one row too far
 * each frame — the walk-to-top-of-screen drift. */
static void test_soft_wrap_cursor_exact_wrap_boundary(void)
{
    TuiTextInputConfig cfg = { .multiline = 1 };
    TuiTextInput *input = tui_textinput_create(&cfg);
    run_update(input, tui_msg_focus());
    tui_textinput_set_prompt(input, "> ");
    set_width(input, 10); /* content width = 8 */
    tui_textinput_set_wrap(input, TUI_TEXTINPUT_WRAP);

    /* Exactly one row of content: cursor stays on row 1, at the row's end. */
    send_string(input, "abcdefgh");
    TuiCursor c = tui_textinput_cursor_pos(input);
    assert(c.visible == 1);
    assert(c.row == 1);
    assert(c.col == 10);

    /* Exactly two rows: cursor on row 2, not a phantom row 3. */
    send_string(input, "ijklmnop");
    c = tui_textinput_cursor_pos(input);
    assert(c.row == 2);
    assert(c.col == 10);
    assert(tui_textinput_visible_rows(input) == 2);

    tui_textinput_free(input);
}

/* ---------- no chrome row (the input is a text widget) ---------- */

/* The input owns no chrome row: its height, its cursor and its paint are
 * the input's own. The status row that used to live here is the nacre
 * statusline component's — a composing app paints it and adds its row to
 * the cursor row it declares. */
static void test_no_chrome_row_in_geometry(void)
{
    TuiTextInput *input = tui_textinput_create(NULL);
    run_update(input, tui_msg_focus());
    tui_textinput_set_prompt(input, "> ");
    send_string(input, "cmd");

    /* Height: the input's rows alone. Cursor: row 1, the prompt's row. */
    assert(tui_textinput_visible_rows(input) == 1);
    TuiCursor c = tui_textinput_cursor_pos(input);
    assert(c.visible == 1);
    assert(c.row == 1);
    assert(c.col == 2 + 3 + 1);

    /* The relative paint: no row-0 CR of its own (the runtime's plan
     * anchors the frame), so the row opens with EL directly. */
    DynamicBuffer *buf = dynamic_buffer_create(64);
    tui_textinput_view(input, buf);
    assert(strncmp(dynamic_buffer_data(buf), "\033[K> cmd", 10) == 0);

    /* Absolute mode: terminal_row IS the input's first row. */
    tui_textinput_set_placement(input, 5);
    dynamic_buffer_clear(buf);
    tui_textinput_view(input, buf);
    assert(strstr(dynamic_buffer_data(buf), "\033[5;1H\033[K> cmd") != NULL);
    c = tui_textinput_cursor_pos(input);
    assert(c.row == 5);

    dynamic_buffer_destroy(buf);
    tui_textinput_free(input);
}

/* ---------- wide cluster (display column) tests ---------- */

/* Insert a single codepoint (not a byte) — how a terminal delivers a
 * multi-byte character. */
static void send_rune(TuiTextInput *input, uint32_t cp)
{
    tui_textinput_update(input, tui_msg_char(cp, 0));
}

/* A wide cluster in the prompt is one codepoint but two cells; the prompt
 * variants below carry that coverage. */
static void test_wide_cluster_prompt_cursor_column(void)
{
    TuiTextInput *input = tui_textinput_create(NULL);
    run_update(input, tui_msg_focus());
    tui_textinput_set_prompt(input, "\xE2\x9A\xA1 "); /* 3 cells */

    send_string(input, "cmd");
    TuiCursor c = tui_textinput_cursor_pos(input);
    assert(c.visible == 1);
    assert(c.col == 3 + 3 + 1); /* prompt + text + 1-index */

    tui_textinput_free(input);
}

/* A wide cluster typed into the buffer is measured in cells too, and one that
 * would cross the wrap budget moves whole to the next visual row — the
 * cursor follows it there. */
static void test_wide_cluster_input_soft_wrap_cursor(void)
{
    TuiTextInputConfig cfg = { .multiline = 1 };
    TuiTextInput *input = tui_textinput_create(&cfg);
    run_update(input, tui_msg_focus());
    tui_textinput_set_prompt(input, "> ");
    set_width(input, 10); /* content width = 8 */
    tui_textinput_set_wrap(input, TUI_TEXTINPUT_WRAP);

    send_string(input, "abcdefg"); /* 7 cells: ⚡ would make 9 > 8 */
    send_rune(input, 0x26A1);
    assert(tui_textinput_visible_rows(input) == 2);

    DynamicBuffer *buf = dynamic_buffer_create(0);
    tui_textinput_view(input, buf);
    const char *data = dynamic_buffer_data(buf);
    assert(strstr(data, "> abcdefg") != NULL);
    assert(strstr(data, "  \xE2\x9A\xA1") != NULL); /* continuation + ⚡ */

    TuiCursor c = tui_textinput_cursor_pos(input);
    assert(c.row == 2);
    assert(c.col == 2 + 2 + 1); /* continuation prompt + ⚡ + 1-index */

    dynamic_buffer_destroy(buf);
    tui_textinput_free(input);
}

/* Without soft wrap the row is a scroll window; the window's edges are
 * display columns, so a row never overflows the width and the cursor's
 * column counts the wide cluster it sits behind. */
static void test_wide_cluster_input_scroll_window(void)
{
    TuiTextInput *input = tui_textinput_create(NULL);
    run_update(input, tui_msg_focus());
    set_width(input, 10);                       /* content width = 10 */
    send_string(input, "0123456789abcdefghij"); /* 20 cells */
    send_rune(input, 0x26A1);                   /* + 2 = 22 cells */

    DynamicBuffer *buf = dynamic_buffer_create(0);
    tui_textinput_view(input, buf);
    const char *data = dynamic_buffer_data(buf);

    /* The cursor sits at the window's right edge, so the window opens at
     * column 13 (22 - 10 + 1) and holds 9 cells — "defghij" plus the whole
     * emoji. A codepoint-counted window would open one cell earlier, at
     * "cdefghij" (the emoji's two cells counted as one). */
    assert(strstr(data, "\033[Kdefghij\xE2\x9A\xA1") != NULL);

    TuiCursor c = tui_textinput_cursor_pos(input);
    assert(c.col == 22 - 13 + 1);

    dynamic_buffer_destroy(buf);
    tui_textinput_free(input);
}

/* Moving between logical lines keeps the cursor's DISPLAY COLUMN (clamped
 * to a shorter line) and lands on a cluster boundary. An earlier version
 * kept the codepoint index instead, which put the cursor inside a cluster
 * whenever the target line carried a base and its combining mark. */
static void test_vertical_motion_keeps_display_column(void)
{
    TuiTextInputConfig cfg = { .multiline = 1 };
    TuiTextInput *input = tui_textinput_create(&cfg);
    run_update(input, tui_msg_focus());

    send_string(input, "ab");
    TuiUpdateResult r =
        tui_textinput_update(input, tui_msg_key(TUI_KEY_ENTER, 0, TUI_MOD_SHIFT));
    if (r.cmd)
        tui_cmd_free(r.cmd);
    send_rune(input, 0x26A1); /* 3 bytes, one character, two cells */
    send_string(input, "x");

    /* Line 1 is "⚡x" (three cells). Up to line 0 ("ab", two cells):
     * column 3 clamps to its end, byte 2. */
    send_key(input, TUI_KEY_UP);
    assert(tui_textinput_cursor(input) == 2);

    /* Down from column 2 lands at column 2 of line 1 — the START of "x"
     * (byte 6), not after it. A display column is not a codepoint
     * index. */
    send_key(input, TUI_KEY_DOWN);
    assert(tui_textinput_cursor(input) == 3 + 3);

    tui_textinput_free(input);
}

/* ... and a landing never falls between a base and its mark. */
static void test_vertical_motion_lands_on_cluster_boundary(void)
{
    TuiTextInputConfig cfg = { .multiline = 1 };
    TuiTextInput *input = tui_textinput_create(&cfg);
    run_update(input, tui_msg_focus());

    send_string(input, "a");
    TuiUpdateResult r =
        tui_textinput_update(input, tui_msg_key(TUI_KEY_ENTER, 0, TUI_MOD_SHIFT));
    if (r.cmd)
        tui_cmd_free(r.cmd);
    send_paste(input, "e\xCC\x81z"); /* line 1: e + acute, z */

    /* Cursor at the end of line 1 (byte 6). Up: display column 2 clamps
     * to line 0's end (byte 1). */
    send_key(input, TUI_KEY_UP);
    assert(tui_textinput_cursor(input) == 1);

    /* Down: column 1 of line 1 is after the e + acute cluster (byte 5),
     * never between the base and the mark (which would be byte 3). */
    send_key(input, TUI_KEY_DOWN);
    assert(tui_textinput_cursor(input) == 2 + 3);

    tui_textinput_free(input);
}

/* ---------- main ---------- */

/* ---------- grapheme-cluster editing ---------- */

/* Editing moves by grapheme cluster: the cursor's step, backspace, delete
 * and Ctrl+T all use tui_next_cluster / tui_prev_cluster, so a base is
 * never separated from its combining mark (or a ZWJ sequence from half of
 * itself). Input comes in as a paste because that is how a multi-codepoint
 * cluster arrives as one edit. */

static void test_grapheme_backspace_deletes_cluster(void)
{
    TuiTextInput *input = tui_textinput_create(NULL);
    send_paste(input, "e\xCC\x81x"); /* e + COMBINING ACUTE + x */
    assert(tui_textinput_len(input) == 4);

    /* Backspace takes the 'x', then the whole e+acute cluster. */
    send_key(input, TUI_KEY_BACKSPACE);
    assert(strcmp(tui_textinput_text(input), "e\xCC\x81") == 0);
    assert(tui_textinput_len(input) == 3);

    send_key(input, TUI_KEY_BACKSPACE);
    assert(strcmp(tui_textinput_text(input), "") == 0);
    assert(tui_textinput_len(input) == 0);
    assert(tui_textinput_cursor(input) == 0);
    tui_textinput_free(input);
}

static void test_grapheme_delete_at_cursor(void)
{
    TuiTextInput *input = tui_textinput_create(NULL);
    send_paste(input, "e\xCC\x81x");
    send_key(input, TUI_KEY_HOME);
    send_key(input, TUI_KEY_DELETE);
    /* The cluster, not just the 'e'. */
    assert(strcmp(tui_textinput_text(input), "x") == 0);
    tui_textinput_free(input);
}

static void test_grapheme_cursor_steps(void)
{
    TuiTextInput *input = tui_textinput_create(NULL);
    send_paste(input, "e\xCC\x81x");
    send_key(input, TUI_KEY_HOME);
    assert(tui_textinput_cursor(input) == 0);

    send_key(input, TUI_KEY_RIGHT);
    assert(tui_textinput_cursor(input) == 3); /* over e + acute */
    send_key(input, TUI_KEY_RIGHT);
    assert(tui_textinput_cursor(input) == 4);
    send_key(input, TUI_KEY_LEFT);
    assert(tui_textinput_cursor(input) == 3);
    send_key(input, TUI_KEY_LEFT);
    assert(tui_textinput_cursor(input) == 0);
    tui_textinput_free(input);
}

static void test_grapheme_transpose_keeps_clusters(void)
{
    TuiTextInput *input = tui_textinput_create(NULL);
    send_paste(input, "ae\xCC\x81"); /* a, then e + acute */
    send_ctrl(input, 't');           /* swap the two clusters before the cursor */
    assert(strcmp(tui_textinput_text(input), "e\xCC\x81"
                                             "a") == 0);
    tui_textinput_free(input);
}

static void test_grapheme_echo_masks_cluster_once(void)
{
    TuiTextInputConfig cfg = { .prompt = "> " };
    TuiTextInput *input = tui_textinput_create(&cfg);
    tui_textinput_set_placement(input, 1);
    set_width(input, 20);
    tui_textinput_set_echo_mode(input, 1);
    send_paste(input, "e\xCC\x81x");

    char *view = render_view(input);
    int stars = 0;
    for (const char *p = view; *p; p++) {
        if (*p == '*')
            stars++;
    }
    /* One star per cluster (two here), and no part of either cluster's
     * bytes leaks through the mask. */
    assert(stars == 2);
    assert(strstr(view, "e") == NULL);
    assert(strstr(view, "\xCC\x81") == NULL);
    free(view);
    tui_textinput_free(input);
}

/* ---------- revision, replace_range, spans ---------- */

/* The contract an app leans on: if the bytes changed, the revision
 * changed; movement alone never moves it. Run through every kind of edit
 * the component has, including the ones that bypass insert_text. */
static void test_revision_tracks_text_changes(void)
{
    TuiTextInputConfig cfg = { .multiline = 1 };
    TuiTextInput *in = tui_textinput_create(&cfg);
    tui_textinput_set_history_size(in, 10);
    tui_textinput_history_add(in, "from history");

    struct
    {
        const char *what;
        TuiMsg msg;
    } steps[] = {
        { "char", tui_msg_char('a', 0) },
        { "char", tui_msg_char('b', 0) },
        { "char", tui_msg_char('c', 0) },
        { "left", tui_msg_key(TUI_KEY_LEFT, 0, 0) },
        { "home", tui_msg_key(TUI_KEY_HOME, 0, 0) },
        { "end", tui_msg_key(TUI_KEY_END, 0, 0) },
        { "backspace", tui_msg_key(TUI_KEY_BACKSPACE, 0, 0) },
        { "ctrl-t", tui_msg_key(TUI_KEY_NONE, 't', TUI_MOD_CTRL) },
        { "ctrl-a", tui_msg_key(TUI_KEY_NONE, 'a', TUI_MOD_CTRL) },
        { "delete", tui_msg_key(TUI_KEY_DELETE, 0, 0) },
        { "ctrl-e", tui_msg_key(TUI_KEY_NONE, 'e', TUI_MOD_CTRL) },
        { "ctrl-w", tui_msg_key(TUI_KEY_NONE, 'w', TUI_MOD_CTRL) },
        { "ctrl-y", tui_msg_key(TUI_KEY_NONE, 'y', TUI_MOD_CTRL) },
        { "ctrl-k", tui_msg_key(TUI_KEY_NONE, 'k', TUI_MOD_CTRL) },
        { "ctrl-_", tui_msg_key(TUI_KEY_NONE, '_', TUI_MOD_CTRL) },
        { "up", tui_msg_key(TUI_KEY_UP, 0, 0) },
        { "down", tui_msg_key(TUI_KEY_DOWN, 0, 0) },
        { "up", tui_msg_key(TUI_KEY_UP, 0, 0) },
        { "char", tui_msg_char('x', 0) },
        { "ctrl-u", tui_msg_key(TUI_KEY_NONE, 'u', TUI_MOD_CTRL) },
    };
    for (size_t i = 0; i < sizeof(steps) / sizeof(steps[0]); i++) {
        char *before = strdup(tui_textinput_text(in));
        uint64_t rev = tui_textinput_revision(in);
        TuiUpdateResult r = tui_textinput_update(in, steps[i].msg);
        if (r.cmd)
            tui_cmd_free(r.cmd);
        int changed = strcmp(before, tui_textinput_text(in)) != 0;
        if (changed)
            assert(tui_textinput_revision(in) != rev);
        else if (strcmp(steps[i].what, "left") == 0 ||
                 strcmp(steps[i].what, "home") == 0 ||
                 strcmp(steps[i].what, "end") == 0)
            assert(tui_textinput_revision(in) == rev); /* movement is free */
        free(before);
    }

    /* The API edits, and paste. */
    uint64_t rev = tui_textinput_revision(in);
    tui_textinput_set_text(in, "one two");
    assert(tui_textinput_revision(in) != rev);
    rev = tui_textinput_revision(in);
    tui_textinput_replace_range(in, 0, 3, "1");
    assert(tui_textinput_revision(in) != rev);
    rev = tui_textinput_revision(in);
    send_paste(in, "!!");
    assert(tui_textinput_revision(in) != rev);
    rev = tui_textinput_revision(in);
    tui_textinput_clear(in);
    assert(tui_textinput_revision(in) != rev);
    rev = tui_textinput_revision(in);
    tui_textinput_set_cursor(in, 0);
    assert(tui_textinput_revision(in) == rev);
    tui_textinput_free(in);
}

static void test_replace_range_replaces_whole_range_and_undoes(void)
{
    TuiTextInput *in = tui_textinput_create(NULL);
    tui_textinput_set_text(in, "see @src/a.c now");
    /* Cursor mid-token: insert_completion would keep the tail of the
     * token; replace_range takes the whole [4, 12). */
    tui_textinput_set_cursor(in, 8);
    tui_textinput_replace_range(in, 4, 12, "@lib/b.h");
    assert(strcmp(tui_textinput_text(in), "see @lib/b.h now") == 0);
    assert(tui_textinput_cursor(in) == 12); /* just after the new text */

    /* One edit, one undo (C-x C-u). */
    tui_textinput_update(in, tui_msg_key(TUI_KEY_NONE, 'x', TUI_MOD_CTRL));
    tui_textinput_update(in, tui_msg_key(TUI_KEY_NONE, 'u', TUI_MOD_CTRL));
    assert(strcmp(tui_textinput_text(in), "see @src/a.c now") == 0);

    /* Out-of-range offsets clamp instead of corrupting. */
    tui_textinput_replace_range(in, 14, 999, "!");
    assert(strcmp(tui_textinput_text(in), "see @src/a.c n!") == 0);
    tui_textinput_replace_range(in, 999, 999, "?");
    assert(strcmp(tui_textinput_text(in), "see @src/a.c n!?") == 0);
    tui_textinput_free(in);
}

static void test_insert_completion_is_one_undoable_edit(void)
{
    TuiTextInput *in = tui_textinput_create(NULL);
    send_string(in, "/he");
    tui_textinput_insert_completion(in, 0, "/help");
    assert(strcmp(tui_textinput_text(in), "/help") == 0);
    tui_textinput_update(in, tui_msg_key(TUI_KEY_NONE, 'x', TUI_MOD_CTRL));
    tui_textinput_update(in, tui_msg_key(TUI_KEY_NONE, 'u', TUI_MOD_CTRL));
    assert(strcmp(tui_textinput_text(in), "/he") == 0);
    tui_textinput_free(in);
}

static TuiTextSpan underline_span(size_t a, size_t b)
{
    TuiTextSpan sp = { a, b, tui_style_underline(tui_style_new(), 1) };
    return sp;
}

static int count_substr(const char *hay, const char *needle)
{
    int n = 0;
    for (const char *p = hay; (p = strstr(p, needle)); p += strlen(needle))
        n++;
    return n;
}

static void test_spans_style_exactly_their_bytes(void)
{
    TuiTextInput *in = tui_textinput_create(NULL);
    set_width(in, 40);
    tui_textinput_set_placement(in, 1);
    tui_textinput_set_text(in, "see @a.c now");
    TuiTextSpan sp = underline_span(4, 8);
    assert(tui_textinput_set_spans(in, &sp, 1) == 0);
    char *out = render_view(in);
    assert(strstr(out, "see ") != NULL);
    assert(strstr(out, "\033[4m@a.c") != NULL); /* underline opens on '@' */
    assert(strstr(out, " now") != NULL);
    free(out);

    /* An edit stales the span: nothing is painted until re-declared. */
    send_char(in, '!');
    out = render_view(in);
    assert(strstr(out, "\033[4m") == NULL);
    free(out);

    /* Bad sets are refused whole and leave the state alone. */
    TuiTextSpan bad[2] = { underline_span(4, 8), underline_span(6, 9) };
    assert(tui_textinput_set_spans(in, bad, 2) == -1); /* overlap */
    TuiTextSpan oob = underline_span(0, 999);
    assert(tui_textinput_set_spans(in, &oob, 1) == -1);
    TuiTextSpan empty = underline_span(3, 3);
    assert(tui_textinput_set_spans(in, &empty, 1) == -1);
    assert(tui_textinput_set_spans(in, NULL, 0) == 0); /* clear */
    tui_textinput_free(in);
}

static void test_spans_survive_soft_wrap_split(void)
{
    /* The reason spans exist: the text renderer sees one chunk at a time,
     * so a token wrapped over two rows could not be recognised. Offsets
     * are absolute, so both halves are underlined. */
    TuiTextInput *in = tui_textinput_create(&(TuiTextInputConfig){ .multiline = 1 });
    tui_textinput_set_wrap(in, TUI_TEXTINPUT_WRAP);
    set_width(in, 12);
    tui_textinput_set_placement(in, 1);
    tui_textinput_set_text(in, "ab @src/very/long/path.c");
    TuiTextSpan sp = underline_span(3, 24);
    assert(tui_textinput_set_spans(in, &sp, 1) == 0);
    char *out = render_view(in);
    assert(count_substr(out, "\033[4m") >= 2);
    free(out);
    tui_textinput_free(in);
}

static void test_spans_compose_with_selection(void)
{
    TuiTextInput *in = tui_textinput_create(NULL);
    set_width(in, 40);
    tui_textinput_set_placement(in, 1);
    tui_textinput_set_text(in, "xx @a.c yy");
    tui_textinput_set_cursor(in, 0);
    send_ctrl(in, ' '); /* mark at 0 */
    tui_textinput_set_cursor(in, 6);
    TuiTextSpan sp = underline_span(3, 7);
    assert(tui_textinput_set_spans(in, &sp, 1) == 0);
    char *out = render_view(in);
    /* The selected part of the span is underlined AND reversed (one SGR
     * run each, the style's own reset cannot end the highlight early),
     * and the plain selected prefix is reversed. */
    assert(strstr(out, SGR_REVERSE "xx ") != NULL);
    assert(strstr(out, "\033[4;7m@a.") != NULL); /* span + selection */
    assert(strstr(out, "\033[4mc") != NULL);     /* span, past the selection */
    free(out);
    tui_textinput_free(in);
}

static void test_spans_respect_echo_mode(void)
{
    TuiTextInput *in = tui_textinput_create(NULL);
    set_width(in, 40);
    tui_textinput_set_placement(in, 1);
    tui_textinput_set_echo_mode(in, 1);
    tui_textinput_set_text(in, "secret");
    TuiTextSpan sp = underline_span(0, 6);
    assert(tui_textinput_set_spans(in, &sp, 1) == 0);
    char *out = render_view(in);
    assert(strstr(out, "secret") == NULL);
    assert(strstr(out, "******") != NULL);
    free(out);
    tui_textinput_free(in);
}

int main(void)
{
    printf("textinput tests:\n");

    RUN_TEST(test_revision_tracks_text_changes);
    RUN_TEST(test_replace_range_replaces_whole_range_and_undoes);
    RUN_TEST(test_insert_completion_is_one_undoable_edit);
    RUN_TEST(test_spans_style_exactly_their_bytes);
    RUN_TEST(test_spans_survive_soft_wrap_split);
    RUN_TEST(test_spans_compose_with_selection);
    RUN_TEST(test_spans_respect_echo_mode);
    RUN_TEST(test_create_and_free);
    RUN_TEST(test_create_with_config);
    RUN_TEST(test_char_insertion);
    RUN_TEST(test_backspace);
    RUN_TEST(test_backspace_at_start);
    RUN_TEST(test_delete_key);
    RUN_TEST(test_cursor_left_right);
    RUN_TEST(test_cursor_left_at_start);
    RUN_TEST(test_cursor_right_at_end);
    RUN_TEST(test_home_end);
    RUN_TEST(test_insert_in_middle);
    RUN_TEST(test_set_text);
    RUN_TEST(test_clear);
    RUN_TEST(test_focus);
    RUN_TEST(test_unfocused_ignores_input);
    RUN_TEST(test_release_event_ignored);
    RUN_TEST(test_paste_keeps_newlines);
    RUN_TEST(test_paste_normalizes_line_endings);
    RUN_TEST(test_paste_single_line_joins_lines_with_spaces);
    RUN_TEST(test_paste_inserts_at_cursor);
    RUN_TEST(test_paste_drops_control_bytes);
    RUN_TEST(test_paste_drops_truncated_utf8_tail);
    RUN_TEST(test_paste_is_one_undo_entry);
    RUN_TEST(test_paste_ignored_when_unfocused);
    RUN_TEST(test_paste_empty_payload_is_a_noop);
    RUN_TEST(test_paste_many_lines_is_linear);
    RUN_TEST(test_key_text_is_inserted);
    RUN_TEST(test_shifted_letter_without_text_recovers_capital);
    RUN_TEST(test_ctrl_binding_survives_associated_text);
    RUN_TEST(test_focused_blurred_styles_differ);
    RUN_TEST(test_prompt_style_applies_in_multiline_mode);
    RUN_TEST(test_history_navigation);
    RUN_TEST(test_history_accessors);
    RUN_TEST(test_tab_emits_command);
    RUN_TEST(test_tab_word_start);
    RUN_TEST(test_tab_with_shift_is_noop);
    RUN_TEST(test_insert_completion);

    /* word_at_cursor */
    RUN_TEST(test_word_at_cursor_simple);
    RUN_TEST(test_word_at_cursor_mid_word);
    RUN_TEST(test_word_at_cursor_after_space);
    RUN_TEST(test_word_at_cursor_empty_input);
    RUN_TEST(test_word_at_cursor_not_in_word);
    RUN_TEST(test_word_at_cursor_null_safe);
    RUN_TEST(test_word_at_cursor_after_paren);

    RUN_TEST(test_view_output);
    RUN_TEST(test_set_cursor);
    RUN_TEST(test_line_count);
    RUN_TEST(test_prompt);
    RUN_TEST(test_get_height_single_line);
    RUN_TEST(test_get_height_multiline);
    RUN_TEST(test_no_chrome_row_in_geometry);

    RUN_TEST(test_ctrl_space_toggles_mark);
    RUN_TEST(test_m_w_no_mark_copies_whole_input);
    RUN_TEST(test_m_w_with_mark_copies_region);
    RUN_TEST(test_ctrl_w_kills_region_when_mark_set);
    RUN_TEST(test_ctrl_k_reports_kill);
    RUN_TEST(test_ctrl_u_reports_kill);
    RUN_TEST(test_clipboard_cmd_opt_in_restores_kill);
    RUN_TEST(test_clipboard_hook_kind_and_text);
    RUN_TEST(test_shift_motion_selects);
    RUN_TEST(test_unshifted_motion_collapses_shift_selection);
    RUN_TEST(test_typing_replaces_shift_selection);
    RUN_TEST(test_ctrl_shift_minus_is_undo);
    RUN_TEST(test_backspace_replaces_shift_selection);
    RUN_TEST(test_ctrl_space_mark_is_not_collapsed_by_plain_motion);
    RUN_TEST(test_ctrl_k_takes_the_newline_at_eol);
    RUN_TEST(test_ctrl_k_at_end_of_buffer_is_noop);
    RUN_TEST(test_consecutive_backward_kills_prepend);
    RUN_TEST(test_meta_left_right_is_line_start_end);
    RUN_TEST(test_meta_up_down_is_buffer_start_end);
    RUN_TEST(test_ctrl_home_end_is_buffer_start_end);
    RUN_TEST(test_meta_backspace_kills_to_line_start);
    RUN_TEST(test_alt_backspace_kills_word_backward);
    RUN_TEST(test_alt_b_f_d_word_motion_and_kill);
    RUN_TEST(test_meta_a_selects_all_then_typing_replaces);
    RUN_TEST(test_meta_c_copies_selection_only);
    RUN_TEST(test_meta_x_cuts_selection);
    RUN_TEST(test_meta_x_without_selection_is_noop);
    RUN_TEST(test_ctrl_delete_kills_word_forward);
    RUN_TEST(test_shift_delete_cuts_the_selection);
    RUN_TEST(test_meta_v_and_shift_insert_request_paste);
    RUN_TEST(test_meta_q_inserts_nothing);
    RUN_TEST(test_ctrl_z_undo_leaves_stack_shallow);
    RUN_TEST(test_ctrl_shift_c_copies);
    RUN_TEST(test_ctrl_insert_copies);
    RUN_TEST(test_plain_ctrl_v_is_untouched);
    RUN_TEST(test_ctrl_a_moves_to_line_start_by_default);
    RUN_TEST(test_ctrl_a_select_all_when_enabled);
    RUN_TEST(test_meta_a_selects_all_without_the_knob);
    RUN_TEST(test_clipboard_hook_kinds);
    RUN_TEST(test_edit_clears_mark);
    RUN_TEST(test_escape_clears_mark);
    RUN_TEST(test_view_renders_selection_with_reverse);

    RUN_TEST(test_grapheme_backspace_deletes_cluster);
    RUN_TEST(test_grapheme_delete_at_cursor);
    RUN_TEST(test_grapheme_cursor_steps);
    RUN_TEST(test_grapheme_transpose_keeps_clusters);
    RUN_TEST(test_grapheme_echo_masks_cluster_once);

    RUN_TEST(test_overflow_single_line);
    RUN_TEST(test_overflow_multiline_cursor_line);
    RUN_TEST(test_overflow_resize_recomputes);
    RUN_TEST(test_overflow_cursor_left_scrolls_back);

    RUN_TEST(test_cursor_pos_focused_absolute);
    RUN_TEST(test_cursor_pos_blurred);
    RUN_TEST(test_cursor_pos_relative_abstains);
    RUN_TEST(test_cursor_pos_multiline);
    RUN_TEST(test_view_no_longer_emits_trailing_cup);

    RUN_TEST(test_textinput_text_renderer_called);
    RUN_TEST(test_textinput_no_renderer_plain_text);
    RUN_TEST(test_textinput_inline_cursor_visible);
    RUN_TEST(test_textinput_inline_cursor_column);
    RUN_TEST(test_msg_char_newline_is_noop);
    RUN_TEST(test_shift_enter_inserts_newline);
    RUN_TEST(test_multiline_relative_emits_clear_prefix);
    RUN_TEST(test_multiline_relative_clears_between_lines);
    RUN_TEST(test_ctrl_d_empty_is_noop);
    RUN_TEST(test_ctrl_d_nonempty_deletes_char);
    RUN_TEST(test_ctrl_d_empty_multiline_is_noop);
    RUN_TEST(test_eof_message_deletes_char_under_cursor);
    RUN_TEST(test_eof_message_at_end_of_line_is_noop);
    RUN_TEST(test_eof_message_on_empty_input_is_noop);
    RUN_TEST(test_eof_message_is_undoable);
    RUN_TEST(test_soft_wrap_height);
    RUN_TEST(test_soft_wrap_height_short);
    RUN_TEST(test_soft_wrap_height_exact);
    RUN_TEST(test_soft_wrap_height_multiline);
    RUN_TEST(test_soft_wrap_height_multiline_wrap);
    RUN_TEST(test_soft_wrap_cursor_row);
    RUN_TEST(test_soft_wrap_disabled_default);
    RUN_TEST(test_soft_wrap_absolute_splits_into_visual_rows);
    RUN_TEST(test_soft_wrap_absolute_rows_match_height);
    RUN_TEST(test_soft_wrap_absolute_single_line);
    RUN_TEST(test_no_soft_wrap_absolute_stays_single_row);
    RUN_TEST(test_soft_wrap_absolute_erases_surplus_rows);
    RUN_TEST(test_soft_wrap_relative_splits_into_rows);
    RUN_TEST(test_soft_wrap_relative_rows_match_height);
    RUN_TEST(test_soft_wrap_cursor_exact_wrap_boundary);

    RUN_TEST(test_wide_cluster_prompt_cursor_column);
    RUN_TEST(test_wide_cluster_input_soft_wrap_cursor);
    RUN_TEST(test_wide_cluster_input_scroll_window);
    RUN_TEST(test_vertical_motion_keeps_display_column);
    RUN_TEST(test_vertical_motion_lands_on_cluster_boundary);

    printf("\n%d/%d tests passed.\n", tests_passed, tests_run);
    return (tests_passed == tests_run) ? 0 : 1;
}
