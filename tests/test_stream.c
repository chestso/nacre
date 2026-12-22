/* test_stream.c - streaming transcript component tests.
 *
 * Message-driven, no pty: a real TuiRuntime with a tmpfile output
 * drives the transcript as its component; flushes run the commit
 * pass. render_block marks its rows ("R|") so scrollback bytes are
 * distinguishable from frame bytes in the capture; line-mode live
 * content is nacre-owned plain text and is asserted through
 * tui_transcript_view().
 */

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <nacre/dynamic_buffer.h>
#include <nacre/runtime.h>
#include <nacre/stream.h>
#include <nacre/unicode.h>

static int tests_run = 0;
static int tests_passed = 0;

#define RUN_TEST(fn)                 \
    do {                             \
        tests_run++;                 \
        fn();                        \
        tests_passed++;              \
        printf("  PASS: %s\n", #fn); \
    } while (0)

/* ------------------------------------------------------------------ */
/* Harness                                                             */
/* ------------------------------------------------------------------ */

#define OUT_CAP (1024 * 1024)

typedef struct
{
    TuiTranscript *t;
    TuiRuntime *rt;
    FILE *out;
    char *text;
    DynamicBuffer *view;
} H;

static void emit_text_rows(TuiRowSink *sink, const char *mark,
                           const char *text, size_t len)
{
    if (len > 0 && text[len - 1] == '\n')
        len--;
    size_t start = 0;
    for (size_t i = 0; i <= len; i++) {
        if (i == len || text[i] == '\n') {
            if (mark)
                tui_row_text(sink, mark, strlen(mark));
            if (i > start)
                tui_row_text(sink, text + start, i - start);
            tui_row_end(sink);
            start = i + 1;
        }
    }
}

/* Optional per-test row probe for render_block. */
static void (*g_row_probe)(TuiRowSink *) = NULL;

/* Optional per-test override for render_live (full-width row cases). */
static void (*g_live_probe)(const TuiBlock *, const char *, size_t, int, int,
                            TuiRowSink *, void *) = NULL;

/* IMAGE tier hooks (per-test globals, same pattern as g_row_probe).
 * Installed unconditionally; NULL hooks disable the image path
 * (measure returns 0 -> render_block). */
static int g_img_calls = 0;       /* measure_image invocations  */
static int g_img_rendered = 0;    /* render_image invocations   */
static int g_img_block_calls = 0; /* render_block IMAGE calls   */
static TuiImageTransport g_img_transport = TUI_IMAGE_KITTY;
static TuiTerminalProfile g_img_profile_seen;
/* The block text measure_image was handed (the app parses it), and its
 * length: the evidence for what CONTINUES put inside a live block. */
static char g_img_text[256];
static size_t g_img_text_len = 0;

static int test_measure_image(const TuiBlock *blk, const char *text,
                              size_t len, const TuiTerminalProfile *profile,
                              int *out_rows, void *ud)
{
    (void)blk;
    (void)ud;
    g_img_calls++;
    g_img_text_len = len < sizeof(g_img_text) - 1 ? len : sizeof(g_img_text) - 1;
    memcpy(g_img_text, text, g_img_text_len);
    g_img_text[g_img_text_len] = '\0';
    g_img_profile_seen = *profile;
    if (profile->kitty_graphics) {
        g_img_transport = TUI_IMAGE_KITTY;
        *out_rows = 3;
        return 1;
    }
    if (profile->iterm2_images) {
        g_img_transport = TUI_IMAGE_ITERM2;
        *out_rows = 3;
        return 1;
    }
    if (profile->sixel) {
        g_img_transport = TUI_IMAGE_SIXEL;
        *out_rows = 3;
        return 1;
    }
    return 0; /* degrade */
}

/* A fixed 12-byte PNG-signature-shaped payload: the base64 is
 * "iVBORw0KGgpBQkNE" (hand-computed, pinned here as the golden).
 * Tests may point g_img_payload at their own bytes (chunking). */
static const unsigned char IMG_PAYLOAD[] = "\x89PNG\r\n\x1a\nABCD";
#define IMG_PAYLOAD_LEN 12
#define IMG_B64         "iVBORw0KGgpBQkNE"
static const unsigned char *g_img_payload = IMG_PAYLOAD;
static size_t g_img_payload_len = IMG_PAYLOAD_LEN;

/* SIXEL payload: a 3x12 two-color INDEXED8 image and its palette
 * (0-100 per channel, the spec's range). Band 0 is 0,1,0 per row; band
 * 1 is all 0. The golden below pins the framing it produces. */
#define IMG_IDX_W 3
#define IMG_IDX_H 12
static const unsigned char IMG_IDX[IMG_IDX_W * IMG_IDX_H] = {
    0,
    1,
    0,
    0,
    1,
    0,
    0,
    1,
    0,
    0,
    1,
    0,
    0,
    1,
    0,
    0,
    1,
    0, /* band 0 */
    0,
    0,
    0,
    0,
    0,
    0,
    0,
    0,
    0,
    0,
    0,
    0,
    0,
    0,
    0,
    0,
    0,
    0, /* band 1 */
};
static const unsigned char IMG_PAL[6] = { 100, 0, 0, 0, 100, 0 };

static void test_render_image(const TuiBlock *blk, const char *text,
                              size_t len, int col_span, int rows,
                              TuiRowSink *sink, void *ud)
{
    (void)text;
    (void)len;
    (void)ud;
    g_img_rendered++;
    TuiImageSpec spec;
    if (g_img_transport == TUI_IMAGE_SIXEL) {
        tui_image_spec_init(&spec, TUI_IMAGE_SIXEL, TUI_IMAGE_INDEXED8, IMG_IDX,
                            sizeof(IMG_IDX), IMG_IDX_W, IMG_IDX_H, col_span,
                            rows, blk->image_id);
        spec.palette = IMG_PAL;
        spec.ncolors = 2;
    } else {
        tui_image_spec_init(&spec, g_img_transport, TUI_IMAGE_PNG, g_img_payload,
                            g_img_payload_len, 8, 4, col_span, rows,
                            blk->image_id);
    }
    tui_row_image(sink, &spec);
    tui_row_end(sink);
}

static int g_measure_enabled = 0;

static void test_render_block(const TuiBlock *blk, const char *text, size_t len,
                              int width, TuiRowSink *sink, void *ud)
{
    (void)width;
    (void)ud;
    if (blk && blk->kind == TUI_BLOCK_IMAGE)
        g_img_block_calls++;
    if (g_row_probe) {
        g_row_probe(sink);
        return;
    }
    emit_text_rows(sink, "R|", text, len);
}

static void test_render_live(const TuiBlock *blk, const char *text, size_t len,
                             int width, int rows_cap, TuiRowSink *sink,
                             void *ud)
{
    if (g_live_probe) {
        g_live_probe(blk, text, len, width, rows_cap, sink, ud);
        return;
    }
    (void)blk;
    (void)width;
    (void)rows_cap;
    (void)ud;
    emit_text_rows(sink, "L|", text, len);
}

static const char *h_read(H *h)
{
    fflush(h->out);
    long pos = ftell(h->out);
    rewind(h->out);
    size_t n = fread(h->text, 1, OUT_CAP - 1, h->out);
    h->text[n] = '\0';
    fseek(h->out, pos, SEEK_SET);
    return h->text;
}

/* The live region (what the next view() would emit). */
static const char *h_view(H *h)
{
    dynamic_buffer_clear(h->view);
    tui_transcript_view(h->t, h->view, 60, 10);
    return h->view->data;
}

/* The live region at an explicit width (exact-wrap cases). */
static const char *h_view_w(H *h, int width)
{
    dynamic_buffer_clear(h->view);
    tui_transcript_view(h->t, h->view, width, 10);
    return h->view->data;
}

static void h_free(H *h)
{
    if (h->rt)
        tui_runtime_free(h->rt); /* frees the transcript via component free */
    if (h->out)
        fclose(h->out);
    free(h->text);
    dynamic_buffer_destroy(h->view);
    free(h);
}

/* Wire the transcript to the runtime and hand it a geometry, the way
 * tui_runtime_run() does at startup: runtime_update_size() (which a
 * bare create() skips — it zeroes term_width, and only run()/SIGWINCH
 * fill it in) plus the initial TUI_MSG_WINDOW_SIZE. Both halves matter
 * because the commit seam's soft-wrap geometry for an open partial row
 * comes from runtime->term_width, while the live frame wraps at the
 * transcript's own width. */
static void h_attach(H *h, int width, int height)
{
    tui_runtime_set_transcript(h->rt, h->t);
    h->rt->term_width = width;
    h->rt->term_height = height;
    tui_runtime_send(h->rt, tui_msg_window_size(width, height));
}

static H *h_new(const TuiStreamSpec *streams,
                const TuiClassifier **classifiers, size_t n)
{
    H *h = calloc(1, sizeof(*h));
    if (!h)
        return NULL;
    h->text = malloc(OUT_CAP);
    h->out = tmpfile();
    h->view = dynamic_buffer_create(512);
    /* per-test globals reset here; g_measure_enabled is set by the
     * test BEFORE h_new to install the image-tier callbacks */
    g_img_calls = 0;
    g_img_rendered = 0;
    g_img_block_calls = 0;
    g_img_text[0] = '\0';
    g_img_text_len = 0;
    memset(&g_img_profile_seen, 0, sizeof(g_img_profile_seen));
    g_img_payload = IMG_PAYLOAD;
    g_img_payload_len = IMG_PAYLOAD_LEN;
    TuiTranscriptConfig cfg = {
        .render_block = test_render_block,
        .render_live = test_render_live,
        .measure_image = g_measure_enabled ? test_measure_image : NULL,
        .render_image = test_render_image,
        .streams = streams,
        .classifiers = classifiers,
        .n_streams = n,
    };
    h->t = tui_transcript_create(&cfg);
    if (!h->text || !h->out || !h->view || !h->t) {
        h_free(h);
        return NULL;
    }
    TuiRuntimeConfig rcfg = { .raw_mode = 0, .output = h->out };
    h->rt = tui_runtime_create((TuiComponent *)tui_transcript_component(h->t),
                               h->t, &rcfg);
    if (!h->rt) {
        h_free(h);
        return NULL;
    }
    h_attach(h, 60, 10);
    return h;
}

/* feed + flush (flush runs the commit pass) */
static void h_send(H *h, TuiMsg msg)
{
    tui_runtime_send(h->rt, msg);
    tui_msg_free(&msg);
}

static void h_flush(H *h)
{
    tui_runtime_flush(h->rt);
}

static int count_substr(const char *hay, const char *needle)
{
    int n = 0;
    const char *p = hay;
    while ((p = strstr(p, needle)) != NULL) {
        n++;
        p += strlen(needle);
    }
    return n;
}

/* Put the probe in the state "declared, answer not in yet": outstanding
 * with a deadline so far away it will not come due during a test.
 *
 * NOT deadline 0. Zero is the other meaning (a negative
 * probe_timeout_ms: the host owns the ending), and the commit gate
 * SETTLES such a probe rather than wait on it — see
 * tui_runtime_probe_ensure — precisely so a held IMAGE unit cannot
 * outlive a verdict nobody will produce. A test that used 0 to mean
 * "not yet due" would therefore observe an immediate commit instead of
 * the hold it is asserting. */
static void h_probe_outstanding(H *h)
{
    h->rt->probe_state = 2;
    h->rt->probe_deadline_ms = 1LL << 40;
}

/* ------------------------------------------------------------------ */
/* Default classifier: one-line lookahead, blank finalizes             */
/* ------------------------------------------------------------------ */

static void test_default_blank_line_flow(void)
{
    TuiStreamSpec streams[1] = { { "content" } };
    H *h = h_new(streams, NULL, 1);
    assert(h);

    /* line 1 completes: nothing committed (lookahead holds it) */
    h_send(h, tui_msg_stream_delta(0, "hello\n", 6));
    h_flush(h);
    assert(tui_transcript_commit_count(h->t) == 0);
    assert(strstr(h_read(h), "R|hello") == NULL);
    assert(strstr(h_view(h), "hello") != NULL); /* live, plain */

    /* line 2 completes: line 1 freezes and commits */
    h_send(h, tui_msg_stream_delta(0, "world\n", 6));
    h_flush(h);
    assert(tui_transcript_commit_count(h->t) == 1);
    assert(strstr(h_read(h), "R|hello\r\n") != NULL);
    assert(strstr(h_read(h), "R|world") == NULL); /* still lookahead */
    assert(strstr(h_view(h), "world") != NULL);

    /* blank line: line 2 freezes; nothing else committed */
    h_send(h, tui_msg_stream_delta(0, "\n", 1));
    h_flush(h);
    assert(tui_transcript_commit_count(h->t) == 2);
    const char *out = h_read(h);
    assert(strstr(out, "R|world\r\n") != NULL);
    /* committed exactly once (never re-emitted) */
    assert(count_substr(out, "R|hello\r\n") == 1);
    assert(count_substr(out, "R|world\r\n") == 1);

    h_free(h);
}

/* ------------------------------------------------------------------ */
/* Coalescing: N units frozen in one batch -> ONE transcript_write     */
/* ------------------------------------------------------------------ */

static void test_coalescing_one_write_per_batch(void)
{
    TuiStreamSpec streams[1] = { { "content" } };
    H *h = h_new(streams, NULL, 1);
    assert(h);

    /* l0..l3 in one delta: when l3 completes, l0..l2 are frozen and
     * staged; one flush -> one commit */
    h_send(h, tui_msg_stream_delta(0, "l0\nl1\nl2\nl3\n", 12));
    h_flush(h);
    assert(tui_transcript_commit_count(h->t) == 1);
    const char *out = h_read(h);
    assert(strstr(out, "R|l0\r\n") != NULL);
    assert(strstr(out, "R|l1\r\n") != NULL);
    assert(strstr(out, "R|l2\r\n") != NULL);

    /* a second batch is a second (single) commit */
    h_send(h, tui_msg_stream_delta(0, "m0\nm1\n", 6));
    h_flush(h);
    assert(tui_transcript_commit_count(h->t) == 2);
    out = h_read(h);
    assert(strstr(out, "R|l3\r\n") != NULL);
    assert(strstr(out, "R|m0\r\n") != NULL);

    h_free(h);
}

/* The SAME batch, at the delivery boundary: committing it is a paint —
 * commit pass → transcript_write → nested live repaint — and it must
 * reach the terminal in exactly ONE write. The commit count above says
 * how many geometry baselines it used; this says how many times those
 * bytes crossed the terminal's write boundary, which is what ConPTY
 * presents. */
static void test_commit_batch_is_one_delivery(void)
{
    TuiStreamSpec streams[1] = { { "content" } };
    H *h = h_new(streams, NULL, 1);
    assert(h);

    h_send(h, tui_msg_stream_delta(0, "l0\nl1\nl2\nl3\n", 12));
    unsigned long before = h->rt->out_write_count;
    h_flush(h);
    assert(tui_transcript_commit_count(h->t) == 1);
    assert(h->rt->out_write_count - before == 1);
    assert(h->rt->paint_depth == 0);

    /* A flush with nothing staged is still one paint (a repaint of the
     * live region alone). */
    before = h->rt->out_write_count;
    h_flush(h);
    assert(h->rt->out_write_count - before == 1);

    h_free(h);
}

typedef struct
{
    int reset_calls;
} FakeState;

static TuiLineClass fake_classify(void *state, const char *line, size_t len,
                                  const char *prev, size_t prev_len,
                                  TuiBlockKind *out_kind)
{
    (void)state;
    (void)prev;
    (void)prev_len;
    *out_kind = TUI_BLOCK_LIST;
    if (len == 0)
        return TUI_LINE_BLANK;
    if (line[0] == '*')
        return TUI_LINE_BLOCK_START;
    return TUI_LINE_CONTINUES;
}

static void fake_reset(void *state)
{
    ((FakeState *)state)->reset_calls++;
}

static void test_fake_classifier_drives_component(void)
{
    TuiStreamSpec streams[1] = { { "log" } };
    FakeState st = { 0 };
    const TuiClassifier fake = {
        .state = &st,
        .classify = fake_classify,
        .reset = fake_reset,
    };
    const TuiClassifier *classifiers[1] = { &fake };
    H *h = h_new(streams, classifiers, 1);
    assert(h);

    h_send(h, tui_msg_stream_delta(0, "* one\n* two\n", 12));
    h_flush(h);
    const char *out = h_read(h);
    assert(strstr(out, "R|* one\r\n") != NULL); /* kind LIST, bytes as-is */
    assert(strstr(out, "R|* two") == NULL);     /* still pending */

    h_send(h, tui_msg_stream_end(0));
    h_flush(h);
    out = h_read(h);
    assert(strstr(out, "R|* two\r\n") != NULL);
    assert(st.reset_calls == 1); /* reset at stream end */

    h_free(h);
}

/* ------------------------------------------------------------------ */
/* Granularity: byte (system stream) + partial-row extension           */
/* ------------------------------------------------------------------ */

static void test_byte_batch_extends_partial_row(void)
{
    TuiStreamSpec streams[1] = { { "content" } };
    H *h = h_new(streams, NULL, 1);
    assert(h);

    h_send(h, tui_msg_stream_text(-1, "abc", 3, TUI_STREAM_LINES)); /* no newline */
    h_flush(h);
    assert(h->rt->term.inline_partial_open == 1);
    assert(h->rt->term.inline_partial_cols == 3);
    assert(tui_transcript_commit_count(h->t) == 1);
    const char *out = h_read(h);
    assert(strstr(out, "abc\r\n") != NULL); /* cursor moved below the row */

    /* continuation: the seam extends the open row (up 1 + right to
     * col 3) instead of starting a fresh line */
    h_send(h, tui_msg_stream_text(-1, "def\n", 4, TUI_STREAM_LINES));
    h_flush(h);
    assert(h->rt->term.inline_partial_open == 0);
    out = h_read(h);
    assert(strstr(out, "abc\r\ndef") == NULL); /* no fresh-line lie */
    /* the extension sequence, then the continuation bytes */
    assert(strstr(out, "\x1b[1A\r\x1b[3Cdef\r\n") != NULL);

    h_free(h);
}

/* Unlabeled fence: byte-granular container, verbatim, suppresses the
 * classifier's normal verdicts while open */

static TuiLineClass fence_classify(void *state, const char *line, size_t len,
                                   const char *prev, size_t prev_len,
                                   TuiBlockKind *out_kind)
{
    int *open = state;
    (void)prev;
    (void)prev_len;
    *out_kind = TUI_BLOCK_FENCE_PLAIN;
    if (!*open) {
        if (len >= 3 && strncmp(line, "```", 3) == 0) {
            *open = 1;
            return TUI_LINE_CONTAINER_OPEN;
        }
        *out_kind = TUI_BLOCK_PARAGRAPH;
        return TUI_LINE_BLOCK_START;
    }
    if (len >= 3 && strncmp(line, "```", 3) == 0) {
        *open = 0;
        return TUI_LINE_CONTAINER_CLOSE;
    }
    return TUI_LINE_CONTINUES;
}

static void test_unlabeled_fence_streams_verbatim(void)
{
    TuiStreamSpec streams[1] = { { "content" } };
    int open = 0;
    const TuiClassifier fence = {
        .state = &open,
        .classify = fence_classify,
        .reset = NULL,
    };
    const TuiClassifier *classifiers[1] = { &fence };
    H *h = h_new(streams, classifiers, 1);
    assert(h);

    static const char body[] = "```\ncode1\ncode2\n";
    h_send(h, tui_msg_stream_delta(0, body, strlen(body)));
    h_flush(h);
    const char *out = h_read(h);
    /* bytes stream verbatim as soon as the container opens */
    assert(strstr(out, "```\r\ncode1\r\ncode2\r\n") != NULL);
    assert(strstr(out, "R|") == NULL); /* never app-rendered */
    /* ...and they have NO live representation: byte mode commits on
     * receipt, so painting them live would double-display the bytes */
    assert(strcmp(h_view(h), "") == 0);

    h_send(h, tui_msg_stream_delta(0, "```", 3)); /* close marker, no \n */
    h_send(h, tui_msg_stream_end(0));
    h_flush(h);
    out = h_read(h);
    const char *c2 = strstr(out, "code2\r\n");
    assert(c2 != NULL);
    assert(strstr(c2, "```\r\n") != NULL); /* close marker after code2 */
    assert(open == 0);

    h_free(h);
}

/* ------------------------------------------------------------------ */
/* Granularity: line (labeled fence)                                   */
/* ------------------------------------------------------------------ */

static TuiLineClass labeled_fence_classify(void *state, const char *line,
                                           size_t len, const char *prev,
                                           size_t prev_len,
                                           TuiBlockKind *out_kind)
{
    int *open = state;
    (void)prev;
    (void)prev_len;
    *out_kind = TUI_BLOCK_FENCE;
    if (!*open) {
        if (len >= 3 && strncmp(line, "```", 3) == 0) {
            *open = 1;
            return TUI_LINE_CONTAINER_OPEN;
        }
        *out_kind = TUI_BLOCK_PARAGRAPH;
        return TUI_LINE_BLOCK_START;
    }
    if (len >= 3 && strncmp(line, "```", 3) == 0) {
        *open = 0;
        return TUI_LINE_CONTAINER_CLOSE;
    }
    return TUI_LINE_CONTINUES;
}

static void test_labeled_fence_line_granular(void)
{
    TuiStreamSpec streams[1] = { { "content" } };
    int open = 0;
    const TuiClassifier fence = {
        .state = &open,
        .classify = labeled_fence_classify,
        .reset = NULL,
    };
    const TuiClassifier *classifiers[1] = { &fence };
    H *h = h_new(streams, classifiers, 1);
    assert(h);

    static const char open_fence[] = "```rust\nlet x = 1;\n";
    h_send(h, tui_msg_stream_delta(0, open_fence, strlen(open_fence)));
    h_flush(h);
    const char *out = h_read(h);
    /* after the first body line completes, the open line is frozen */
    assert(strstr(out, "R|```rust\r\n") != NULL);
    assert(strstr(out, "R|let x = 1;") == NULL); /* one-line lookahead */
    assert(strstr(h_view(h), "let x = 1;") != NULL);

    static const char body2[] = "let y = 2;\n```\n";
    h_send(h, tui_msg_stream_delta(0, body2, strlen(body2)));
    h_flush(h);
    out = h_read(h);
    assert(strstr(out, "R|let x = 1;\r\n") != NULL);
    assert(strstr(out, "R|let y = 2;\r\n") != NULL);
    assert(strstr(out, "R|```\r\n") != NULL);
    /* committed in order */
    const char *a = strstr(out, "R|```rust\r\n");
    const char *b = strstr(out, "R|let x = 1;\r\n");
    const char *c = strstr(out, "R|let y = 2;\r\n");
    const char *d = strstr(out, "R|```\r\n");
    assert(a && b && c && d && a < b && b < c && c < d);

    h_free(h);
}

/* RECLASSIFY_PREV against a live block: truncate the block so it ends
 * before prev, finalize it as-is, open a new live block (of the named
 * kind) whose first line is prev. This classifier opens a table, then
 * reclassifies its second line (a genuine in-block split). */

typedef struct
{
    int in_table;
    int saw_reclass;
} SplitState;

/* capture each render_block call's text for assertions */
static char g_calls[8][256];
static int g_call_stream[8];
static int g_call_kind[8];
static int g_ncalls;

static void call_recorder(const TuiBlock *blk, const char *text, size_t len,
                          int width, TuiRowSink *sink, void *ud)
{
    (void)width;
    (void)ud;
    if (g_ncalls < 8) {
        size_t n = len < 255 ? len : 255;
        memcpy(g_calls[g_ncalls], text, n);
        g_calls[g_ncalls][n] = '\0';
        g_call_stream[g_ncalls] = blk->stream;
        g_call_kind[g_ncalls] = (int)blk->kind;
        g_ncalls++;
    }
    emit_text_rows(sink, "R|", text, len);
}

static TuiLineClass block_split_classify(void *state, const char *line,
                                         size_t len, const char *prev,
                                         size_t prev_len,
                                         TuiBlockKind *out_kind)
{
    SplitState *st = state;
    (void)prev;
    (void)prev_len;
    if (len == 0) {
        st->in_table = 0;
        st->saw_reclass = 0;
        return TUI_LINE_BLANK;
    }
    if (len == 1 && line[0] == 'H' && !st->in_table) {
        st->in_table = 1;
        *out_kind = TUI_BLOCK_TABLE;
        return TUI_LINE_BLOCK_START;
    }
    if (len == 1 && line[0] == 'X' && st->in_table && !st->saw_reclass) {
        st->saw_reclass = 1;
        *out_kind = TUI_BLOCK_TABLE;
        return TUI_LINE_RECLASSIFY_PREV;
    }
    if (st->in_table)
        return TUI_LINE_CONTINUES;
    *out_kind = TUI_BLOCK_PARAGRAPH;
    return TUI_LINE_BLOCK_START;
}

static void test_reclassify_splits_live_block(void)
{
    TuiStreamSpec streams[1] = { { "content" } };
    SplitState st = { 0, 0 };
    const TuiClassifier cls = {
        .state = &st,
        .classify = block_split_classify,
        .reset = NULL,
    };
    const TuiClassifier *classifiers[1] = { &cls };

    H *h = calloc(1, sizeof(*h));
    h->text = malloc(OUT_CAP);
    h->out = tmpfile();
    h->view = dynamic_buffer_create(512);
    TuiTranscriptConfig cfg = {
        .render_block = call_recorder,
        .render_live = test_render_live,
        .streams = streams,
        .classifiers = classifiers,
        .n_streams = 1,
    };
    h->t = tui_transcript_create(&cfg);
    assert(h->t);
    TuiRuntimeConfig rcfg = { .raw_mode = 0, .output = h->out };
    h->rt = tui_runtime_create((TuiComponent *)tui_transcript_component(h->t),
                               h->t, &rcfg);
    tui_runtime_set_transcript(h->rt, h->t);
    tui_runtime_send(h->rt, tui_msg_window_size(60, 10));
    g_ncalls = 0;

    /* H opens a table; H2 extends it; X reclassifies H2 — which is
     * INSIDE the live block — so the block splits: [H] finalizes
     * as-is, [H2..] becomes the new block. */
    h_send(h, tui_msg_stream_delta(0, "H\nH2\nX\n", strlen("H\nH2\nX\n")));
    h_flush(h);
    assert(g_ncalls == 1); /* only the [H] split-half */
    assert(strcmp(g_calls[0], "H\n") == 0);

    /* extend the new block, then blank-finalize it */
    h_send(h, tui_msg_stream_delta(0, "end\n\n", strlen("end\n\n")));
    h_flush(h);
    assert(g_ncalls == 2);
    assert(strcmp(g_calls[1], "H2\nX\nend\n") == 0);

    /* committed in order, once each (the [H] half never re-rendered) */
    const char *out = h_read(h);
    assert(strstr(out, "R|H\r\n") != NULL);
    assert(strstr(out, "R|H2\r\n") != NULL);
    assert(strstr(out, "R|X\r\n") != NULL);
    assert(strstr(out, "R|end\r\n") != NULL);
    assert(count_substr(out, "R|H\r\n") == 1);
    assert(count_substr(out, "R|H2\r\n") == 1);

    h_free(h);
}

/* ------------------------------------------------------------------ */
/* Granularity: block (table) + windowing                              */
/* ------------------------------------------------------------------ */

static TuiLineClass table_classify(void *state, const char *line, size_t len,
                                   const char *prev, size_t prev_len,
                                   TuiBlockKind *out_kind)
{
    int *in_table = state;
    (void)prev_len;
    if (len == 0) {
        *in_table = 0;
        return TUI_LINE_BLANK;
    }
    /* a delimiter row: only - | : and spaces, with a prev containing
     * a '|' */
    int delim = len > 0;
    for (size_t i = 0; i < len; i++) {
        char c = line[i];
        if (c != '-' && c != '|' && c != ':' && c != ' ') {
            delim = 0;
            break;
        }
    }
    if (delim && !*in_table && prev && memchr(prev, '|', prev_len)) {
        *in_table = 1;
        *out_kind = TUI_BLOCK_TABLE;
        return TUI_LINE_RECLASSIFY_PREV;
    }
    if (*in_table)
        return TUI_LINE_CONTINUES;
    *out_kind = TUI_BLOCK_PARAGRAPH;
    return TUI_LINE_BLOCK_START;
}

static void test_table_block_holds_to_finalize(void)
{
    TuiStreamSpec streams[1] = { { "content" } };
    int in_table = 0;
    const TuiClassifier cls = {
        .state = &in_table,
        .classify = table_classify,
        .reset = NULL,
    };
    const TuiClassifier *classifiers[1] = { &cls };
    H *h = h_new(streams, classifiers, 1);
    assert(h);

    /* header, then delimiter: reclassify fires INSIDE the lookahead —
     * the header never commits as a paragraph */
    h_send(h, tui_msg_stream_delta(0, "| a | b |\n", 10));
    h_flush(h);
    assert(strstr(h_read(h), "R|| a | b |") == NULL);
    assert(tui_transcript_commit_count(h->t) == 0);

    h_send(h, tui_msg_stream_delta(0, "| --- |\n", 8));
    h_flush(h);
    assert(strstr(h_read(h), "R|") == NULL);          /* table live: not committed */
    assert(strstr(h_view(h), "L|| a | b |") != NULL); /* live block */

    /* rows grow; still nothing committed (block granularity) */
    static const char rows[] = "| 1 | 2 |\n| 3 | 4 |\n";
    h_send(h, tui_msg_stream_delta(0, rows, strlen(rows)));
    h_flush(h);
    assert(strstr(h_read(h), "R|") == NULL);
    assert(tui_transcript_commit_count(h->t) == 0);

    /* blank finalizes: the WHOLE table commits as one unit */
    h_send(h, tui_msg_stream_delta(0, "\n", 1));
    h_flush(h);
    const char *out = h_read(h);
    assert(strstr(out, "R|| a | b |\r\n") != NULL);
    assert(strstr(out, "R|| --- |\r\n") != NULL);
    assert(strstr(out, "R|| 1 | 2 |\r\n") != NULL);
    assert(strstr(out, "R|| 3 | 4 |\r\n") != NULL);
    assert(tui_transcript_commit_count(h->t) == 1);
    assert(count_substr(out, "R|| a | b |\r\n") == 1); /* exactly once */

    h_free(h);
}

static void test_tall_table_windows_to_tail(void)
{
    TuiStreamSpec streams[1] = { { "content" } };
    int in_table = 0;
    const TuiClassifier cls = {
        .state = &in_table,
        .classify = table_classify,
        .reset = NULL,
    };
    const TuiClassifier *classifiers[1] = { &cls };
    H *h = h_new(streams, classifiers, 1);
    assert(h);

    h_send(h, tui_msg_stream_delta(0, "| h |\n| - |\n", 12));
    for (int i = 0; i < 30; i++) {
        char buf[32];
        int n = snprintf(buf, sizeof(buf), "| r%02d |\n", i);
        h_send(h, tui_msg_stream_delta(0, buf, (size_t)n));
    }
    h_flush(h);

    /* the frame view clips to the tail of the live block */
    assert(strstr(h_view(h), "L|| r28 |") != NULL); /* recent row present */
    assert(strstr(h_view(h), "L|| h |") == NULL);   /* head windowed away */
    assert(strstr(h_view(h), "| r00 |") == NULL);

    /* view returns the rows from the plan whose bytes it just emitted;
     * the count-only entry point agrees without a second definition. */
    dynamic_buffer_clear(h->view);
    int rows = tui_transcript_view(h->t, h->view, 60, 4);
    assert(rows == 4);
    assert(strstr(h->view->data, "L|| r28 |") != NULL);
    assert(strstr(h->view->data, "L|| h |") == NULL);
    assert(tui_transcript_live_rows(h->t, 60, 4) == rows);

    /* finalize: ALL rows commit, in order, exactly once */
    h_send(h, tui_msg_stream_delta(0, "\n", 1));
    h_flush(h);
    const char *out = h_read(h);
    assert(strstr(out, "R|| h |\r\n") != NULL);
    assert(strstr(out, "R|| r00 |\r\n") != NULL);
    assert(strstr(out, "R|| r29 |\r\n") != NULL);

    h_free(h);
}

/* A full-width app-rendered live row records exactly ONE row. Wrap is
 * deferred: tui_row_text must not close a row that fills exactly to the
 * width, or tui_row_end closes it a second time and the live region
 * grows a phantom empty row after every full-width line (the streaming
 * wide-table artifact). An intentional empty row still records. */
static int g_fw_cols, g_fw_empty, g_fw_dim;
static void fullwidth_live_probe(const TuiBlock *blk, const char *text,
                                 size_t len, int width, int rows_cap,
                                 TuiRowSink *sink, void *ud)
{
    (void)blk;
    (void)text;
    (void)len;
    (void)rows_cap;
    (void)ud;
    (void)width;
    static const TuiAttr dim = { .dim = 1 };
    if (g_fw_dim)
        tui_row_attr(sink, dim);
    for (int i = 0; i < g_fw_cols; i++)
        tui_row_text(sink, "x", 1);
    if (g_fw_dim)
        tui_row_attr_reset(sink);
    tui_row_end(sink);
    for (int i = 0; i < g_fw_empty; i++)
        tui_row_end(sink); /* intentional empty rows */
}

static void test_full_width_live_row_has_no_phantom(void)
{
    TuiStreamSpec streams[1] = { { "content", NULL } };
    int in_table = 0;
    const TuiClassifier cls = {
        .state = &in_table,
        .classify = table_classify,
        .reset = NULL,
    };
    const TuiClassifier *classifiers[1] = { &cls };
    H *h = h_new(streams, classifiers, 1);
    assert(h);
    g_live_probe = fullwidth_live_probe;

    /* open a live TABLE block so render_live runs */
    h_send(h, tui_msg_stream_delta(0, "| h |\n| - |\n", 12));
    h_flush(h);

    /* one row of exactly `width` (60) columns: one row, no phantom */
    g_fw_cols = 60;
    g_fw_empty = 0;
    g_fw_dim = 0;
    assert(tui_transcript_live_rows(h->t, 60, 10) == 1);

    /* an intentional empty row after it still records (2, not 3) */
    g_fw_empty = 1;
    assert(tui_transcript_live_rows(h->t, 60, 10) == 2);

    /* a dim base (reasoning-style): still one row, reset inside it */
    g_fw_empty = 0;
    g_fw_dim = 1;
    assert(tui_transcript_live_rows(h->t, 60, 10) == 1);
    const char *view = h_view(h);
    assert(strstr(view, "\x1b[0;2m") != NULL);

    /* one column past the width genuinely wraps to two rows */
    g_fw_dim = 0;
    g_fw_cols = 61;
    assert(tui_transcript_live_rows(h->t, 60, 10) == 2);

    g_live_probe = NULL;
    h_free(h);
}

/* ------------------------------------------------------------------ */
/* Multi-stream: order is global freeze order                          */
/* ------------------------------------------------------------------ */

static void test_multi_stream_global_order(void)
{
    TuiStreamSpec streams[2] = { { "content" }, { "reasoning" } };
    H *h = h_new(streams, NULL, 2);
    assert(h);

    /* reasoning phase then content phase (the wire truth), plus the
     * defensive interleave: all units freeze in one batch; commit
     * order is freeze order */
    h_send(h, tui_msg_stream_delta(1, "think1\nthink2\n", 14));
    h_send(h, tui_msg_stream_delta(0, "answer\n", 7));
    h_send(h, tui_msg_stream_end(1));
    h_send(h, tui_msg_stream_end(0));
    h_flush(h);

    const char *out = h_read(h);
    const char *a = strstr(out, "R|think1\r\n");
    const char *b = strstr(out, "R|think2\r\n");
    const char *c = strstr(out, "R|answer\r\n");
    assert(a && b && c);
    assert(a < b && b < c);

    h_free(h);
}

/* ------------------------------------------------------------------ */
/* Block stream id: render_block/render_live see which stream          */
/* ------------------------------------------------------------------ */

/* A harness whose render_block is caller-supplied (the recorder, or a
 * line-granular probe). */
static H *h_new_render(const TuiStreamSpec *streams,
                       const TuiClassifier **classifiers, size_t n,
                       void (*render_block)(const TuiBlock *, const char *,
                                            size_t, int, TuiRowSink *, void *))
{
    H *h = calloc(1, sizeof(*h));
    if (!h)
        return NULL;
    h->text = malloc(OUT_CAP);
    h->out = tmpfile();
    h->view = dynamic_buffer_create(512);
    TuiTranscriptConfig cfg = {
        .render_block = render_block,
        .render_live = test_render_live,
        .streams = streams,
        .classifiers = classifiers,
        .n_streams = n,
    };
    h->t = tui_transcript_create(&cfg);
    if (!h->text || !h->out || !h->view || !h->t) {
        h_free(h);
        return NULL;
    }
    TuiRuntimeConfig rcfg = { .raw_mode = 0, .output = h->out };
    h->rt = tui_runtime_create((TuiComponent *)tui_transcript_component(h->t),
                               h->t, &rcfg);
    if (!h->rt) {
        h_free(h);
        return NULL;
    }
    h_attach(h, 60, 10);
    return h;
}

static void test_block_stream_id(void)
{
    TuiStreamSpec streams[2] = { { "content" }, { "reasoning" } };
    int in_table = 0;
    const TuiClassifier cls = {
        .state = &in_table,
        .classify = table_classify,
        .reset = NULL,
    };
    const TuiClassifier *classifiers[2] = { &cls, &cls };
    H *h = h_new_render(streams, classifiers, 2, call_recorder);
    assert(h);

    /* stream 1 commits first (both freeze in one batch) */
    g_ncalls = 0;
    h_send(h, tui_msg_stream_delta(1, "think\n", 6));
    h_send(h, tui_msg_stream_delta(0, "answer\n", 7));
    h_send(h, tui_msg_stream_end(1));
    h_send(h, tui_msg_stream_end(0));
    h_flush(h);
    assert(g_ncalls == 2);
    assert(strcmp(g_calls[0], "think") == 0); /* unit text: no newline */
    assert(g_call_stream[0] == 1);
    assert(strcmp(g_calls[1], "answer") == 0);
    assert(g_call_stream[1] == 0);

    /* a live TABLE block also carries its stream id (render_live) */
    h_send(h, tui_msg_stream_delta(1, "| h |\n| - |\n", 12));
    h_flush(h);
    assert(strstr(h_view(h), "L|| h |") != NULL);

    /* the system stream never reaches render_block: byte-emitted */
    g_ncalls = 0;
    h_send(h, tui_msg_stream_text(-1, "panel\n", 6, TUI_STREAM_LINES));
    h_flush(h);
    assert(g_ncalls == 0);
    assert(strstr(h_read(h), "panel\r\n") != NULL);

    h_free(h);
}

/* ------------------------------------------------------------------ */
/* live_attr: nacre-painted provisional rows                            */
/* ------------------------------------------------------------------ */

/* Line-granular probe: the same block text marked "R|" in the commit
 * path, so the frame and scrollback are distinguishable. */
static void live_attr_probe(const TuiBlock *blk, const char *text, size_t len,
                            int width, TuiRowSink *sink, void *ud)
{
    (void)blk;
    (void)width;
    (void)ud;
    emit_text_rows(sink, "R|", text, len);
}

static H *h_new_attr(const TuiStreamSpec *streams,
                     const TuiClassifier **classifiers, size_t n,
                     void (*render_block)(const TuiBlock *, const char *,
                                          size_t, int, TuiRowSink *, void *))
{
    return h_new_render(streams, classifiers, n, render_block);
}

static void test_live_attr_styles_provisional_rows(void)
{
    static const TuiAttr dim = { .dim = 1 };
    TuiStreamSpec streams[2] = {
        { "content", NULL },
        { "reasoning", &dim },
    };
    H *h = h_new_attr(streams, NULL, 2, live_attr_probe);
    assert(h);

    /* reasoning: one delta, no newline -> nacre-painted live row */
    h_send(h, tui_msg_stream_delta(1, "weighing options", 16));
    h_flush(h);
    const char *view = h_view(h);
    /* leading-attr inclusion: dim BEFORE the text in the frame bytes */
    const char *dimpos = strstr(view, "\x1b[0;2m");
    assert(dimpos != NULL);
    assert(dimpos < strstr(view, "weighing options"));
    /* the reset follows the run */
    assert(strstr(view, "weighing options\x1b[0m") != NULL);

    /* content stream stays plain (no live_attr) */
    h_send(h, tui_msg_stream_delta(0, "plain tail", 10));
    h_flush(h);
    view = h_view(h);
    const char *plain = strstr(view, "plain tail");
    assert(plain != NULL);
    /* the dim reset of the preceding reasoning row precedes it; the
     * plain row itself carries no attr */
    const char *after = plain + strlen("plain tail");
    assert(strncmp(after, "\x1b[0", 3) != 0);

    h_free(h);
}

static void test_live_attr_does_not_add_rows(void)
{
    static const TuiAttr dim = { .dim = 1 };
    TuiStreamSpec streams[1] = { { "reasoning", &dim } };
    H *h = h_new_attr(streams, NULL, 1, live_attr_probe);
    assert(h);

    int plain_rows = tui_transcript_live_rows(h->t, 60, 10);
    h_send(h, tui_msg_stream_delta(0, "short", 5));
    h_flush(h);
    /* the attr is zero-width: exactly the plain text's row count */
    assert(plain_rows == 0);
    assert(tui_transcript_live_rows(h->t, 60, 10) == 1);

    h_free(h);
}

static void test_live_attr_resets_at_exact_width_wrap(void)
{
    static const TuiAttr dim = { .dim = 1 };
    TuiStreamSpec streams[1] = { { "reasoning", &dim } };
    H *h = h_new_attr(streams, NULL, 1, live_attr_probe);
    assert(h);

    /* exactly `width` display columns: tui_row_text breaks the row
     * internally, so the trailing reset lands after the row closed
     * (D9's closed-row rule: extend the previous row, add no row) */
    h_send(h, tui_msg_stream_delta(0, "abcdefghij", 10));
    h_flush(h);
    assert(tui_transcript_live_rows(h->t, 10, 10) == 1);
    const char *view = h_view_w(h, 10);
    assert(strstr(view, "\x1b[0;2mabcdefghij\x1b[0m") != NULL);
    /* the reset sits inside the emitted row (after the last glyph) */

    /* one display column more: the row wraps to 2, reset still after
     * the run, live_rows == 2 (no phantom) */
    h_send(h, tui_msg_stream_delta(0, "k", 1));
    h_flush(h);
    assert(tui_transcript_live_rows(h->t, 10, 10) == 2);
    view = h_view_w(h, 10);
    /* the second row's EL prefix sits between the rows */
    assert(strstr(view, "abcdefghij\r\n\x1b[Kk\x1b[0m") != NULL);

    h_free(h);
}

/* ------------------------------------------------------------------ */
/* Submit: finalizes LIVE blocks, does NOT echo                        */
/* ------------------------------------------------------------------ */

static void test_submit_finalizes_without_echo(void)
{
    TuiStreamSpec streams[1] = { { "content" } };
    H *h = h_new(streams, NULL, 1);
    assert(h);

    h_send(h, tui_msg_stream_delta(0, "partial answer", 14));
    h_flush(h);
    assert(strstr(h_read(h), "R|") == NULL);

    h_send(h, tui_msg_transcript_submit("user line", 9));
    h_flush(h);
    const char *out = h_read(h);
    assert(strstr(out, "R|partial answer\r\n") != NULL);
    assert(strstr(out, "user line") == NULL); /* echo is finish_inline's */

    /* submit with an unflushed system-stream write (raw bytes still
     * live, no classifier to finalize): must not dereference the
     * system stream's NULL classifier */
    h_send(h, tui_msg_stream_text(-1, "unflushed tail", 14, TUI_STREAM_LINES));
    h_send(h, tui_msg_transcript_submit(NULL, 0));
    h_flush(h);

    /* submit with a live system-stream partial row: no crash, and the
     * row closes */
    h_send(h, tui_msg_stream_text(-1, "tail bytes", 10, TUI_STREAM_LINES));
    h_flush(h);
    assert(h->rt->term.inline_partial_open == 1);
    h_send(h, tui_msg_transcript_submit(NULL, 0));
    h_flush(h);
    assert(h->rt->term.inline_partial_open == 0);

    h_free(h);
}

/* ------------------------------------------------------------------ */
/* Clear: resets state, emits nothing, orphans an open partial row     */
/* ------------------------------------------------------------------ */

static void test_clear_resets_and_emits_nothing(void)
{
    TuiStreamSpec streams[1] = { { "content" } };
    H *h = h_new(streams, NULL, 1);
    assert(h);

    h_send(h, tui_msg_stream_delta(0, "before\nx\n", 9));
    h_flush(h);
    assert(tui_transcript_commit_count(h->t) == 1);

    /* an open partial row + clear: emits nothing, orphans the row */
    h_send(h, tui_msg_stream_text(-1, "abc", 3, TUI_STREAM_LINES));
    h_flush(h);
    assert(h->rt->term.inline_partial_open == 1);
    unsigned long commits = tui_transcript_commit_count(h->t);
    size_t before_len = strlen(h_read(h));

    h_send(h, tui_msg_transcript_clear());
    h_flush(h);
    h_flush(h);
    assert(tui_transcript_commit_count(h->t) == commits);
    assert(h->rt->term.inline_partial_open == 0); /* orphaned, not extended */
    /* no transcript content was emitted; and no extension sequence */
    const char *out = h_read(h);
    assert(count_substr(out, "abc") == 1); /* the one from before clear */

    /* the next content does NOT extend the orphaned row */
    h_send(h, tui_msg_stream_text(-1, "def\n", 4, TUI_STREAM_LINES));
    h_flush(h);
    out = h_read(h);
    const char *tail = out + before_len;
    assert(strstr(tail, "def\r\n") != NULL);
    assert(strstr(tail, "\x1b[1A\r\x1b[3C") == NULL); /* no extension */

    /* and the streams work fresh */
    h_send(h, tui_msg_stream_delta(0, "fresh\nagain\n", 12));
    h_flush(h);
    out = h_read(h);
    assert(strstr(out, "R|fresh\r\n") != NULL);

    h_free(h);
}

/* ------------------------------------------------------------------ */
/* Raw-buffer trim                                                     */
/* ------------------------------------------------------------------ */

static void test_trim_after_commit(void)
{
    TuiStreamSpec streams[1] = { { "content" } };
    H *h = h_new(streams, NULL, 1);
    assert(h);

    char big[4096];
    size_t off = 0;
    for (int i = 0; i < 100; i++)
        off += (size_t)snprintf(big + off, sizeof(big) - off, "line-%d\n", i);
    h_send(h, tui_msg_stream_delta(0, big, off));
    h_flush(h);

    /* everything but the lookahead line has been released */
    assert(tui_transcript_stream_raw_len(h->t, 0) < 32);
    /* the system stream keeps nothing after a commit */
    h_send(h, tui_msg_stream_text(-1, "sys\n", 4, TUI_STREAM_LINES));
    h_flush(h);
    assert(tui_transcript_stream_raw_len(h->t, -1) == 0);

    h_free(h);
}

/* ------------------------------------------------------------------ */
/* Sink: framing, tabs, wide chars, attrs                              */
/* ------------------------------------------------------------------ */

static void sink_probe_render(const TuiBlock *blk, const char *text, size_t len,
                              int width, TuiRowSink *sink, void *ud)
{
    (void)blk;
    (void)text;
    (void)len;
    (void)width;
    (void)ud;
    TuiAttr dim = { 0 };
    dim.dim = 1;
    tui_row_attr(sink, dim);
    tui_row_text(sink, "a\tb", 3); /* tab stop at col 8 */
    tui_row_end(sink);
    tui_row_attr_reset(sink);
    tui_row_text(sink, "\xe8\xa1\xa8", 3); /* wide char, width 2 */
    tui_row_pad_to(sink, 4);
    tui_row_text(sink, "x", 1);
    tui_row_end(sink);
    /* composed flags emit in order 1,2,3,4,9,fg,bg — strikethrough is
     * the flag the nevermore markdown renderer needs for `~~strike~~` */
    TuiAttr strike = { 0 };
    strike.bold = 1;
    strike.italic = 1;
    strike.underline = 1;
    strike.strikethrough = 1;
    tui_row_attr(sink, strike);
    tui_row_text(sink, "s", 1);
    tui_row_attr_reset(sink);
    tui_row_end(sink);
}

static void test_sink_tabs_wide_pad_attrs(void)
{
    TuiStreamSpec streams[1] = { { "content" } };
    TuiTranscriptConfig cfg = {
        .render_block = sink_probe_render,
        .render_live = test_render_live,
        .streams = streams,
        .n_streams = 1,
    };
    TuiTranscript *t = tui_transcript_create(&cfg);
    assert(t);
    H *h = calloc(1, sizeof(*h));
    h->text = malloc(OUT_CAP);
    h->out = tmpfile();
    h->t = t;
    TuiRuntimeConfig rcfg = { .raw_mode = 0, .output = h->out };
    h->rt =
        tui_runtime_create((TuiComponent *)tui_transcript_component(t), t, &rcfg);
    tui_runtime_set_transcript(h->rt, t);
    tui_runtime_send(h->rt, tui_msg_window_size(60, 10));

    h_send(h, tui_msg_stream_delta(0, "unit\nnext\n", 10));
    h_flush(h);
    const char *out = h_read(h);
    /* tab expanded to the next multiple of 8 (col 1 -> col 8); the
     * dim attr opens the row and resets after its terminator */
    assert(strstr(out, "\x1b[0;2ma       b\r\n") != NULL);
    /* composed flags: 1 (bold), 3 (italic), 4 (underline), 9 (strike) */
    assert(strstr(out, "\x1b[0;1;3;4;9ms\x1b[0m") != NULL);
    /* wide char occupies 2 cols; pad_to(4) adds 2 spaces; then x */
    assert(strstr(out, "\x1b[0m\xe8\xa1\xa8  x\r\n") != NULL);

    h_free(h);
}

/* The attr's colors are TuiColor, so the CALLER owns the tier. Pin all
 * four spellings: an ANSI16 color emits the palette SLOT (30+n for the
 * standard half, 90+n-8 for the bright one) and never a 24-bit
 * sequence, ANSI256 its 38;5;n form, RGB its 38;2;r;g;b, and NONE
 * nothing at all. This is what lets an app hand nacre a 16-color
 * decision: nacre never downsamples, because a downsample would be a
 * guess at a palette the app already knows. */
static void sink_probe_color_tiers(const TuiBlock *blk, const char *text,
                                   size_t len, int width, TuiRowSink *sink,
                                   void *ud)
{
    (void)blk;
    (void)text;
    (void)len;
    (void)width;
    (void)ud;

    TuiAttr rgb = { 0 };
    rgb.fg = tui_color_rgb(0x62, 0x72, 0xa4);
    tui_row_attr(sink, rgb);
    tui_row_text(sink, "rgb", 3);
    tui_row_attr_reset(sink);
    tui_row_end(sink);

    TuiAttr a16 = { 0 };
    a16.fg = tui_color_ansi(6); /* standard half: 30 + 6 */
    a16.bg = tui_color_ansi(8); /* bright half: 100 + 8 - 8 */
    tui_row_attr(sink, a16);
    tui_row_text(sink, "a16", 3);
    tui_row_attr_reset(sink);
    tui_row_end(sink);

    TuiAttr a256 = { 0 };
    a256.fg = tui_color_ansi(200);
    tui_row_attr(sink, a256);
    tui_row_text(sink, "a256", 4);
    tui_row_attr_reset(sink);
    tui_row_end(sink);

    /* NONE is the "no color" that used to be a has_fg flag: the attrs
     * that remain (bold here) are all that is emitted. */
    TuiAttr none = { 0 };
    none.bold = 1;
    tui_row_attr(sink, none);
    tui_row_text(sink, "none", 4);
    tui_row_attr_reset(sink);
    tui_row_end(sink);
}

static void test_sink_attr_colors_are_tier_aware(void)
{
    TuiStreamSpec streams[1] = { { "content" } };
    TuiTranscriptConfig cfg = {
        .render_block = sink_probe_color_tiers,
        .render_live = test_render_live,
        .streams = streams,
        .n_streams = 1,
    };
    TuiTranscript *t = tui_transcript_create(&cfg);
    assert(t);
    H *h = calloc(1, sizeof(*h));
    h->text = malloc(OUT_CAP);
    h->out = tmpfile();
    h->t = t;
    TuiRuntimeConfig rcfg = { .raw_mode = 0, .output = h->out };
    h->rt =
        tui_runtime_create((TuiComponent *)tui_transcript_component(t), t, &rcfg);
    tui_runtime_set_transcript(h->rt, t);
    tui_runtime_send(h->rt, tui_msg_window_size(60, 10));

    h_send(h, tui_msg_stream_delta(0, "unit\nnext\n", 10));
    h_flush(h);
    const char *out = h_read(h);

    /* 24-bit: the RGB the caller asked for, verbatim */
    assert(strstr(out, "\x1b[0;38;2;98;114;164mrgb\x1b[0m") != NULL);
    /* 16-color: palette indexes, and NO 38;2 anywhere near them */
    assert(strstr(out, "\x1b[0;36;100ma16\x1b[0m") != NULL);
    /* 256-color: the 38;5;n form */
    assert(strstr(out, "\x1b[0;38;5;200ma256\x1b[0m") != NULL);
    /* NONE: only the flags that were set */
    assert(strstr(out, "\x1b[0;1mnone\x1b[0m") != NULL);

    h_free(h);
}

/* ------------------------------------------------------------------ */
/* Resize: live re-layouts; committed rows stay put                    */
/* ------------------------------------------------------------------ */

static void test_resize_live_relayout(void)
{
    TuiStreamSpec streams[1] = { { "content" } };
    H *h = h_new(streams, NULL, 1);
    assert(h);

    h_send(h, tui_msg_stream_delta(0, "committed line\nnext\n", strlen("committed line\nnext\n")));
    h_flush(h);
    const char *out_before = h_read(h);
    size_t len_before = strlen(out_before);

    /* an unterminated tail: live = "next\n" + 28 a's; at width 20 the
     * tail wraps to 3 rows, at width 60 to 2 */
    h_send(h, tui_msg_stream_delta(0, "aaaaaaaaaaaaaaaaaaaaaaaaaaaa", 28));
    assert(tui_transcript_live_rows(h->t, 20, 10) == 3);
    assert(tui_transcript_live_rows(h->t, 60, 10) == 2);

    /* resize + flush: committed bytes never re-laid-out */
    h_send(h, tui_msg_window_size(20, 10));
    h_flush(h);
    const char *out_after = h_read(h);
    assert(strncmp(out_before, out_after, len_before) == 0);

    h_free(h);
}

/* ------------------------------------------------------------------ */
/* Escape sequences split across commits stay verbatim + zero width    */
/* ------------------------------------------------------------------ */

/* A sink probe for split-escape column math: pad_to must treat the
 * sequence-final byte as zero width (with the carry state resumed). */
static void sink_split_escape_render(TuiRowSink *sink)
{
    tui_row_text(sink, "\x1b[31", 4); /* ESC [ 3 1 — split mid-CSI */
    tui_row_text(sink, "mAB", 3);     /* 'm' completes the sequence */
    tui_row_pad_to(sink, 5);          /* AB at col 2 -> 3 spaces */
    tui_row_text(sink, "Z", 1);
    tui_row_end(sink);
}

static void test_split_escape_sequence_passthrough(void)
{
    TuiStreamSpec streams[1] = { { "content" } };
    H *h = h_new(streams, NULL, 1);
    assert(h);

    /* Byte path: an OPEN sequence is buffered — nothing is emitted
     * until the sequence completes (the decision is made on the whole
     * sequence), so the first commit writes nothing at all. */
    static const char csi_head[] = "\x1b[31";
    static const char csi_tail[] = "mred\n";
    h_send(h, tui_msg_stream_text(-1, csi_head, strlen(csi_head), TUI_STREAM_LINES));
    h_flush(h);
    assert(h->rt->term.inline_partial_open == 0); /* nothing emitted yet */

    h_send(h, tui_msg_stream_text(-1, csi_tail, strlen(csi_tail), TUI_STREAM_LINES));
    h_flush(h);
    const char *out = h_read(h);
    /* SGR kept, one row — and the write ends at default (see the SGR
     * containment tests: the live region is repainted in the same write) */
    assert(strstr(out, "\x1b[31mred\x1b[0m\r\n") != NULL);
    assert(strstr(out, "\r\nmred\r\n") == NULL);  /* no fresh-line lie */
    assert(h->rt->term.inline_partial_open == 0); /* row completed */

    /* Policy: framing sequences (cursor movement, EL) are stripped,
     * SGR survives. */
    static const char csi_cursor[] = "\x1b[10;20Hx";
    h_send(h, tui_msg_stream_text(-1, csi_cursor, strlen(csi_cursor), TUI_STREAM_LINES));
    h_flush(h);
    out = h_read(h);
    assert(strstr(out, "\x1b[10;20H") == NULL); /* cursor move stripped */
    assert(strstr(out, "x") != NULL);           /* text kept */

    /* OSC and APC/DCS are stripped too */
    static const char osc[] = "\x1b]0;title\x07visible\n";
    h_send(h, tui_msg_stream_text(-1, osc, strlen(osc), TUI_STREAM_LINES));
    h_flush(h);
    out = h_read(h);
    assert(strstr(out, "\x1b]0;title") == NULL);
    /* the colour set above is still in effect, so this write restates it
     * in front of the text (SGR containment) — the text is what matters */
    assert(strstr(out, "visible") != NULL);
    static const char apc[] = "\x1b_G a=T\x1b\\plain\n";
    h_send(h, tui_msg_stream_text(-1, apc, strlen(apc), TUI_STREAM_LINES));
    h_flush(h);
    out = h_read(h);
    assert(strstr(out, "\x1b_G") == NULL);
    assert(strstr(out, "plain") != NULL);

    /* Sink path: split across two tui_row_text calls, the carry state
     * must keep the sequence at zero width (pad_to sees col 2). */
    g_row_probe = sink_split_escape_render;
    h_send(h, tui_msg_stream_delta(0, "x\ny\n", 4));
    h_flush(h);
    g_row_probe = NULL;
    out = h_read(h);
    /* the sink's own SGR, and the write's closing reset inside the row */
    assert(strstr(out, "\x1b[31mAB   Z\x1b[0m\r\n") != NULL);

    /* An open byte row holding only zero-width SGR bytes still counts
     * as open: the next rendered unit starts below it, not on it. */
    h_send(h, tui_msg_stream_text(-1, "\x1b[32m", 5, TUI_STREAM_LINES));
    h_flush(h);
    h_send(h, tui_msg_stream_delta(0, "A\nB\n", 4));
    h_flush(h);
    out = h_read(h);
    /* the extension anchors at the open SGR row (up-1, CR); the
     * pending "y" (lookahead) commits first, then "A" — never R| rows
     * on the SGR's row. The write also restates the state it continues
     * (after the leading break) and closes at default inside the last
     * row, which is why the rows are not the whole of the payload. */
    assert(strstr(out, "\x1b[1A\r\r\n") != NULL);
    assert(strstr(out, "\x1b[1A\rR|") == NULL);
    assert(strstr(out, "R|y\r\nR|A") != NULL);
    assert(strstr(out, "\x1b[31m\x1b[32mR|y") != NULL);
    assert(strstr(out, "R|A\x1b[0m\r\n") != NULL);

    h_free(h);
}

/* ------------------------------------------------------------------ */
/* No bare LF in anything nacre writes                                  */
/* ------------------------------------------------------------------ */

static void test_no_bare_lf_anywhere(void)
{
    TuiStreamSpec streams[1] = { { "content" } };
    H *h = h_new(streams, NULL, 1);
    assert(h);

    static const char tool[] = "tool output\r\nwith\nmixed\rlines\n";
    h_send(h, tui_msg_stream_text(-1, tool, strlen(tool), TUI_STREAM_LINES));
    h_send(h, tui_msg_stream_delta(0, "one\ntwo\n", 8));
    h_send(h, tui_msg_stream_delta(0, "three", 5));
    h_send(h, tui_msg_stream_end(0));
    h_flush(h);
    const char *out = h_read(h);
    for (const char *p = out; *p; p++)
        assert(*p != '\n' || (p > out && p[-1] == '\r'));

    h_free(h);
}

/* ------------------------------------------------------------------ */
/* main                                                                */
/* ------------------------------------------------------------------ */

/* ------------------------------------------------------------------ */
/* IMAGE commit gate: an IMAGE unit waits for the terminal profile     */
/* ------------------------------------------------------------------ */

/* Resolve the harness's runtime profile as a kitty terminal (the
 * transcript reads the verdict through its copy, refreshed at the
 * commit pass). */
static void h_profile_kitty(H *h)
{
    h->rt->probe_state = 3;
    h->rt->profile.resolved = 1;
    h->rt->profile.kitty_graphics = 1;
    h->rt->profile.cell_w_px = 10;
    h->rt->profile.cell_h_px = 20;
}

static void h_profile_iterm2(H *h)
{
    h->rt->probe_state = 3;
    h->rt->profile.resolved = 1;
    h->rt->profile.iterm2_images = 1;
}

static void h_profile_sixel(H *h)
{
    h->rt->probe_state = 3;
    h->rt->profile.resolved = 1;
    h->rt->profile.sixel = 1;
    h->rt->profile.cell_w_px = 10;
    h->rt->profile.cell_h_px = 6;
}

/* Classifier that opens a paragraph block on a "!img" line, kind IMAGE. */
static TuiLineClass image_classify(void *state, const char *line, size_t len,
                                   const char *prev, size_t prev_len,
                                   TuiBlockKind *out_kind)
{
    (void)state;
    (void)prev;
    *out_kind = TUI_BLOCK_PARAGRAPH;
    if (len >= 4 && strncmp(line, "!img", 4) == 0) {
        *out_kind = TUI_BLOCK_IMAGE;
        return TUI_LINE_BLOCK_START;
    }
    if (len == 0)
        return TUI_LINE_BLANK;
    return TUI_LINE_CONTINUES;
}

static const TuiClassifier image_cls = {
    .state = NULL,
    .classify = image_classify,
    .reset = NULL,
};

/* CONTINUES EXTENDS whatever is live — block-granular kinds included.
 * That is the other half of the verdict contract (stream.h), and it is
 * why a kind whose text is ONE line has to be ended from the classifier
 * side: nacre obeys the app's verdict and never second-guesses the
 * grammar. Pinned here as the mechanism, on a classifier that answers
 * CONTINUES for the line after an image (the app's own verdicts are the
 * app's to track — a classifier that forgets is how an image block grew
 * a second line, degraded to its marker, and lost the text). */
static void test_continues_extends_a_live_image_block(void)
{
    TuiStreamSpec streams[1] = { { "content" } };
    const TuiClassifier *classifiers[1] = { &image_cls };
    g_measure_enabled = 1;
    H *h = h_new(streams, classifiers, 1);
    g_measure_enabled = 0;
    assert(h);
    h_profile_kitty(h);

    h_send(h, tui_msg_stream_delta(0, "!img a:b\nplain line\n", 20));
    h_send(h, tui_msg_stream_end(0));
    h_flush(h);

    /* ONE image unit, emitted once, and its text is BOTH lines — what
     * the app's measure then has to parse. */
    assert(g_img_calls == 1);
    assert(g_img_rendered == 1);
    assert(g_img_text_len == strlen("!img a:b\nplain line\n"));
    assert(strcmp(g_img_text, "!img a:b\nplain line\n") == 0);

    h_free(h);
}

/* Direct-posted image unit (tui_msg_stream_image): finalizes pending
 * text, emits one IMAGE unit with a fresh id, and resets the classifier
 * prev so the next line starts at a block boundary. */
static void test_stream_image_unit_finalizes_pending_text(void)
{
    TuiStreamSpec streams[1] = { { "content" } };
    const TuiClassifier *classifiers[1] = { &image_cls };
    g_measure_enabled = 1;
    H *h = h_new(streams, classifiers, 1);
    g_measure_enabled = 0;
    assert(h);
    h_profile_kitty(h);

    /* Stream some text WITHOUT a trailing newline: the line is pending. */
    h_send(h, tui_msg_stream_delta(0, "before", 6));
    h_send(h, tui_msg_stream_image(0, "!img a:b", 8));
    h_flush(h);

    const char *out = h_read(h);
    /* The pending text committed first, then the image rendered. */
    const char *text = strstr(out, "R|before");
    const char *apc = strstr(out, "\x1b_Ga=T,f=100");
    assert(text && apc);
    assert(text < apc);
    assert(g_img_calls == 1);
    assert(g_img_rendered == 1);
    assert(g_img_block_calls == 0);

    /* A following line classifies with a blank prev (block boundary). */
    h_send(h, tui_msg_stream_delta(0, "after\n\n", 7));
    h_flush(h);
    assert(strstr(h_read(h), "R|after") != NULL);

    h_free(h);
}

/* An unresolved profile defers an explicit image unit; text posted after
 * it freezes BEHIND it, and once the profile resolves the held units
 * drain in order. */
static void test_stream_image_unit_defers_until_profile_resolves(void)
{
    TuiStreamSpec streams[1] = { { "content" } };
    const TuiClassifier *classifiers[1] = { &image_cls };
    g_measure_enabled = 1;
    H *h = h_new(streams, classifiers, 1);
    g_measure_enabled = 0;
    assert(h);

    h_probe_outstanding(h);
    h_send(h, tui_msg_stream_image(0, "!img a:b", 8));
    h_flush(h);
    assert(tui_transcript_commit_count(h->t) == 0);
    assert(tui_transcript_commit_gated(h->t) == 1);
    assert(g_img_calls == 0);

    /* text after the image freezes behind it */
    h_send(h, tui_msg_stream_delta(0, "tail\n\n", 6));

    h_profile_kitty(h);
    h_flush(h);
    assert(tui_transcript_commit_count(h->t) == 1);
    const char *out = h_read(h);
    const char *img = strstr(out, "\x1b_Ga=T,f=100");
    const char *tail = strstr(out, "R|tail");
    assert(img && tail && tail > img);
    assert(g_img_calls == 1);

    h_free(h);
}

/* No measure_image configured: an explicit image unit degrades through
 * render_block (ungated, like classifier-discovered images). */
static void test_stream_image_unit_without_measure_degrades(void)
{
    TuiStreamSpec streams[1] = { { "content" } };
    const TuiClassifier *classifiers[1] = { &image_cls };
    H *h = h_new(streams, classifiers, 1); /* no measure installed */
    assert(h);

    h_send(h, tui_msg_stream_image(0, "!img a:b", 8));
    h_flush(h);
    assert(g_img_block_calls == 1);
    assert(strstr(h_read(h), "R|!img a:b") != NULL);

    h_free(h);
}

static void test_image_without_measure_is_ungated(void)
{
    /* measure_image is NULL: the IMAGE unit degrades to its text at
     * freeze time and is NOT gated — nothing about a text-degraded
     * unit's rendering depends on the profile, so an outstanding
     * (unanswered) probe must not hold the batch. */
    TuiStreamSpec streams[1] = { { "content" } };
    const TuiClassifier *classifiers[1] = { &image_cls };
    H *h = h_new(streams, classifiers, 1); /* no measure installed */
    assert(h);

    h_probe_outstanding(h);
    h_send(h, tui_msg_stream_delta(0, "!img a:b\n\n", 10));
    h_flush(h);
    assert(tui_transcript_commit_count(h->t) == 1);
    assert(tui_transcript_commit_gated(h->t) == 0);
    assert(strstr(h_read(h), "R|!img a:b") != NULL);

    h_free(h);
}

static void test_image_defer_resolves_when_no_probe_declared(void)
{
    /* measure_image installed but no probe was ever declared (the
     * component has no view / forgot the declaration): probe_ensure
     * must reach a conservative verdict immediately — the held units
     * degrade, and the batch never deadlocks. */
    TuiStreamSpec streams[1] = { { "content" } };
    const TuiClassifier *classifiers[1] = { &image_cls };
    g_measure_enabled = 1;
    H *h = h_new(streams, classifiers, 1);
    g_measure_enabled = 0;
    assert(h);
    /* probe_state stays 0: nothing ever declared one */

    h_send(h, tui_msg_stream_delta(0, "!img a:b\n\n", 10));
    h_flush(h);
    assert(tui_transcript_commit_count(h->t) == 1);
    assert(tui_transcript_commit_gated(h->t) == 0);
    /* the conservative verdict ran measure, which refused (no
     * graphics), so the app's render_block marker committed */
    assert(g_img_calls == 1);
    assert(g_img_block_calls == 1);
    assert(strstr(h_read(h), "R|!img a:b") != NULL);

    h_free(h);
}

static void test_non_image_never_gated(void)
{
    TuiStreamSpec streams[1] = { { "content" } };
    H *h = h_new(streams, NULL, 1);
    assert(h);

    /* an unresolved probe must not hold ordinary text */
    h_probe_outstanding(h);
    h_send(h, tui_msg_stream_delta(0, "hello\nworld\n", 12));
    h_flush(h);
    assert(tui_transcript_commit_count(h->t) == 1);
    assert(tui_transcript_commit_gated(h->t) == 0);

    h_free(h);
}

/* ------------------------------------------------------------------ */
/* IMAGE tier: transports, row reservation, deferral, ids              */
/* ------------------------------------------------------------------ */

static void test_image_kitty_golden_bytes(void)
{
    TuiStreamSpec streams[1] = { { "content" } };
    const TuiClassifier *classifiers[1] = { &image_cls };
    g_measure_enabled = 1;
    H *h = h_new(streams, classifiers, 1);
    g_measure_enabled = 0;
    assert(h);
    h_profile_kitty(h);

    h_send(h, tui_msg_stream_delta(0, "!img a:b\n\n", 10));
    h_flush(h);
    const char *out = h_read(h);

    /* one APC, keys on it (a=T transmit-and-display, f=100 PNG, s/v
     * source pixels, cells c/r, id, quiet, no terminal cursor move),
     * the pinned payload, ST, and THREE row terminators for the three
     * reserved rows */
    char golden[160];
    snprintf(golden, sizeof(golden),
             "\x1b_Ga=T,f=100,s=8,v=4,c=60,r=3,i=1,q=2,C=1;" IMG_B64
             "\x1b\\\r\n\r\n\r\n");
    assert(strstr(out, golden) != NULL);
    assert(g_img_calls == 1);
    assert(g_img_rendered == 1);
    assert(g_img_block_calls == 0); /* no degraded fallback          */
    assert(g_img_profile_seen.kitty_graphics == 1);

    h_free(h);
}

static void test_image_iterm2_golden_bytes(void)
{
    TuiStreamSpec streams[1] = { { "content" } };
    const TuiClassifier *classifiers[1] = { &image_cls };
    g_measure_enabled = 1;
    H *h = h_new(streams, classifiers, 1);
    g_measure_enabled = 0;
    assert(h);
    h_profile_iterm2(h);

    h_send(h, tui_msg_stream_delta(0, "!img a:b\n\n", 10));
    h_flush(h);
    const char *out = h_read(h);

    char golden[128];
    snprintf(golden, sizeof(golden),
             "\x1b]1337;File=inline=1;size=12;width=60;height=3:" IMG_B64
             "\x07");
    assert(strstr(out, golden) != NULL);
    assert(g_img_rendered == 1);

    h_free(h);
}

/* sixel: one DCS — P1=0/P2=1/P3=0, the square-pixel raster with the
 * payload's pixel dims, the palette, then the bands (register passes
 * with $ between registers and - between bands, run-length encoded) and
 * ST. The terminal lands the cursor below the image, so the row closes
 * without a terminator (see test_image_sixel_reserves_no_row). */
static void test_image_sixel_golden_bytes(void)
{
    TuiStreamSpec streams[1] = { { "content" } };
    const TuiClassifier *classifiers[1] = { &image_cls };
    g_measure_enabled = 1;
    H *h = h_new(streams, classifiers, 1);
    g_measure_enabled = 0;
    assert(h);
    h_profile_sixel(h);

    h_send(h, tui_msg_stream_delta(0, "!img a:b\n\n", 10));
    h_flush(h);
    const char *out = h_read(h);

    const char *golden =
        "\x1bP0;1;0q\"1;1;3;12"
        "#0;2;100;0;0#1;2;0;100;0"
        "#0~?~"
        "$#1?~?"
        "-#0!3~"
        "\x1b\\";
    assert(strstr(out, golden) != NULL);
    assert(g_img_calls == 1);
    assert(g_img_rendered == 1);
    assert(g_img_block_calls == 0); /* no degraded fallback */
    assert(g_img_profile_seen.sixel == 1);

    h_free(h);
}

/* The sixel reservation is NO row: the terminal lands the cursor below
 * the image, so the following unit's bytes come right after the image's
 * ST — a terminator would leave a blank line under the picture. */
static void test_image_sixel_reserves_no_row(void)
{
    TuiStreamSpec streams[1] = { { "content" } };
    const TuiClassifier *classifiers[1] = { &image_cls };
    g_measure_enabled = 1;
    H *h = h_new(streams, classifiers, 1);
    g_measure_enabled = 0;
    assert(h);
    h_profile_sixel(h);

    h_send(h, tui_msg_stream_delta(0, "!img a:b\n\n", 10));
    h_send(h, tui_msg_stream_delta(0, "after\n\n", 7));
    h_flush(h);
    const char *out = h_read(h);

    const char *st = strstr(out, "\x1b\\");
    const char *after = strstr(out, "after");
    assert(st && after);
    /* no terminator between the image's ST and the next unit */
    assert(strncmp(st + 2, "\r\n", 2) != 0);
    assert(after > st);

    h_free(h);
}

/* The iTerm2 reservation is NO row: the terminal lands the cursor below
 * the image, so the following unit's bytes come right after the image's
 * BEL — a terminator would leave a blank line under the picture. */
static void test_image_iterm2_reserves_no_row(void)
{
    TuiStreamSpec streams[1] = { { "content" } };
    const TuiClassifier *classifiers[1] = { &image_cls };
    g_measure_enabled = 1;
    H *h = h_new(streams, classifiers, 1);
    g_measure_enabled = 0;
    assert(h);
    h_profile_iterm2(h);

    h_send(h, tui_msg_stream_delta(0, "!img a:b\n\n", 10));
    h_send(h, tui_msg_stream_delta(0, "after\n\n", 7));
    h_flush(h);
    const char *out = h_read(h);

    const char *bel = strstr(out, "\x07");
    const char *after = strstr(out, "after");
    assert(bel && after);
    /* no terminator between the image's BEL and the next unit */
    assert(strncmp(bel + 1, "\r\n", 2) != 0);
    assert(after > bel);

    h_free(h);
}

static void test_image_row_reservation_bounds_the_next_unit(void)
{
    /* an image followed by a paragraph line: the next unit's bytes
     * come AFTER the image's three row terminators, and the batch is
     * one commit */
    TuiStreamSpec streams[1] = { { "content" } };
    const TuiClassifier *classifiers[1] = { &image_cls };
    g_measure_enabled = 1;
    H *h = h_new(streams, classifiers, 1);
    g_measure_enabled = 0;
    assert(h);
    h_profile_kitty(h);

    h_send(h, tui_msg_stream_delta(0, "!img a:b\n\n", 10));
    h_send(h, tui_msg_stream_delta(0, "after\n\n", 7));
    h_flush(h);
    assert(tui_transcript_commit_count(h->t) == 1);

    const char *out = h_read(h);
    const char *img = strstr(out, "\x1b_Ga=T,f=100");
    const char *next = strstr(out, "R|after");
    assert(img && next);
    assert(next > img);
    /* exactly the image's 3 terminators between the ST and the next
     * unit's first byte */
    const char *st = strstr(img, "\x1b\\");
    assert(st && next == st + 2 + 6); /* ST + "\r\n\r\n\r\n"       */

    h_free(h);
}

static void test_image_defers_until_profile_resolves(void)
{
    /* profile unresolved: the IMAGE unit (and everything freezing
     * behind it) is HELD, not staged — the batch does not write, the
     * gate reports 1, and order survives the drain */
    TuiStreamSpec streams[1] = { { "content" } };
    const TuiClassifier *classifiers[1] = { &image_cls };
    g_measure_enabled = 1;
    H *h = h_new(streams, classifiers, 1);
    g_measure_enabled = 0;
    assert(h);

    h_send(h, tui_msg_stream_delta(0, "!img a:b\n\n", 10));
    h_probe_outstanding(h);
    h_flush(h);
    assert(tui_transcript_commit_count(h->t) == 0);
    assert(tui_transcript_staged_bytes(h->t) == 0); /* held, not staged */
    assert(tui_transcript_commit_gated(h->t) == 1);
    assert(g_img_calls == 0); /* measure never ran unresolved    */

    /* a later unit freezes BEHIND the held image (freeze order) */
    h_send(h, tui_msg_stream_delta(0, "tail\n\n", 6));

    /* the profile resolves: one commit, image first, text after */
    h->rt->probe_state = 3;
    h->rt->profile.resolved = 1;
    h->rt->profile.kitty_graphics = 1;
    h_flush(h);
    assert(tui_transcript_commit_count(h->t) == 1);
    const char *out = h_read(h);
    const char *img = strstr(out, "\x1b_Ga=T,f=100");
    const char *tail = strstr(out, "R|tail");
    assert(img && tail && tail > img);
    assert(g_img_calls == 1);

    h_free(h);
}

static void test_image_measure_refusal_degrades_to_render_block(void)
{
    TuiStreamSpec streams[1] = { { "content" } };
    const TuiClassifier *classifiers[1] = { &image_cls };
    g_measure_enabled = 1;
    H *h = h_new(streams, classifiers, 1);
    g_measure_enabled = 0;
    assert(h);
    /* resolved profile with NO graphics: measure refuses */
    h->rt->probe_state = 3;
    h->rt->profile.resolved = 1;

    h_send(h, tui_msg_stream_delta(0, "!img a:b\n\n", 10));
    h_flush(h);
    assert(g_img_calls == 1);
    assert(g_img_rendered == 0);
    assert(g_img_block_calls == 1);
    /* the app's render_block drew the degradation marker text */
    assert(strstr(h_read(h), "R|!img a:b") != NULL);

    h_free(h);
}

static void test_image_ids_are_monotonic_across_clear(void)
{
    TuiStreamSpec streams[1] = { { "content" } };
    const TuiClassifier *classifiers[1] = { &image_cls };
    g_measure_enabled = 1;
    H *h = h_new(streams, classifiers, 1);
    g_measure_enabled = 0;
    assert(h);
    h_profile_kitty(h);

    h_send(h, tui_msg_stream_delta(0, "!img one\n\n", 10));
    h_flush(h);
    h_send(h, tui_msg_stream_delta(0, "!img two\n\n", 10));
    h_flush(h);
    h_send(h, tui_msg_transcript_clear());
    h_send(h, tui_msg_stream_delta(0, "!img three\n\n", 12));
    h_flush(h);

    const char *out = h_read(h);
    /* kitty i= ids 1, 2 then 3: the counter survives the clear, so a
     * re-used id can never replace a scrollback image */
    assert(strstr(out, "i=1,") != NULL);
    assert(strstr(out, "i=2,") != NULL);
    assert(strstr(out, "i=3,") != NULL);

    h_free(h);
}

static void test_image_large_payload_is_chunked(void)
{
    /* payloads over one 3072-byte chunk ride kitty's m=1/m=0 chunked
     * transmission: two APCs, the full key set only on the first, and
     * the concatenated base64 is exactly the payload's. 'A'*3
     * encodes to "QUFB"; 4000 = 1333*3 + 1, so the tail is "QQ==". */
    TuiStreamSpec streams[1] = { { "content" } };
    const TuiClassifier *classifiers[1] = { &image_cls };
    static unsigned char big[4000];
    memset(big, 'A', sizeof(big));
    g_measure_enabled = 1;
    H *h = h_new(streams, classifiers, 1);
    g_measure_enabled = 0;
    assert(h);
    h_profile_kitty(h);
    g_img_payload = big;
    g_img_payload_len = sizeof(big);

    h_send(h, tui_msg_stream_delta(0, "!img a:b\n\n", 10));
    h_flush(h);
    g_img_payload = IMG_PAYLOAD;
    g_img_payload_len = IMG_PAYLOAD_LEN;

    const char *out = h_read(h);
    assert(count_substr(out, "\x1b_G") == 2);
    assert(strstr(out, "a=T,f=100,s=8,v=4,c=60,r=3,i=1,q=2,C=1,m=1;") != NULL);
    assert(strstr(out, "\x1b_Gq=2,m=0;") != NULL);
    /* 4096 encoded bytes in chunk 1 + 1240 in chunk 2: "QUFB" x 1333
     * and the padded one-byte tail, nothing lost */
    assert(count_substr(out, "QUFB") == 1333);
    assert(strstr(out, "QQ==") != NULL);
    /* both chunks are terminated with ST, so the whole payload is
     * well-formed APC framing */
    assert(count_substr(out, "\x1b\\") == 2);

    h_free(h);
}

/* A logical line longer than the width must reach the scrollback as
 * ONE byte run (a single trailing \r\n): no width break is baked in,
 * so the terminal can soft-wrap AND reflow it on resize. */
static void test_committed_line_is_not_width_wrapped(void)
{
    TuiStreamSpec streams[1] = { { "content" } };
    H *h = h_new(streams, NULL, 1); /* width 60 */
    assert(h);

    char line[121];
    memset(line, 'x', 100);
    line[100] = '\n';
    line[101] = '\0';

    h_send(h, tui_msg_stream_delta(0, line, 101));
    h_send(h, tui_msg_stream_delta(0, "after\n", 6));
    h_flush(h);

    assert(tui_transcript_commit_count(h->t) == 1);
    const char *out = h_read(h);
    /* 100 columns on a 60-wide terminal: still one row, no break */
    char expect[128];
    snprintf(expect, sizeof(expect), "R|%.*s\r\n", 100, line);
    assert(strstr(out, expect) != NULL);
    assert(count_substr(out, "R|") == 1); /* exactly one committed row */

    h_free(h);
}

/* The byte path (system stream) has no live representation, so its
 * committed bytes are never width-wrapped either. */
static void test_committed_byte_run_is_not_width_wrapped(void)
{
    TuiStreamSpec streams[1] = { { "content" } };
    H *h = h_new(streams, NULL, 1); /* width 60 */
    assert(h);

    char line[121];
    memset(line, 'y', 100);
    line[100] = '\n';
    line[101] = '\0';

    h_send(h, tui_msg_stream_text(-1, line, 101, TUI_STREAM_LINES));
    h_flush(h);

    const char *out = h_read(h);
    char expect[128];
    snprintf(expect, sizeof(expect), "%.*s\r\n", 100, line);
    assert(strstr(out, expect) != NULL); /* one run, one break */

    h_free(h);
}

/* A partial (unterminated) committed row that soft-wrapped is extended
 * at its true end: one physical row up with a column carry. */
static void test_partial_row_wrapped_extends_at_column(void)
{
    TuiStreamSpec streams[1] = { { "content" } };
    H *h = h_new(streams, NULL, 1); /* width 60 */
    assert(h);

    char run[91];
    memset(run, 'z', 90); /* 90 cols -> wraps to row 1, col 30 */
    h_send(h, tui_msg_stream_text(-1, run, 90, TUI_STREAM_LINES));
    h_flush(h);
    assert(h->rt->term.inline_partial_open == 1);
    assert(h->rt->term.inline_partial_cols == 90);

    h_send(h, tui_msg_stream_text(-1, "def\n", 4, TUI_STREAM_LINES));
    h_flush(h);
    assert(h->rt->term.inline_partial_open == 0);
    /* up one physical row, then right to column 30 (90 % 60) */
    assert(strstr(h_read(h), "\x1b[1A\r\x1b[30Cdef\r\n") != NULL);

    h_free(h);
}

/* A partial row whose last glyph exactly filled a physical row needs no
 * up: \r\n already landed on the append row (column 0). */
static void test_partial_row_exact_wrap_extends_on_row(void)
{
    TuiStreamSpec streams[1] = { { "content" } };
    H *h = h_new(streams, NULL, 1); /* width 60 */
    assert(h);

    char run[61];
    memset(run, 'q', 60); /* exactly one full row */
    h_send(h, tui_msg_stream_text(-1, run, 60, TUI_STREAM_LINES));
    h_flush(h);
    assert(h->rt->term.inline_partial_cols == 60);

    h_send(h, tui_msg_stream_text(-1, "def\n", 4, TUI_STREAM_LINES));
    h_flush(h);
    /* no cursor-up, no forward: \r + continuation on the next row */
    assert(strstr(h_read(h), "\rdef\r\n") != NULL);
    assert(strstr(h_read(h), "\x1b[1A\rdef") == NULL);

    h_free(h);
}

/* A container's open verdict is a block boundary for a LIVE block, not
 * just a pend-freezing line: a table (or image) still live when a fence
 * opens must commit FIRST, or the scrollback order inverts. */
typedef struct
{
    int in_table;
    int in_fence;
} FenceAfterTableState;

static TuiLineClass fence_after_table_classify(void *state, const char *line,
                                               size_t len, const char *prev,
                                               size_t prev_len,
                                               TuiBlockKind *out_kind)
{
    FenceAfterTableState *st = state;
    (void)prev;
    (void)prev_len;
    int fence = (len >= 3 && line[0] == '`' && line[1] == '`' && line[2] == '`');
    if (st->in_fence) {
        if (fence) {
            st->in_fence = 0;
            return TUI_LINE_CONTAINER_CLOSE;
        }
        return TUI_LINE_CONTINUES;
    }
    if (fence) {
        st->in_table = 0;
        st->in_fence = 1;
        *out_kind = TUI_BLOCK_FENCE; /* labeled: line-emitted */
        return TUI_LINE_CONTAINER_OPEN;
    }
    if (len == 0) {
        st->in_table = 0;
        return TUI_LINE_BLANK;
    }
    if (!st->in_table) {
        st->in_table = 1;
        *out_kind = TUI_BLOCK_TABLE;
        return TUI_LINE_BLOCK_START;
    }
    return TUI_LINE_CONTINUES; /* a table row extends the live block */
}

static void test_container_open_finalizes_live_block(void)
{
    TuiStreamSpec streams[1] = { { "content" } };
    FenceAfterTableState st = { 0, 0 };
    const TuiClassifier cls = {
        .state = &st,
        .classify = fence_after_table_classify,
        .reset = NULL,
    };
    const TuiClassifier *classifiers[1] = { &cls };
    H *h = h_new(streams, classifiers, 1);
    assert(h);

    /* a table is live (block-granular: nothing committed yet) … */
    h_send(h, tui_msg_stream_delta(0, "| a |\n| b |\n", 12));
    h_flush(h);
    assert(strstr(h_read(h), "R|") == NULL);

    /* … and a fence opens with NO blank between (legal markdown): the
     * table's rows commit here, as one unit, before the fence */
    h_send(h, tui_msg_stream_delta(0, "```c\n", 5));
    h_flush(h);
    const char *out = h_read(h);
    assert(strstr(out, "R|| a |\r\n") != NULL);
    assert(strstr(out, "R|| b |\r\n") != NULL);
    assert(tui_transcript_commit_count(h->t) == 1);

    /* the fence's own lines follow the table, in the scrollback */
    h_send(h, tui_msg_stream_delta(0, "code\n```\n", 9));
    h_flush(h);
    out = h_read(h);
    const char *table = strstr(out, "R|| a |");
    const char *fence = strstr(out, "R|```c");
    assert(table != NULL);
    assert(fence != NULL);
    assert(table < fence); /* the order the wire wrote */
    assert(count_substr(out, "R|| a |\r\n") == 1);

    h_free(h);
}

/* ------------------------------------------------------------------ */
/* Carriage return replaces the open row (TUI_STREAM_TERMINAL)         */
/* ------------------------------------------------------------------ */

#define CR_SEND(h, lit)                                     \
    h_send((h), tui_msg_stream_text(-1, (lit), strlen(lit), \
                                    TUI_STREAM_TERMINAL))
#define REWIND_UP(n) "\x1b[" #n "A\r\x1b[J"

/* Everything the runtime wrote after `mark` bytes of output. */
static const char *h_after(H *h, size_t mark)
{
    return h_read(h) + mark;
}

/* Frames inside one message collapse in staging: nothing but the last
 * frame is ever written, and no rewind is needed. */
static void test_cr_replaces_within_one_batch(void)
{
    TuiStreamSpec streams[1] = { { "content" } };
    H *h = h_new(streams, NULL, 1);
    assert(h);

    CR_SEND(h, "10%\r50%\r100%\n");
    h_flush(h);
    const char *out = h_read(h);
    assert(strstr(out, "100%\r\n") != NULL);
    assert(strstr(out, "10%") == NULL || strstr(out, "10%") > strstr(out, "100%"));
    assert(strstr(out, "50%") == NULL);
    assert(strstr(out, "\x1b[J") == NULL); /* staged only: no screen rewind */
    assert(h->rt->term.inline_partial_open == 0);
    assert(tui_transcript_commit_count(h->t) == 1);

    h_free(h);
}

/* A frame already committed (an earlier flush) is rewound on the screen:
 * up its one row, to column 0, clear, then the new frame — in the same
 * write that carries it. The open row's column count restarts. */
static void test_cr_replaces_row_open_from_earlier_batch(void)
{
    TuiStreamSpec streams[1] = { { "content" } };
    H *h = h_new(streams, NULL, 1);
    assert(h);

    CR_SEND(h, "10%");
    h_flush(h);
    assert(h->rt->term.inline_partial_open == 1);
    assert(h->rt->term.inline_partial_cols == 3);
    size_t mark = strlen(h_read(h));

    CR_SEND(h, "\r50%");
    h_flush(h);
    const char *out = h_after(h, mark);
    assert(strstr(out, REWIND_UP(1) "50%") != NULL);
    assert(h->rt->term.inline_partial_open == 1);
    assert(h->rt->term.inline_partial_cols == 3);

    /* a SHORTER frame: the row is replaced, the old tail does not stay */
    mark = strlen(h_read(h));
    CR_SEND(h, "\r7%");
    h_flush(h);
    out = h_after(h, mark);
    assert(strstr(out, REWIND_UP(1) "7%") != NULL);
    assert(h->rt->term.inline_partial_cols == 2);

    /* and the row still ends normally */
    mark = strlen(h_read(h));
    CR_SEND(h, "\r100%\n");
    h_flush(h);
    out = h_after(h, mark);
    assert(strstr(out, REWIND_UP(1) "100%\r\n") != NULL);
    assert(h->rt->term.inline_partial_open == 0);

    h_free(h);
}

/* A CR alone changes nothing on screen, in the transcript or in the
 * runtime: the row keeps showing its last frame until something prints. */
static void test_cr_alone_keeps_the_last_frame(void)
{
    TuiStreamSpec streams[1] = { { "content" } };
    H *h = h_new(streams, NULL, 1);
    assert(h);

    CR_SEND(h, "50%");
    h_flush(h);
    unsigned long commits = tui_transcript_commit_count(h->t);
    size_t mark = strlen(h_read(h));

    CR_SEND(h, "\r");
    h_flush(h);
    assert(tui_transcript_commit_count(h->t) == commits); /* nothing to write */
    assert(strlen(h_read(h)) == mark);
    assert(h->rt->term.inline_partial_open == 1);
    assert(h->rt->term.inline_partial_cols == 3);

    /* the next frame performs the replace */
    CR_SEND(h, "60%\n");
    h_flush(h);
    assert(strstr(h_after(h, mark), REWIND_UP(1) "60%\r\n") != NULL);

    h_free(h);
}

/* CR LF is a line break and nothing else, also when the two arrive in
 * different messages: the frame stays, nothing is rewound. */
static void test_cr_lf_split_across_messages_is_a_break(void)
{
    TuiStreamSpec streams[1] = { { "content" } };
    H *h = h_new(streams, NULL, 1);
    assert(h);

    CR_SEND(h, "done\r");
    h_flush(h);
    size_t mark = strlen(h_read(h));
    CR_SEND(h, "\nnext\n");
    h_flush(h);
    const char *out = h_after(h, mark);
    assert(strstr(out, "\x1b[J") == NULL);
    assert(strstr(out, "next\r\n") != NULL);
    assert(strstr(h_read(h), "done") != NULL);

    h_free(h);
}

/* A row ended by stream end (or submit) while a CR is pending keeps its
 * last frame; the CR does not leak onto the next row. */
static void test_cr_pending_dies_with_the_row(void)
{
    TuiStreamSpec streams[1] = { { "content" } };
    H *h = h_new(streams, NULL, 1);
    assert(h);

    CR_SEND(h, "50%\r");
    h_send(h, tui_msg_stream_end(-1));
    h_flush(h);
    assert(strstr(h_read(h), "50%") != NULL);
    size_t mark = strlen(h_read(h));

    CR_SEND(h, "next\n");
    h_flush(h);
    const char *out = h_after(h, mark);
    assert(strstr(out, "\x1b[J") == NULL);
    assert(strstr(out, "next\r\n") != NULL);

    h_free(h);
}

/* SGR is state, not content: the attributes of a replaced frame survive
 * it, and attributes set between the CR and the first glyph stay. */
static void test_cr_keeps_sgr_of_the_replaced_frame(void)
{
    TuiStreamSpec streams[1] = { { "content" } };
    H *h = h_new(streams, NULL, 1);
    assert(h);

    CR_SEND(h, "\x1b[32m50%\r100%\n");
    h_flush(h);
    const char *out = h_read(h);
    const char *sgr = strstr(out, "\x1b[32m");
    const char *frame = strstr(out, "100%");
    assert(sgr && frame && sgr < frame);
    assert(strstr(out, "50%") == NULL);
    /* and the write closes at default, inside the row */
    assert(strstr(out, "100%\x1b[0m\r\n") != NULL);

    size_t mark = strlen(h_read(h));
    CR_SEND(h, "x\r\x1b[1;31my\n");
    h_flush(h);
    out = h_after(h, mark);
    sgr = strstr(out, "\x1b[1;31m");
    frame = strstr(out, "y");
    assert(sgr && frame && sgr < frame);
    assert(strchr(out, 'x') == NULL);

    h_free(h);
}

/* An open row that soft-wrapped is rewound across all of its rows. */
static void test_cr_replace_rewinds_a_wrapped_row(void)
{
    TuiStreamSpec streams[1] = { { "content" } };
    H *h = h_new(streams, NULL, 1); /* width 60 */
    assert(h);

    char run[131];
    memset(run, 'w', 130); /* 130 cols: three physical rows (60+60+10) */
    h_send(h, tui_msg_stream_text(-1, run, 130, TUI_STREAM_TERMINAL));
    h_flush(h);
    assert(h->rt->term.inline_partial_cols == 130);
    size_t mark = strlen(h_read(h));

    CR_SEND(h, "\rshort");
    h_flush(h);
    assert(strstr(h_after(h, mark), REWIND_UP(3) "short") != NULL);
    assert(h->rt->term.inline_partial_cols == 5);

    h_free(h);
}

/* A last glyph that exactly filled a row still counts ONE row: the
 * pending wrap made the frame's \r\n land on the row after it. */
static void test_cr_replace_rewinds_an_exactly_full_row(void)
{
    TuiStreamSpec streams[1] = { { "content" } };
    H *h = h_new(streams, NULL, 1); /* width 60 */
    assert(h);

    char run[61];
    memset(run, 'f', 60);
    h_send(h, tui_msg_stream_text(-1, run, 60, TUI_STREAM_TERMINAL));
    h_flush(h);
    size_t mark = strlen(h_read(h));

    CR_SEND(h, "\rg");
    h_flush(h);
    assert(strstr(h_after(h, mark), REWIND_UP(1) "g") != NULL);

    h_free(h);
}

/* A CR on a row with nothing on it has nothing to replace. */
static void test_cr_on_an_empty_row_is_a_noop(void)
{
    TuiStreamSpec streams[1] = { { "content" } };
    H *h = h_new(streams, NULL, 1);
    assert(h);

    CR_SEND(h, "\rabc\n");
    h_flush(h);
    const char *out = h_read(h);
    assert(strstr(out, "abc\r\n") != NULL);
    assert(strstr(out, "\x1b[J") == NULL);

    h_free(h);
}

/* A tab prints too: it is a first byte on the row that replaces it, and
 * its stop is measured from column 0 of the new frame. */
static void test_cr_then_tab_replaces(void)
{
    TuiStreamSpec streams[1] = { { "content" } };
    H *h = h_new(streams, NULL, 1);
    assert(h);

    CR_SEND(h, "old frame\r\tx\n");
    h_flush(h);
    const char *out = h_read(h);
    assert(strstr(out, "old frame") == NULL);
    assert(strstr(out, "        x\r\n") != NULL); /* 8 spaces, then x */

    h_free(h);
}

/* Rows that ended before the CR are never touched: only the open row is
 * replaced, wherever in the batch it began. */
static void test_cr_replaces_only_the_open_row(void)
{
    TuiStreamSpec streams[1] = { { "content" } };
    H *h = h_new(streams, NULL, 1);
    assert(h);

    CR_SEND(h, "a\nb\rc\n");
    h_flush(h);
    const char *out = h_read(h);
    assert(strstr(out, "a\r\nc\r\n") != NULL);
    assert(strchr(out, 'b') == NULL);
    assert(strstr(out, "\x1b[J") == NULL);

    /* a row open from an earlier batch that a LATER row's CR must not
     * rewind: the batch ended the carried row with its own LF first */
    CR_SEND(h, "carried");
    h_flush(h);
    size_t mark = strlen(h_read(h));
    CR_SEND(h, " tail\nnext\rreplaced\n");
    h_flush(h);
    out = h_after(h, mark);
    assert(strstr(out, "\x1b[J") == NULL);
    assert(strstr(out, "replaced\r\n") != NULL);
    assert(strstr(out, "next") == NULL);
    assert(strstr(out, "tail\r\n") != NULL);

    h_free(h);
}

/* The default reading of a bare CR is unchanged: a row break. */
static void test_plain_text_cr_still_breaks_rows(void)
{
    TuiStreamSpec streams[1] = { { "content" } };
    H *h = h_new(streams, NULL, 1);
    assert(h);

    h_send(h, tui_msg_stream_text(-1, "10%\r50%\r100%\n", 13, TUI_STREAM_LINES));
    h_flush(h);
    assert(strstr(h_read(h), "10%\r\n50%\r\n100%\r\n") != NULL);

    h_free(h);
}

/* The pending CR is the ROW's state: a later message without the flag
 * that prints on that row still replaces the frame it marked. */
static void test_cr_pending_is_row_state_not_message_state(void)
{
    TuiStreamSpec streams[1] = { { "content" } };
    H *h = h_new(streams, NULL, 1);
    assert(h);

    CR_SEND(h, "50%\r");
    h_flush(h);
    size_t mark = strlen(h_read(h));
    h_send(h, tui_msg_stream_text(-1, "done\n", 5, TUI_STREAM_LINES));
    h_flush(h);
    assert(strstr(h_after(h, mark), REWIND_UP(1) "done\r\n") != NULL);

    h_free(h);
}

/* Clear orphans the open row: the next write starts below it and must
 * not rewind into the old chat, whatever was pending. */
static void test_cr_state_does_not_survive_clear(void)
{
    TuiStreamSpec streams[1] = { { "content" } };
    H *h = h_new(streams, NULL, 1);
    assert(h);

    CR_SEND(h, "50%\r");
    h_flush(h);
    h_send(h, tui_msg_transcript_clear());
    h_flush(h);
    size_t mark = strlen(h_read(h));
    CR_SEND(h, "fresh\n");
    h_flush(h);
    const char *out = h_after(h, mark);
    assert(strstr(out, "\x1b[J") == NULL);
    assert(strstr(out, "fresh\r\n") != NULL);

    h_free(h);
}

/* The IMAGE gate: bytes held behind a deferred unit replay in order, and
 * the CR reading travels with them. */
static void test_cr_replace_through_the_image_gate(void)
{
    TuiStreamSpec streams[1] = { { "content" } };
    const TuiClassifier *classifiers[1] = { &image_cls };
    g_measure_enabled = 1;
    H *h = h_new(streams, classifiers, 1);
    g_measure_enabled = 0;
    assert(h);

    h_probe_outstanding(h);
    h_send(h, tui_msg_stream_image(0, "!img a:b", 8));
    CR_SEND(h, "10%\r50%\r100%\n");
    h_flush(h);
    assert(tui_transcript_commit_gated(h->t) == 1);

    h_profile_kitty(h);
    h_flush(h);
    const char *out = h_read(h);
    const char *img = strstr(out, "\x1b_Ga=T,f=100");
    const char *frame = strstr(out, "100%\r\n");
    assert(img && frame && frame > img);
    assert(strstr(out, "50%") == NULL);

    h_free(h);
}

/* Memory: a long run of frames in one message leaves one frame in
 * staging, not the run. */
static void test_cr_many_frames_collapse_in_staging(void)
{
    TuiStreamSpec streams[1] = { { "content" } };
    H *h = h_new(streams, NULL, 1);
    assert(h);

    DynamicBuffer *frames = dynamic_buffer_create(4096);
    assert(frames);
    char one[32];
    for (int i = 0; i < 2000; i++) {
        int n = snprintf(one, sizeof(one), "\r%3d%%", i % 100);
        dynamic_buffer_append(frames, one, (size_t)n);
    }
    dynamic_buffer_append(frames, "\n", 1);
    h_send(h, tui_msg_stream_text(-1, frames->data, frames->len,
                                  TUI_STREAM_TERMINAL));
    h_flush(h);
    assert(strlen(h_read(h)) < 200); /* the last frame and chrome, not 2000 */
    assert(strstr(h_read(h), " 99%\r\n") != NULL);

    dynamic_buffer_destroy(frames);
    h_free(h);
}

/* The runtime half on its own: a replace with no open row is an ordinary
 * write, and with one it rewinds exactly the open row. */
static void test_runtime_replace_needs_an_open_row(void)
{
    TuiStreamSpec streams[1] = { { "content" } };
    H *h = h_new(streams, NULL, 1);
    assert(h);

    tui_runtime_transcript_write(h->rt, "plain\r\n", 7,
                                 1);
    assert(strstr(h_read(h), "\x1b[J") == NULL);
    assert(strstr(h_read(h), "plain\r\n") != NULL);

    tui_runtime_transcript_write(h->rt, "open", 4, 0);
    assert(h->rt->term.inline_partial_open == 1);
    size_t mark = strlen(h_read(h));
    tui_runtime_transcript_write(h->rt, "new", 3,
                                 1);
    assert(strstr(h_after(h, mark), REWIND_UP(1) "new") != NULL);
    assert(h->rt->term.inline_partial_cols == 3);

    h_free(h);
}

/* ------------------------------------------------------------------ */
/* UTF-8 chunk independence                                            */
/* ------------------------------------------------------------------ */

/* A message boundary is wherever the read landed, so the byte path — not
 * the app — owns character boundaries: a tail cut off by the end of a
 * message is carried to the next one, and an ill-formed byte is U+FFFD
 * rather than something that swallows its neighbour. */

#define TEXT_SEND(h, lit) \
    h_send((h), tui_msg_stream_text(-1, (lit), strlen(lit), TUI_STREAM_LINES))
#define FFFD "\xef\xbf\xbd"

/* The lead byte is held, not printed and not lost: the next message's
 * continuation closes the character. */
static void test_utf8_split_tail_completes(void)
{
    TuiStreamSpec streams[1] = { { "content" } };
    H *h = h_new(streams, NULL, 1);
    assert(h);

    TEXT_SEND(h, "ab\xc3");
    h_flush(h);
    assert(strstr(h_read(h), "\xc3") == NULL); /* half a character */
    assert(strstr(h_read(h), FFFD) == NULL);   /* ... is not an error yet */

    TEXT_SEND(h, "\xa9z\n");
    h_flush(h);
    assert(strstr(h_read(h), "\xc3\xa9z\r\n") != NULL);

    h_free(h);
}

/* A three-byte character, one byte per message: no lone lead byte ever
 * reaches the terminal. */
static void test_utf8_byte_at_a_time(void)
{
    TuiStreamSpec streams[1] = { { "content" } };
    H *h = h_new(streams, NULL, 1);
    assert(h);

    const char text[] = "h\xc3\xa9llo \xe2\x82\xac\n";
    for (size_t i = 0; i < strlen(text); i++) {
        char one[2] = { text[i], '\0' };
        h_send(h, tui_msg_stream_text(-1, one, 1, TUI_STREAM_LINES));
        h_flush(h);
    }
    const char *out = h_read(h);
    assert(strstr(out, FFFD) == NULL);
    assert(strstr(out, "\xc3\xa9") != NULL);
    assert(strstr(out, "\xe2\x82\xac") != NULL);
    /* every lead byte that appears is part of a whole sequence */
    assert(count_substr(out, "\xc3") == count_substr(out, "\xc3\xa9"));
    assert(count_substr(out, "\xe2") == count_substr(out, "\xe2\x82\xac"));

    h_free(h);
}

/* A lead byte followed by a non-continuation is not a character, and it
 * must not eat the byte after it (the old walker's swallow). */
static void test_utf8_bad_lead_does_not_swallow(void)
{
    TuiStreamSpec streams[1] = { { "content" } };
    H *h = h_new(streams, NULL, 1);
    assert(h);

    TEXT_SEND(h, "\xc3"
                 "a\n");
    h_flush(h);
    assert(strstr(h_read(h), FFFD "a\r\n") != NULL);

    h_free(h);
}

/* One replacement per maximal subpart: a sequence that breaks part way
 * replaces only the bytes it had, and the byte that broke it is read as
 * itself. */
static void test_utf8_maximal_subpart_replacement(void)
{
    TuiStreamSpec streams[1] = { { "content" } };
    H *h = h_new(streams, NULL, 1);
    assert(h);

    /* three-byte lead, two bytes valid, then ASCII */
    TEXT_SEND(h, "\xe2\x82"
                 "a\n");
    h_flush(h);
    assert(strstr(h_read(h), FFFD "a\r\n") != NULL);

    /* overlong start (C0) and a bare continuation byte: one each */
    size_t mark = strlen(h_read(h));
    TEXT_SEND(h, "\xc0\xaf\n");
    h_flush(h);
    assert(count_substr(h_after(h, mark), FFFD) == 2);

    /* a surrogate (ED A0) is not a character either: the lead stands
     * alone, so each of the three bytes is its own replacement */
    mark = strlen(h_read(h));
    TEXT_SEND(h, "\xed\xa0\x80\n");
    h_flush(h);
    assert(count_substr(h_after(h, mark), FFFD) == 3);

    /* past U+10FFFF (F4 90) is the same story */
    mark = strlen(h_read(h));
    TEXT_SEND(h, "\xf4\x90\x80\x80\n");
    h_flush(h);
    assert(count_substr(h_after(h, mark), FFFD) == 4);

    h_free(h);
}

/* A character cannot outlive its row: a tail still held when the row
 * breaks prints U+FFFD, and the row ends normally. */
static void test_utf8_truncated_tail_ends_the_row(void)
{
    TuiStreamSpec streams[1] = { { "content" } };
    H *h = h_new(streams, NULL, 1);
    assert(h);

    TEXT_SEND(h, "ab\xc3");
    TEXT_SEND(h, "\n");
    h_flush(h);
    assert(strstr(h_read(h), "ab" FFFD "\r\n") != NULL);

    h_free(h);
}

/* ... and clear() drops it instead: nothing on that screen is kept. */
static void test_utf8_carry_does_not_survive_clear(void)
{
    TuiStreamSpec streams[1] = { { "content" } };
    H *h = h_new(streams, NULL, 1);
    assert(h);

    TEXT_SEND(h, "ab\xc3");
    h_flush(h);
    h_send(h, tui_msg_transcript_clear());
    h_flush(h);
    size_t mark = strlen(h_read(h));
    TEXT_SEND(h, "z\n");
    h_flush(h);
    assert(strstr(h_after(h, mark), FFFD) == NULL);
    assert(strstr(h_after(h, mark), "z\r\n") != NULL);

    h_free(h);
}

/* The property the whole thing exists for: where the caller cut its bytes
 * cannot change what the transcript commits. Every two-way split of a
 * mixed ASCII/2/3/4-byte line stages the same bytes as the whole. */
static void test_utf8_chunking_is_byte_independent(void)
{
    TuiStreamSpec streams[1] = { { "content" } };
    const char whole[] = "h\xc3\xa9llo \xe2\x82\xac \xf0\x9f\x98\x80 ok\n";
    size_t n = strlen(whole);

    H *ref = h_new(streams, NULL, 1);
    assert(ref);
    h_send(ref, tui_msg_stream_text(-1, whole, n, TUI_STREAM_LINES));
    h_flush(ref);
    char *want = strdup(h_read(ref));
    assert(want);
    h_free(ref);

    for (size_t cut = 1; cut < n; cut++) {
        H *h = h_new(streams, NULL, 1);
        assert(h);
        /* no flush between: one commit sees the whole line, however it
         * was chopped */
        h_send(h, tui_msg_stream_text(-1, whole, cut, TUI_STREAM_LINES));
        h_send(h, tui_msg_stream_text(-1, whole + cut, n - cut, TUI_STREAM_LINES));
        h_flush(h);
        assert(strcmp(h_read(h), want) == 0);
        h_free(h);
    }

    free(want);
}

/* The replacing glyph of a CR frame may itself arrive in two halves: the
 * replace fires when the character is whole, not when its lead byte is. */
static void test_utf8_cr_replace_across_a_split_glyph(void)
{
    TuiStreamSpec streams[1] = { { "content" } };
    H *h = h_new(streams, NULL, 1);
    assert(h);

    CR_SEND(h, "10%");
    h_flush(h);
    CR_SEND(h, "\r\xc3");
    h_flush(h);
    /* nothing printed yet: the row still shows its last frame */
    assert(h->rt->term.inline_partial_open == 1);
    assert(h->rt->term.inline_partial_cols == 3);

    size_t mark = strlen(h_read(h));
    CR_SEND(h, "\xa9");
    h_flush(h);
    assert(strstr(h_after(h, mark), REWIND_UP(1) "\xc3\xa9") != NULL);
    assert(h->rt->term.inline_partial_cols == 1);

    h_free(h);
}

/* Through the IMAGE gate the bytes replay in order, so a character split
 * across two held units completes exactly as it would live. */
static void test_utf8_carry_through_the_image_gate(void)
{
    TuiStreamSpec streams[1] = { { "content" } };
    const TuiClassifier *classifiers[1] = { &image_cls };
    g_measure_enabled = 1;
    H *h = h_new(streams, classifiers, 1);
    g_measure_enabled = 0;
    assert(h);

    h_probe_outstanding(h);
    h_send(h, tui_msg_stream_image(0, "!img a:b", 8));
    TEXT_SEND(h, "ab\xc3");
    TEXT_SEND(h, "\xa9z\n");
    h_flush(h);
    assert(strstr(h_read(h), "ab\xc3\xa9z") == NULL); /* held */

    h_profile_kitty(h);
    h_flush(h);
    const char *out = h_read(h);
    const char *img = strstr(out, "\x1b_Ga=T,f=100");
    const char *line = strstr(out, "ab\xc3\xa9z\r\n");
    assert(img && line && line > img);

    h_free(h);
}

/* ------------------------------------------------------------------ */
/* SGR containment                                                     */
/* ------------------------------------------------------------------ */

/* A stream that leaves a colour open must not colour what comes after
 * it: every committed write ends in the terminal's default state. */
static void test_sgr_write_ends_in_default_state(void)
{
    TuiStreamSpec streams[1] = { { "content" } };
    H *h = h_new(streams, NULL, 1);
    assert(h);

    TEXT_SEND(h, "\x1b[31mred\n");
    h_flush(h);
    const char *out = h_read(h);
    assert(strstr(out, "\x1b[31mred\x1b[0m\r\n") != NULL);

    /* a stream that resets itself needs no help from nacre */
    size_t mark = strlen(out);
    TEXT_SEND(h, "\x1b[32mgreen\x1b[0m\n");
    h_flush(h);
    out = h_after(h, mark);
    assert(strstr(out, "\x1b[32mgreen\x1b[0m\r\n") != NULL);
    assert(strstr(out, "\x1b[0m\x1b[0m") == NULL);

    h_free(h);
}

/* Extending an open row restates the state the row is drawn in — the
 * write that started it ended at default, so without this the colour
 * would stop at the batch boundary. */
static void test_sgr_extend_restates_the_state(void)
{
    TuiStreamSpec streams[1] = { { "content" } };
    H *h = h_new(streams, NULL, 1);
    assert(h);

    TEXT_SEND(h, "\x1b[31mred");
    h_flush(h);
    assert(h->rt->term.inline_partial_open == 1);
    assert(strstr(h_read(h), "\x1b[31mred\x1b[0m") != NULL);

    size_t mark = strlen(h_read(h));
    TEXT_SEND(h, "der\n");
    h_flush(h);
    assert(strstr(h_after(h, mark), "\x1b[31mder\x1b[0m\r\n") != NULL);

    h_free(h);
}

/* The attribute state is stream state, not row state: a colour set on one
 * line applies to the next, as on a terminal — and the restatement makes
 * that true across the write boundary. */
static void test_sgr_state_carries_across_rows(void)
{
    TuiStreamSpec streams[1] = { { "content" } };
    H *h = h_new(streams, NULL, 1);
    assert(h);

    TEXT_SEND(h, "\x1b[31mone\n");
    h_flush(h);
    assert(h->rt->term.inline_partial_open == 0); /* the row ENDED; the colour did not */
    assert(strstr(h_read(h), "\x1b[31mone\x1b[0m\r\n") != NULL);
    size_t mark = strlen(h_read(h));
    TEXT_SEND(h, "two\n");
    h_flush(h);
    assert(strstr(h_after(h, mark), "\x1b[31mtwo\x1b[0m\r\n") != NULL);

    /* and a reset in the stream ends it */
    mark = strlen(h_read(h));
    TEXT_SEND(h, "\x1b[0mthree\n");
    h_flush(h);
    assert(strstr(h_after(h, mark), "\x1b[0mthree\r\n") != NULL);
    mark = strlen(h_read(h));
    TEXT_SEND(h, "four\n");
    h_flush(h);
    const char *out = h_after(h, mark);
    assert(strstr(out, "four\r\n") != NULL);
    assert(strstr(out, "\x1b[31m") == NULL);
    assert(strstr(out, "\x1b[0m") == NULL);

    h_free(h);
}

/* A replace draws the new frame in the state the CR left: the frame that
 * went away took its glyphs, not its attributes. */
static void test_sgr_cr_replace_replays_the_state_at_the_cr(void)
{
    TuiStreamSpec streams[1] = { { "content" } };
    H *h = h_new(streams, NULL, 1);
    assert(h);

    /* within one batch: the frame's SGR is replayed where it stood */
    CR_SEND(h, "\x1b[32m10%\r50%\n");
    h_flush(h);
    assert(strstr(h_read(h), "\x1b[32m50%\x1b[0m\r\n") != NULL);
    assert(strstr(h_read(h), "10%") == NULL);

    /* across batches: the rewind carries the replay too */
    size_t mark = strlen(h_read(h));
    CR_SEND(h, "\x1b[1m77%\r88%");
    h_flush(h);
    mark = strlen(h_read(h));
    CR_SEND(h, "\r99%\n");
    h_flush(h);
    const char *out = h_after(h, mark);
    /* the whole state at the CR, in order, where the frame starts */
    assert(strstr(out, REWIND_UP(1) "\x1b[32m\x1b[1m99%") != NULL);
    assert(strstr(out, "77%") == NULL);
    assert(strstr(out, "88%") == NULL);

    h_free(h);
}

/* clear() starts the new chat at default: nothing from the old one is
 * restated into it. */
static void test_sgr_state_does_not_survive_clear(void)
{
    TuiStreamSpec streams[1] = { { "content" } };
    H *h = h_new(streams, NULL, 1);
    assert(h);

    TEXT_SEND(h, "\x1b[35mmagenta\n");
    h_flush(h);
    h_send(h, tui_msg_transcript_clear());
    h_flush(h);
    size_t mark = strlen(h_read(h));
    TEXT_SEND(h, "fresh\n");
    h_flush(h);
    assert(strstr(h_after(h, mark), "\x1b[35m") == NULL);

    h_free(h);
}

int main(void)
{
    printf("test_stream: streaming transcript component\n");
    RUN_TEST(test_default_blank_line_flow);
    RUN_TEST(test_coalescing_one_write_per_batch);
    RUN_TEST(test_commit_batch_is_one_delivery);
    RUN_TEST(test_fake_classifier_drives_component);
    RUN_TEST(test_byte_batch_extends_partial_row);
    RUN_TEST(test_unlabeled_fence_streams_verbatim);
    RUN_TEST(test_labeled_fence_line_granular);
    RUN_TEST(test_table_block_holds_to_finalize);
    RUN_TEST(test_container_open_finalizes_live_block);
    RUN_TEST(test_reclassify_splits_live_block);
    RUN_TEST(test_tall_table_windows_to_tail);
    RUN_TEST(test_full_width_live_row_has_no_phantom);
    RUN_TEST(test_multi_stream_global_order);
    RUN_TEST(test_block_stream_id);
    RUN_TEST(test_live_attr_styles_provisional_rows);
    RUN_TEST(test_live_attr_does_not_add_rows);
    RUN_TEST(test_live_attr_resets_at_exact_width_wrap);
    RUN_TEST(test_submit_finalizes_without_echo);
    RUN_TEST(test_clear_resets_and_emits_nothing);
    RUN_TEST(test_trim_after_commit);
    RUN_TEST(test_sink_tabs_wide_pad_attrs);
    RUN_TEST(test_sink_attr_colors_are_tier_aware);
    RUN_TEST(test_resize_live_relayout);
    RUN_TEST(test_split_escape_sequence_passthrough);
    RUN_TEST(test_no_bare_lf_anywhere);
    RUN_TEST(test_non_image_never_gated);
    RUN_TEST(test_image_without_measure_is_ungated);
    RUN_TEST(test_image_defer_resolves_when_no_probe_declared);
    RUN_TEST(test_image_kitty_golden_bytes);
    RUN_TEST(test_image_iterm2_golden_bytes);
    RUN_TEST(test_image_sixel_golden_bytes);
    RUN_TEST(test_image_sixel_reserves_no_row);
    RUN_TEST(test_image_iterm2_reserves_no_row);
    RUN_TEST(test_image_row_reservation_bounds_the_next_unit);
    RUN_TEST(test_image_defers_until_profile_resolves);
    RUN_TEST(test_image_measure_refusal_degrades_to_render_block);
    RUN_TEST(test_image_ids_are_monotonic_across_clear);
    RUN_TEST(test_image_large_payload_is_chunked);
    RUN_TEST(test_continues_extends_a_live_image_block);
    RUN_TEST(test_stream_image_unit_finalizes_pending_text);
    RUN_TEST(test_stream_image_unit_defers_until_profile_resolves);
    RUN_TEST(test_stream_image_unit_without_measure_degrades);
    RUN_TEST(test_committed_line_is_not_width_wrapped);
    RUN_TEST(test_committed_byte_run_is_not_width_wrapped);
    RUN_TEST(test_partial_row_wrapped_extends_at_column);
    RUN_TEST(test_partial_row_exact_wrap_extends_on_row);
    RUN_TEST(test_cr_replaces_within_one_batch);
    RUN_TEST(test_cr_replaces_row_open_from_earlier_batch);
    RUN_TEST(test_cr_alone_keeps_the_last_frame);
    RUN_TEST(test_cr_lf_split_across_messages_is_a_break);
    RUN_TEST(test_cr_pending_dies_with_the_row);
    RUN_TEST(test_cr_keeps_sgr_of_the_replaced_frame);
    RUN_TEST(test_cr_replace_rewinds_a_wrapped_row);
    RUN_TEST(test_cr_replace_rewinds_an_exactly_full_row);
    RUN_TEST(test_cr_on_an_empty_row_is_a_noop);
    RUN_TEST(test_cr_then_tab_replaces);
    RUN_TEST(test_cr_replaces_only_the_open_row);
    RUN_TEST(test_plain_text_cr_still_breaks_rows);
    RUN_TEST(test_cr_pending_is_row_state_not_message_state);
    RUN_TEST(test_cr_state_does_not_survive_clear);
    RUN_TEST(test_cr_replace_through_the_image_gate);
    RUN_TEST(test_cr_many_frames_collapse_in_staging);
    RUN_TEST(test_runtime_replace_needs_an_open_row);
    RUN_TEST(test_utf8_split_tail_completes);
    RUN_TEST(test_utf8_byte_at_a_time);
    RUN_TEST(test_utf8_bad_lead_does_not_swallow);
    RUN_TEST(test_utf8_maximal_subpart_replacement);
    RUN_TEST(test_utf8_truncated_tail_ends_the_row);
    RUN_TEST(test_utf8_carry_does_not_survive_clear);
    RUN_TEST(test_utf8_chunking_is_byte_independent);
    RUN_TEST(test_utf8_cr_replace_across_a_split_glyph);
    RUN_TEST(test_utf8_carry_through_the_image_gate);
    RUN_TEST(test_sgr_write_ends_in_default_state);
    RUN_TEST(test_sgr_extend_restates_the_state);
    RUN_TEST(test_sgr_state_carries_across_rows);
    RUN_TEST(test_sgr_cr_replace_replays_the_state_at_the_cr);
    RUN_TEST(test_sgr_state_does_not_survive_clear);
    printf("test_stream: %d/%d passed\n", tests_passed, tests_run);
    return tests_passed == tests_run ? 0 : 1;
}
