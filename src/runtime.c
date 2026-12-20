/* runtime.c - Runtime and event loop implementation */

#include <nacre/ansi_sequences.h>
#include <nacre/runtime.h>
#include <nacre/unicode.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "stream_internal.h"
#include "reconcile.h"
#include "terminal_profile_internal.h"
#include "width_internal.h"

#ifndef _WIN32
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>
#else
#include <io.h>
#include <windows.h>
#include <winsock2.h>
#include <ws2tcpip.h>
#endif

#define STDIN_READ_BUF_SIZE 256
#define MAX_MSGS_PER_FRAME  STDIN_READ_BUF_SIZE /* one msg per byte worst case */
#define QUEUE_INITIAL_CAP   16

/* --- Signal handling (Unix only) --- */
#ifndef _WIN32
static volatile sig_atomic_t s_sigwinch_received = 0;
static volatile sig_atomic_t s_sigint_received = 0;
static TuiRuntime *s_active_runtime = NULL;

static void runtime_sigwinch_handler(int sig)
{
    (void)sig;
    s_sigwinch_received = 1;
}

static void runtime_sigint_handler(int sig)
{
    (void)sig;
    s_sigint_received = 1;
}
#endif

/* --- Raw mode helpers (Unix only) --- */
#ifndef _WIN32
static int runtime_enable_raw_mode(TuiRuntime *rt)
{
    if (rt->raw_mode_active)
        return 0;

    if (tcgetattr(STDIN_FILENO, &rt->orig_termios) < 0)
        return -1;

    struct termios raw = rt->orig_termios;
    raw.c_iflag &= ~(BRKINT | ICRNL | INPCK | ISTRIP | IXON);
    raw.c_oflag &= ~(OPOST);
    raw.c_cflag |= (CS8);
    raw.c_lflag &= ~(ECHO | ICANON | IEXTEN | ISIG);
    raw.c_cc[VMIN] = 0;
    raw.c_cc[VTIME] = 1;

    if (tcsetattr(STDIN_FILENO, TCSAFLUSH, &raw) < 0)
        return -1;

    rt->raw_mode_active = 1;
    return 0;
}

static void runtime_disable_raw_mode(TuiRuntime *rt)
{
    if (rt->raw_mode_active) {
        tcsetattr(STDIN_FILENO, TCSAFLUSH, &rt->orig_termios);
        rt->raw_mode_active = 0;
    }
}
#endif

/* --- Terminal size helper --- */
#ifndef _WIN32
static void runtime_update_size(TuiRuntime *rt)
{
    struct winsize ws;
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0) {
        if (ws.ws_col > 0)
            rt->term_width = ws.ws_col;
        if (ws.ws_row > 0)
            rt->term_height = ws.ws_row;
    }
}
#endif

/* --- atexit cleanup --- */
static void runtime_atexit_cleanup(void)
{
#ifndef _WIN32
    if (s_active_runtime && s_active_runtime->started) {
        tui_runtime_stop(s_active_runtime);
        runtime_disable_raw_mode(s_active_runtime);
    }
#endif
}

/* --- Windows helpers --- */
#ifdef _WIN32

/* Reader thread for stdin. ReadFile on a console input handle blocks
 * until key events arrive, even though WaitForMultipleObjects signals
 * the handle for non-key events (focus, resize, mode changes). This
 * starves other wait handles (e.g. the socket event). The thread does
 * blocking ReadFile in the background and signals stdin_event when
 * data is available. The main loop waits on stdin_event instead.
 *
 * Flow: read → lock → copy to buffer → signal stdin_event → unlock →
 * wait on stdin_consumed (auto-reset) until main loop signals it →
 * loop. This ensures no data is lost between reads. */
static DWORD WINAPI stdin_reader_thread(LPVOID param)
{
    TuiRuntime *rt = (TuiRuntime *)param;
    HANDLE h_stdin = GetStdHandle(STD_INPUT_HANDLE);
    unsigned char buf[256];

    while (1) {
        DWORD bytes_read = 0;
        /* Teardown signals stdin_done before it cancels; a thread that
         * has not issued its first read yet must not issue one, or it
         * parks after the cancel has already come and gone. */
        if (WaitForSingleObject(rt->stdin_done, 0) == WAIT_OBJECT_0)
            break;
        BOOL ok = ReadFile(h_stdin, buf, sizeof(buf), &bytes_read, NULL);

        if (!ok || bytes_read == 0) {
            EnterCriticalSection(&rt->stdin_lock);
            rt->stdin_eof = 1;
            SetEvent(rt->stdin_event);
            LeaveCriticalSection(&rt->stdin_lock);
            break;
        }

        EnterCriticalSection(&rt->stdin_lock);
        size_t to_copy = bytes_read;
        if (to_copy > sizeof(rt->stdin_buf))
            to_copy = sizeof(rt->stdin_buf);
        memcpy(rt->stdin_buf, buf, to_copy);
        rt->stdin_buf_len = to_copy;
        SetEvent(rt->stdin_event);
        LeaveCriticalSection(&rt->stdin_lock);

        /* Wait for main loop to consume before reading more.
         * Also watch stdin_done for clean shutdown. */
        HANDLE wait_handles[2] = { rt->stdin_consumed, rt->stdin_done };
        DWORD wr = WaitForMultipleObjects(2, wait_handles, FALSE,
                                          INFINITE);
        if (wr == WAIT_OBJECT_0 + 1)
            break; /* stdin_done — exit thread */
        /* WAIT_OBJECT_0 = consumed, loop back to read */
    }
    return 0;
}

static int runtime_enable_raw_mode_win(TuiRuntime *rt)
{
    HANDLE h_in = GetStdHandle(STD_INPUT_HANDLE);
    DWORD mode;

    if (rt->raw_mode_active)
        return 0;

    if (GetConsoleMode(h_in, &mode)) {
        /* Real console — save and set VT input mode */
        rt->is_pty = 0;
        rt->orig_input_mode = mode;
        mode &= ~(ENABLE_ECHO_INPUT | ENABLE_LINE_INPUT |
                  ENABLE_PROCESSED_INPUT);
        mode |= ENABLE_VIRTUAL_TERMINAL_INPUT;
        SetConsoleMode(h_in, mode);

        /* Enable VT processing on output */
        HANDLE h_out = GetStdHandle(STD_OUTPUT_HANDLE);
        DWORD out_mode;
        if (GetConsoleMode(h_out, &out_mode)) {
            rt->orig_output_mode = out_mode;
            out_mode |= ENABLE_VIRTUAL_TERMINAL_PROCESSING;
            SetConsoleMode(h_out, out_mode);
        }
    } else {
        /* ConPTY/pipe — no console mode to set, bytes arrive raw */
        rt->is_pty = 1;
    }
    rt->raw_mode_active = 1;
    return 0;
}

static void runtime_disable_raw_mode_win(TuiRuntime *rt)
{
    if (!rt->raw_mode_active)
        return;
    rt->raw_mode_active = 0;
    if (!rt->is_pty) {
        HANDLE h_in = GetStdHandle(STD_INPUT_HANDLE);
        SetConsoleMode(h_in, rt->orig_input_mode);
        HANDLE h_out = GetStdHandle(STD_OUTPUT_HANDLE);
        SetConsoleMode(h_out, rt->orig_output_mode);
    }
}

static void runtime_update_size_win(TuiRuntime *rt)
{
    /* Try GetConsoleScreenBufferInfo first (real console) */
    HANDLE h_out = GetStdHandle(STD_OUTPUT_HANDLE);
    CONSOLE_SCREEN_BUFFER_INFO csbi;
    if (GetConsoleScreenBufferInfo(h_out, &csbi)) {
        rt->term_width = csbi.srWindow.Right - csbi.srWindow.Left + 1;
        rt->term_height = csbi.srWindow.Bottom - csbi.srWindow.Top + 1;
    } else {
        /* ConPTY/pipe — use environment variables */
        const char *cols = getenv("COLUMNS");
        const char *lines = getenv("LINES");
        if (cols)
            rt->term_width = atoi(cols);
        if (lines)
            rt->term_height = atoi(lines);
        if (rt->term_width <= 0)
            rt->term_width = 80;
        if (rt->term_height <= 0)
            rt->term_height = 24;
    }
}
#endif

/* Forward declaration */
static int execute_cmd(TuiRuntime *runtime, TuiCmd *cmd);

/* Monotonic milliseconds, for rate-limiting the periodic tick. */
static long long runtime_now_ms(void)
{
#ifndef _WIN32
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
        return 0;
    return (long long)ts.tv_sec * 1000LL + ts.tv_nsec / 1000000LL;
#else
    return (long long)GetTickCount64();
#endif
}

/* The probe's deadline as a wait cap: how long the event loop may
 * sleep before it owes the probe a verdict check. -1 = no cap (no
 * probe outstanding, or none armed — the host settles that one).
 *
 * nacre's own deadline, not a cadence: it ends with the probe, and it
 * must hold even when the app declares nothing timed — the loop blocks
 * indefinitely in that case, and a silent terminal must still reach
 * its verdict while it lives (the teardown path resolves a probe the
 * loop never got to). */
static int runtime_probe_wait_ms(TuiRuntime *runtime)
{
    if (runtime->probe_state != 2 || runtime->probe_deadline_ms <= 0)
        return -1;
    long long left = runtime->probe_deadline_ms - runtime_now_ms();
    return left > 0 ? (int)left : 0;
}

/* Dispatch on_tick when its OWN deadline has been reached.
 *
 * get_tick_timeout_ms names the app's next timed event as an ETA from
 * the moment it is asked; the loop turns that into the absolute time
 * `tick_at_ms` once per iteration. A wake for something else — a key,
 * an fd, the ESC deadline — arrives before the deadline and dispatches
 * nothing, and a wake after it still dispatches in that same
 * iteration. 0 is "due now" and is dispatched: never substituted with
 * a default interval, which would stretch the app's event into a
 * cadence it did not ask for and poll the loop at full speed until it
 * elapsed. -1 is "nothing armed" (block; no tick) — and with no
 * get_tick_timeout_ms installed there is never a tick at all: the
 * loop owns no cadence of its own, so a tick without a declared
 * deadline is never due.
 *
 * Returns 1 when the tick dispatched: the loop paints what it
 * dispatched, so the caller folds this into its batch's dirty flag. */
static int runtime_tick_due(TuiRuntime *runtime, long long tick_at_ms)
{
    if (!runtime->config.on_tick || tick_at_ms < 0)
        return 0;
    long long now = runtime_now_ms();
    if (now < tick_at_ms)
        return 0;
    runtime->config.on_tick(runtime->config.event_data);
    return 1;
}

/* ------------------------------------------------------------------ */
/* Paint: the emit/deliver transaction                                 */
/* ------------------------------------------------------------------ */

/* A PAINT is the runtime's unit of terminal work AND its unit of
 * delivery. Every public entry point that emits (flush, a transcript
 * write, a clear, start/stop) opens one; everything it emits is staged
 * in out_stage and pushed to the terminal by the OUTERMOST paint's
 * close, in ONE write. Nested paints — the commit pass's
 * transcript_write, its nested live repaint — join the enclosing paint
 * instead of delivering their own.
 *
 * Why this is not an optimization: under ConPTY the presentation
 * boundary IS the write boundary (each WriteFile is re-rendered and
 * presented as its own frame). A paint that delivers more than once
 * publishes every intermediate cursor position as a visible frame —
 * the caret hop between the prompt and the last committed row.
 *
 * Two properties, named separately because conflating them is how the
 * bug shipped:
 *   - geometry-atomic: erase + write + repaint share one baseline
 *     (tui_runtime_transcript_write, since 45843dd's family);
 *   - delivery-atomic: all of it leaves in one write (this section).
 *
 * The delivery goes through the fd, not the stdio buffer, whenever the
 * output is a terminal or pipe: a line-buffered stdio stream may split
 * one fwrite at a row terminator (and a payload larger than the stdio
 * buffer is written in buffer-sized chunks), which would re-create the
 * very boundaries this exists to remove. Seekable sinks (files, test
 * captures) keep the stdio path so the FILE's position stays truthful.
 * The write loop below is the residual: a short write is a second
 * delivery on the wire, unavoidable without an owned event loop. */

/* Push the paint's staged bytes to the output in one write. */
static void runtime_deliver(TuiRuntime *runtime);

/* Should this paint be bracketed in DECSET 2026? The terminal presents
 * everything between the markers as one frame, which is the only frame
 * boundary a terminal can be told: it cannot see where one write ends
 * (a large write reaches it in several reads). The markers are staged
 * in the same buffer as the paint, so nothing can come between them and
 * the bytes they enclose. */
static int runtime_sync_output(const TuiRuntime *runtime)
{
    switch (runtime->config.sync_output) {
    case TUI_SYNC_OUTPUT_OFF:
        return 0;
    case TUI_SYNC_OUTPUT_ON:
        return 1;
    default:
        return runtime->sync_env_hint || runtime->profile.sync_output;
    }
}

/* Append bytes to the open paint (or, when no paint is open, deliver
 * them immediately — a direct call from an embedding). */
static void runtime_emit(TuiRuntime *runtime, const char *bytes, size_t len)
{
    if (!runtime || !bytes || len == 0)
        return;

    if (!runtime->out_stage)
        runtime->out_stage = dynamic_buffer_create(len > 4096 ? len : 4096);

    if (runtime->out_stage) {
        if (dynamic_buffer_len(runtime->out_stage) == 0 &&
            runtime_sync_output(runtime)) {
            dynamic_buffer_append_str(runtime->out_stage, ANSI_SYNC_BEGIN);
            runtime->out_bracketed = 1;
        }
        dynamic_buffer_append(runtime->out_stage, bytes, len);
    } else /* out of memory: degrade to a direct write, never lose bytes */
        fwrite(bytes, 1, len, runtime->output);

    if (runtime->paint_depth == 0)
        runtime_deliver(runtime);
}

static void runtime_emit_str(TuiRuntime *runtime, const char *s)
{
    if (s)
        runtime_emit(runtime, s, strlen(s));
}

/* Open a paint. Nested paints are legal and normal (a commit pass). */
static void runtime_paint_begin(TuiRuntime *runtime)
{
    runtime->paint_depth++;
}

/* Close a paint. Only the outermost close delivers: this is the ONE
 * write of everything the paint staged. */
static void runtime_paint_end(TuiRuntime *runtime)
{
    if (runtime->paint_depth > 0)
        runtime->paint_depth--;
    if (runtime->paint_depth == 0)
        runtime_deliver(runtime);
}

/* The descriptor to deliver through, or -1 when the sink is not
 * terminal-like (or has no descriptor at all, as with fmemopen/memory
 * streams). A regular file keeps the stdio path: raw writes would move
 * the fd under the FILE and make ftell() lie about the position. */
static int runtime_delivery_fd(FILE *fp)
{
#ifdef _WIN32
    int fd = _fileno(fp);
#else
    int fd = fileno(fp);
#endif
    if (fd < 0)
        return -1;
#ifdef _WIN32
    struct _stat st;
    if (_fstat(fd, &st) != 0)
        return -1;
    if ((st.st_mode & _S_IFMT) == _S_IFREG)
        return -1;
#else
    struct stat st;
    if (fstat(fd, &st) != 0)
        return -1;
    if (S_ISREG(st.st_mode))
        return -1;
#endif
    return fd;
}

/* Is the output a terminal? */
static int runtime_output_is_tty(FILE *fp)
{
#ifdef _WIN32
    int fd = _fileno(fp);
    return fd >= 0 && _isatty(fd);
#else
    int fd = fileno(fp);
    return fd >= 0 && isatty(fd);
#endif
}

/* Write `len` bytes to `fd`, retrying on EINTR/short writes. */
static void runtime_write_fd(int fd, const char *bytes, size_t len)
{
    size_t off = 0;
    while (off < len) {
#ifndef _WIN32
        ssize_t n = write(fd, bytes + off, len - off);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        if (n == 0)
            break;
        off += (size_t)n;
#else
        size_t chunk = len - off;
        if (chunk > 0x40000000u)
            chunk = 0x40000000u;
        int n = _write(fd, bytes + off, (unsigned)chunk);
        if (n <= 0)
            break;
        off += (size_t)n;
#endif
    }
}

/* The single delivery of a paint. */
static void runtime_deliver(TuiRuntime *runtime)
{
    FILE *fp = runtime->output;
    if (!fp)
        return;

    /* Whatever is already pending in the stream (an app write, a
     * fallback emit) is ordered before this paint's bytes. */
    fflush(fp);

    DynamicBuffer *stage = runtime->out_stage;
    if (stage && runtime->out_bracketed)
        dynamic_buffer_append_str(stage, ANSI_SYNC_END);
    runtime->out_bracketed = 0;
    size_t len = stage ? dynamic_buffer_len(stage) : 0;
    if (len > 0) {
        const char *data = dynamic_buffer_data(stage);
        int fd = runtime_delivery_fd(fp);
        if (fd >= 0) {
            runtime_write_fd(fd, data, len);
        } else {
            fwrite(data, 1, len, fp);
            fflush(fp);
        }
        dynamic_buffer_clear(stage);
    }

    runtime->out_write_count++;
}

/* ------------------------------------------------------------------ */
/* Keyboard protocol                                                   */
/* ------------------------------------------------------------------ */

/* The declared mask as the protocol's wire flags.
 *
 * Flag 8 (report all keys as escape codes) is what makes Shift+Enter
 * tellable from Enter, and it implies disambiguation; flag 16
 * (associated text) is undefined without flag 8, so a declaration that
 * names only TEXT asks for nothing. Returns 0 for a declaration with no
 * kitty bit — nothing to push. */
static int kbd_wire_flags(TuiKeyboardEnhancements k)
{
    if (!(k & (TUI_KBD_KITTY | TUI_KBD_KITTY_ALL_KEYS)))
        return 0;
    int flags = 1;
    if (k & TUI_KBD_KITTY_ALL_KEYS) {
        flags |= 8;
        if (k & TUI_KBD_KITTY_TEXT)
            flags |= 16;
    }
    return flags;
}

/* ------------------------------------------------------------------ */
/* Terminal capability probe (see terminal_profile.h)                  */
/* ------------------------------------------------------------------ */

/* Finish the probe: stamp the verdict and fire the callback once.
 * `emitted` is whether the query actually went out (an output stream
 * that cannot take it still resolves the probe — reaching a verdict is
 * what consumers wait on). */
static void runtime_probe_resolve(TuiRuntime *runtime)
{
    if (runtime->probe_state != 2)
        return;
    runtime->probe_state = 3;
    runtime->probe_deadline_ms = 0;
    runtime->profile.resolved = 1;
    if (runtime->parser)
        tui_input_parser_release_reply(runtime->parser);
    if (runtime->config.on_term_reply)
        runtime->config.on_term_reply(&runtime->profile,
                                      runtime->config.event_data);
}

/* Drain every reply the parser captured since the last call. Returns
 * nothing on purpose: the probe's completion signal is the deadline,
 * not a particular reply. The terminal answers in FIFO order (kitty
 * graphics ack, then DA1, then cell size, then XTVERSION), so resolving
 * on any single reply would discard the ones still in flight — and a
 * terminal that answers none of them looks identical to one whose
 * answers have not arrived yet. */
static void runtime_probe_drain(TuiRuntime *runtime)
{
    char *payload = NULL;
    size_t len = 0;
    while (tui_input_parser_next_reply(runtime->parser, &payload, &len)) {
        if (payload) {
            tui_term_profile_feed(&runtime->profile, payload, len);
            free(payload);
        }
        payload = NULL;
        len = 0;
    }
}

/* Public: end the probe now with whatever the terminal has said so far
 * (and the environment hints). Drains the replies that landed, stamps
 * the verdict and fires the callback once — what the runtime's own
 * deadline would do, at the host's choosing instead of the clock's.
 *
 * The host that wants this is the one that already knows no further
 * answer is coming: a harness that fed the terminal's own replies, or a
 * run whose input hit EOF. Under `probe_timeout_ms < 0` it is the ONLY
 * way the probe ends, since no deadline is armed. A no-op once the
 * probe has a verdict. */
void tui_runtime_probe_settle(TuiRuntime *runtime)
{
    if (!runtime || runtime->profile.resolved || runtime->probe_state != 2)
        return;
    runtime_probe_drain(runtime);
    runtime_probe_resolve(runtime);
}

/* Public: resolve a probe whose deadline has passed. The runtime calls
 * this from the tick; embedding consumers call it from their own timer
 * (see runtime.h). Before the first flush the parser is NULL, so the
 * guard is real. */
void tui_runtime_probe_check(TuiRuntime *runtime)
{
    if (!runtime || runtime->probe_state != 2)
        return;
    runtime_probe_drain(runtime);
    long long now = runtime_now_ms();
    if (runtime->probe_deadline_ms != 0 && now >= runtime->probe_deadline_ms)
        runtime_probe_resolve(runtime);
}

/* Public: guarantee a profile verdict. Called by the transcript commit
 * gate when an IMAGE unit is staged — a gated batch must not be able to
 * deadlock against a probe that was never declared (an embedding
 * component with no view, or one that forgot the declaration). Idle =>
 * resolve conservatively now; outstanding => apply the deadline, and if
 * the host armed NO deadline (probe_timeout_ms < 0, so nothing can end
 * it but the host), settle it rather than wait forever: a guarantee
 * that can block indefinitely is not a guarantee. */
void tui_runtime_probe_ensure(TuiRuntime *runtime)
{
    if (!runtime || runtime->profile.resolved)
        return;
    if (runtime->probe_state == 0) {
        runtime->probe_state = 2;
        runtime_probe_resolve(runtime);
        return;
    }
    if (runtime->probe_state == 2 && runtime->probe_deadline_ms == 0) {
        tui_runtime_probe_settle(runtime);
        return;
    }
    tui_runtime_probe_check(runtime);
}

/* Begin the probe, if the component asked for one and none has run.
 * Called from flush AFTER view() (so the View's declaration is known)
 * and BEFORE the frame's bytes go out. Returns 1 when the query must be
 * emitted ahead of this frame — exactly once, at the transition. */
static int runtime_probe_maybe_start(TuiRuntime *runtime, const TuiView *v)
{
    if (runtime->probe_state != 0 || !v->probe_terminal ||
        runtime->profile.resolved)
        return 0;

    runtime->probe_state = 1;
    memset(&runtime->profile, 0, sizeof(runtime->profile));
    tui_term_profile_apply_env(&runtime->profile);

    if (!runtime->parser) {
        /* No parser (a test harness that never reads input): resolve
         * immediately from environment hints alone. */
        runtime->probe_state = 2;
        runtime_probe_resolve(runtime);
        return 0;
    }

    tui_input_parser_claim_reply(runtime->parser);
    runtime->probe_state = 2;
    /* The deadline is the host's policy (TuiRuntimeConfig), not a
     * constant: 0 keeps TUI_TERM_PROBE_TIMEOUT_MS, and a NEGATIVE value
     * arms nothing at all — the probe then waits for as long as the
     * terminal takes, and the host ends it with
     * tui_runtime_probe_settle(). That is the shape a harness takes
     * when it feeds the terminal's own replies: a deadline that
     * resolves on its own would settle the probe on whichever flush
     * came first, which is not when the answer arrived. */
    int timeout = runtime->config.probe_timeout_ms
                      ? runtime->config.probe_timeout_ms
                      : TUI_TERM_PROBE_TIMEOUT_MS;
    runtime->probe_deadline_ms =
        timeout > 0 ? runtime_now_ms() + (long long)timeout : 0;
    return 1;
}

const TuiTerminalProfile *tui_runtime_terminal_profile(TuiRuntime *runtime)
{
    static const TuiTerminalProfile empty = { 0 };
    if (!runtime)
        return &empty;
    return &runtime->profile;
}

/* Create runtime with component */
TuiRuntime *tui_runtime_create(TuiComponent *component, void *component_config,
                               const TuiRuntimeConfig *runtime_config)
{
    if (!component)
        return NULL;

    TuiRuntime *runtime = (TuiRuntime *)malloc(sizeof(TuiRuntime));
    if (!runtime)
        return NULL;

    memset(runtime, 0, sizeof(TuiRuntime));

    /* Store component interface */
    runtime->component = component;

    /* Apply configuration BEFORE init: components may compose and
     * measure eagerly inside init() (statusline lays its row out in its
     * setters), so the terminal's width model must already be installed.
     *
     * AUTO resolves from the startup environment; an explicit value is
     * the caller's verdict. An out-of-range value is a configuration
     * error and degrades to the conservative grid rule. */
    if (runtime_config) {
        runtime->config = *runtime_config;
    } else {
        /* Defaults */
        memset(&runtime->config, 0, sizeof(runtime->config));
        runtime->config.raw_mode = 1;
    }

    TuiWidthModel requested = runtime->config.width_model;
    if (requested == TUI_WIDTH_MODEL_AUTO)
        requested = tui_width_model_detect_env();
    else if (requested != TUI_WIDTH_MODEL_GRID &&
             requested != TUI_WIDTH_MODEL_WCWIDTH &&
             requested != TUI_WIDTH_MODEL_UTS51 &&
             requested != TUI_WIDTH_MODEL_KITTY)
        requested = TUI_WIDTH_MODEL_GRID;

    runtime->prev_width_model = tui_width_model();
    runtime->owns_width_model_pin = tui_width_model_pin(requested);
    /* A second live runtime cannot re-model the process. It joins the
     * model already in force rather than measuring with a different
     * one. */
    runtime->width_model =
        runtime->owns_width_model_pin ? requested : tui_width_model();

    /* Initialize model (Elm Architecture: init returns (Model, Cmd)) */
    TuiInitResult init_result = component->init(component_config);
    if (!init_result.model) {
        runtime->component = NULL;
        tui_runtime_free(runtime);
        return NULL;
    }
    runtime->model = init_result.model;

    /* Create input parser */
    runtime->parser = tui_input_parser_create();
    if (!runtime->parser) {
        runtime->component->free(runtime->model);
        runtime->model = NULL;
        tui_runtime_free(runtime);
        return NULL;
    }

    /* Create view buffer */
    runtime->view_buf = dynamic_buffer_create(4096);
    if (!runtime->view_buf) {
        tui_input_parser_free(runtime->parser);
        runtime->parser = NULL;
        runtime->component->free(runtime->model);
        runtime->model = NULL;
        tui_runtime_free(runtime);
        return NULL;
    }

    /* Resolve output target */
    runtime->output = runtime->config.output ? runtime->config.output : stdout;

    /* The environment describes the terminal the output goes to, so it
     * is a hint only when the output is one. */
    runtime->sync_env_hint = runtime_output_is_tty(runtime->output) &&
                             tui_sync_output_detect_env();

    /* No frame has run, so the terminal's cursor visibility is unknown
     * to nacre; the first frame establishes it (the plan's TERM_SHOW /
     * TERM_HIDE edges — see tui_term_plan). */
    runtime->term.cur_cursor_visible = -1;

    runtime->running = 1;
    runtime->quit_requested = 0;

    /* Initialize message queue */
    runtime->msg_queue =
        (TuiMsg *)malloc(QUEUE_INITIAL_CAP * sizeof(TuiMsg));
    runtime->msg_queue_count = 0;
    runtime->msg_queue_cap = runtime->msg_queue ? QUEUE_INITIAL_CAP : 0;

    /* Initialize command queue */
    runtime->cmd_queue =
        (TuiCmd **)malloc(QUEUE_INITIAL_CAP * sizeof(TuiCmd *));
    runtime->cmd_queue_count = 0;
    runtime->cmd_queue_cap = runtime->cmd_queue ? QUEUE_INITIAL_CAP : 0;

    /* Execute initial command if provided (Elm Architecture) */
    if (init_result.cmd) {
        execute_cmd(runtime, init_result.cmd);
    }

    return runtime;
}

/* Free runtime and associated resources */
void tui_runtime_free(TuiRuntime *runtime)
{
    if (!runtime)
        return;

    if (runtime->view_buf)
        dynamic_buffer_destroy(runtime->view_buf);

    if (runtime->term.inline_last_frame)
        dynamic_buffer_destroy(runtime->term.inline_last_frame);

    if (runtime->out_stage)
        dynamic_buffer_destroy(runtime->out_stage);

    if (runtime->parser)
        tui_input_parser_free(runtime->parser);

    if (runtime->model && runtime->component)
        runtime->component->free(runtime->model);

    /* Free unprocessed commands in cmd_queue */
    for (int i = 0; i < runtime->cmd_queue_count; i++)
        tui_cmd_free(runtime->cmd_queue[i]);
    free(runtime->cmd_queue);

    /* Free message queue */
    free(runtime->msg_queue);

    /* Release the width-model pin and restore whatever was in force
     * before this runtime was created. */
    if (runtime->owns_width_model_pin) {
        tui_width_model_unpin();
        (void)tui_width_model_set(runtime->prev_width_model);
        runtime->owns_width_model_pin = 0;
    }

    free(runtime);
}

/* Write a string to the runtime's output (through the open paint, or as
 * an immediate delivery of its own when no paint is open). */
static void runtime_write(TuiRuntime *runtime, const char *s)
{
    runtime_emit_str(runtime, s);
}

/* Make sure the parser routes OSC 5522 replies to the clipboard
 * reassembler (idempotent: the first call keeps its cap). */
static void runtime_clip_capture(TuiRuntime *runtime)
{
    if (runtime->parser)
        tui_input_parser_enable_clipboard(runtime->parser,
                                          runtime->config.clipboard_max_bytes);
}

/* Execute a command */
static int execute_cmd(TuiRuntime *runtime, TuiCmd *cmd)
{
    if (!cmd)
        return 1;

    switch (cmd->type) {
    case TUI_CMD_QUIT:
        runtime->quit_requested = 1;
        runtime->running = 0;
        break;

    case TUI_CMD_BATCH:
        for (int i = 0; i < cmd->payload.batch.count; i++) {
            if (!execute_cmd(runtime, cmd->payload.batch.cmds[i])) {
                tui_cmd_free(cmd);
                return 0;
            }
        }
        break;

    case TUI_CMD_NONE:
        break;

    case TUI_CMD_CLIPBOARD_COPY:
    {
        const char *text = cmd->payload.clipboard.text;
        size_t text_len = cmd->payload.clipboard.len;

        if (runtime->config.clipboard_handler) {
            runtime->config.clipboard_handler(
                text, text_len, runtime->config.clipboard_handler_data);
        } else if (text && text_len > 0) {
            /* Default: emit OSC 52 to terminal, as its own paint — one
             * delivery, ordered with whatever the current frame emits. */
            size_t needed = ANSI_OSC52_BUFSIZE(text_len);
            char *seq = (char *)malloc(needed);
            if (seq) {
                size_t n = ansi_format_osc52(seq, needed, text, text_len);
                if (n > 0) {
                    runtime_paint_begin(runtime);
                    runtime_emit(runtime, seq, n);
                    runtime_paint_end(runtime);
                }
                free(seq);
            }
        }
        break;
    }

    case TUI_CMD_CLIPBOARD_READ:
    {
        runtime_clip_capture(runtime);
        const char *mimes = cmd->payload.clip_read.mimes;
        const char *password = cmd->payload.clip_read.password;
        const char *name = cmd->payload.clip_read.name;
        if (mimes && *mimes) {
            size_t needed = ANSI_CLIPBOARD_READ_BUFSIZE(
                strlen(mimes), password ? strlen(password) : 0,
                name ? strlen(name) : 0);
            char *seq = (char *)malloc(needed);
            if (seq) {
                size_t n = ansi_format_clipboard_read(
                    seq, needed, mimes, password, name,
                    cmd->payload.clip_read.primary);
                if (n > 0) {
                    runtime_paint_begin(runtime);
                    runtime_emit(runtime, seq, n);
                    runtime_paint_end(runtime);
                }
                free(seq);
            }
        }
        break;
    }

    default:
        /* Custom command - execute callback and send result message */
        if (cmd->type >= TUI_CMD_CUSTOM_BASE && cmd->payload.custom.callback) {
            TuiMsg result_msg =
                cmd->payload.custom.callback(cmd->payload.custom.data);
            if (result_msg.type != TUI_MSG_NONE) {
                tui_runtime_send(runtime, result_msg);
            }
        } else if (runtime->config.cmd_handler) {
            /* Delegate to app callback (LINE_SUBMIT, TAB_COMPLETE, etc.) */
            runtime->config.cmd_handler(cmd, runtime->config.cmd_handler_data);
            /* cmd_handler is responsible for the cmd, don't free here */
            return runtime->running;
        }
        break;
    }

    tui_cmd_free(cmd);
    return runtime->running;
}

/* Process a single message through the runtime */
int tui_runtime_send(TuiRuntime *runtime, TuiMsg msg)
{
    if (!runtime || !runtime->running || !runtime->component)
        return 0;

    /* Update model */
    TuiUpdateResult result = runtime->component->update(runtime->model, msg);

    /* Execute any returned command */
    if (result.cmd) {
        return execute_cmd(runtime, result.cmd);
    }

    return runtime->running;
}

/* Process raw input bytes */
int tui_runtime_process_input(TuiRuntime *runtime, const unsigned char *input,
                              size_t len)
{
    if (!runtime || !runtime->running || !input || len == 0)
        return runtime ? runtime->running : 0;

    TuiMsg msgs[MAX_MSGS_PER_FRAME];
    int count = tui_input_parser_parse(runtime->parser, input, len, msgs,
                                       MAX_MSGS_PER_FRAME);

    for (int i = 0; i < count; i++) {
        int continuing = tui_runtime_send(runtime, msgs[i]);
        tui_msg_free(&msgs[i]);
        if (!continuing) {
            /* Free remaining un-dispatched messages so paste payloads
             * don't leak when the app quits mid-batch. */
            for (int j = i + 1; j < count; j++) {
                tui_msg_free(&msgs[j]);
            }
            return 0;
        }
    }

    /* A batch that ends on a lone ESC leaves it parked: it is the Escape
     * key unless the rest of a sequence arrives within the timeout. */
    runtime->esc_deadline_ms =
        tui_input_parser_pending_escape(runtime->parser)
            ? runtime_now_ms() + TUI_ESC_TIMEOUT_MS
            : 0;

    return runtime->running;
}

int tui_runtime_input_timeout_ms(TuiRuntime *runtime)
{
    if (!runtime || !runtime->esc_deadline_ms ||
        !tui_input_parser_pending_escape(runtime->parser))
        return -1;
    long long left = runtime->esc_deadline_ms - runtime_now_ms();
    return left > 0 ? (int)left : 0;
}

int tui_runtime_input_expire(TuiRuntime *runtime)
{
    if (!runtime || !runtime->running || tui_runtime_input_timeout_ms(runtime) != 0)
        return 0;
    runtime->esc_deadline_ms = 0;
    TuiMsg msg;
    if (!tui_input_parser_flush_escape(runtime->parser, &msg))
        return 0;
    tui_runtime_send(runtime, msg);
    tui_msg_free(&msg);
    return 1;
}

/* Render current state to buffer */
const char *tui_runtime_render(TuiRuntime *runtime)
{
    if (!runtime || !runtime->component || !runtime->model)
        return "";

    dynamic_buffer_clear(runtime->view_buf);
    runtime->component->view(runtime->model, runtime->view_buf);

    return dynamic_buffer_data(runtime->view_buf);
}

/* Get the current model */
TuiModel *tui_runtime_model(TuiRuntime *runtime)
{
    return runtime ? runtime->model : NULL;
}

/* Check if runtime should quit */
int tui_runtime_should_quit(TuiRuntime *runtime)
{
    return runtime ? runtime->quit_requested : 1;
}

/* Request runtime to quit */
void tui_runtime_quit(TuiRuntime *runtime)
{
    if (runtime) {
        runtime->quit_requested = 1;
        runtime->running = 0;
    }
}

/* Start terminal mode. Just guards idempotent start/stop and saves
 * cursor state for restoration. Actual mode bytes (alt-screen, mouse,
 * etc.) are emitted by tui_runtime_flush based on the first View. */
/* Invalidate the stored inline frame (defined with the inline helpers). */
static void inline_forget_frame(TuiRuntime *runtime);

/* Undo the terminal mode start() entered. Idempotent on both platforms. */
static void runtime_restore_mode(TuiRuntime *runtime)
{
#ifdef _WIN32
    runtime_disable_raw_mode_win(runtime);
#else
    runtime_disable_raw_mode(runtime);
#endif
}

void tui_runtime_start(TuiRuntime *runtime)
{
    if (!runtime || runtime->started)
        return;
    runtime_paint_begin(runtime);
    /* Raw mode belongs to start, not to the loop: the app may paint — and
     * emit its capability-probe queries — the moment start() returns, and a
     * reply that arrives before the terminal is in the right mode is not
     * the VT string the probe expects. On Windows a legacy-mode console
     * translates the reply into key records (one of them a literal "\"
     * typed into the app); on POSIX the tty echoes it onto the screen and
     * holds it until a newline. Both enable paths are idempotent, so the
     * event loop's own call stays as a fallback for a caller that never
     * used start(). */
    if (runtime->config.raw_mode) {
#ifdef _WIN32
        runtime_enable_raw_mode_win(runtime);
#else
        (void)runtime_enable_raw_mode(runtime);
#endif
    }
    /* In inline mode, don't save cursor — stop() moves past content
     * and writes a newline; start() just begins from current position.
     * Reset inline_lines_rendered so the first flush doesn't cursor-up
     * into the old content (which is now above us in the scrollback). */
    if (!runtime->term.in_inline_mode)
        runtime_write(runtime, DECSC);
    else
        runtime->term.inline_lines_rendered = 0;
    inline_forget_frame(runtime);
    runtime_paint_end(runtime);
    runtime->started = 1;
}

/* Stop terminal mode: undo whatever the last View asked for. */
void tui_runtime_stop(TuiRuntime *runtime)
{
    if (!runtime || !runtime->started)
        return;

    runtime_paint_begin(runtime);

    runtime_write(runtime, SGR_RESET);
    runtime_write(runtime, ANSI_SHOW_CURSOR);
    /* The shell wants a visible cursor at exit; say so explicitly and
     * track it (a later start() resumes from here). */
    runtime->term.cur_cursor_visible = 1;

    if (runtime->term.in_inline_mode) {
        /* Inline mode: write \r\n to end the current input line, then
         * drop the modes this app set (bracketed paste, and the pushed
         * keyboard flags — leaving them pushed would hand the shell
         * CSI u keys after exit). Output printed after stop() will
         * appear on fresh lines below. Do NOT do DECRC — we want the
         * cursor to stay here, not jump back to where start() saved it. */
        runtime_write(runtime, "\r\n");
        if (kbd_wire_flags(runtime->term.cur_kbd_enhancements) != 0) {
            runtime_write(runtime, ANSI_DISABLE_KITTY_KBD);
            runtime->term.cur_kbd_enhancements = TUI_KBD_NONE;
        }
        if (runtime->term.cur_bracketed_paste) {
            runtime_write(runtime, ANSI_DISABLE_BRACKETED_PASTE);
            runtime->term.cur_bracketed_paste = 0;
        }
        if (runtime->term.cur_clipboard_events) {
            runtime_write(runtime, ANSI_DISABLE_CLIPBOARD_EVENTS);
            runtime->term.cur_clipboard_events = 0;
        }
        runtime->term.inline_lines_rendered = 0;
        runtime->term.inline_cursor_row = 0;
        runtime->term.inline_partial_open = 0;
        runtime->term.inline_partial_cols = 0;
        runtime->term.in_inline_mode = 0;
        runtime_paint_end(runtime);
        runtime->started = 0;
        runtime_restore_mode(runtime);
        return;
    }

    if (kbd_wire_flags(runtime->term.cur_kbd_enhancements) != 0) {
        runtime_write(runtime, ANSI_DISABLE_KITTY_KBD);
        runtime->term.cur_kbd_enhancements = TUI_KBD_NONE;
    }
    if (runtime->term.cur_bracketed_paste) {
        runtime_write(runtime, ANSI_DISABLE_BRACKETED_PASTE);
        runtime->term.cur_bracketed_paste = 0;
    }
    if (runtime->term.cur_clipboard_events) {
        runtime_write(runtime, ANSI_DISABLE_CLIPBOARD_EVENTS);
        runtime->term.cur_clipboard_events = 0;
    }
    if (runtime->term.cur_mouse_mode != TUI_MOUSE_MODE_NONE) {
        runtime_write(runtime, ANSI_DISABLE_MOUSE);
        runtime->term.cur_mouse_mode = TUI_MOUSE_MODE_NONE;
    }
    if (runtime->term.in_alt_screen) {
        runtime_write(runtime, ANSI_EXIT_ALT_SCREEN);
        runtime->term.in_alt_screen = 0;
    }
    runtime_write(runtime, DECRC); /* Restore saved cursor position */

    runtime_paint_end(runtime);
    runtime->started = 0;
    runtime_restore_mode(runtime);
}

/* Invalidate the stored inline frame: its drawn bytes are no longer on
 * screen (erased, finished, or left behind by a mode switch), so a later
 * width change must not try to erase them. Keeps the buffer's allocation
 * (memory-reuse). */
static void inline_forget_frame(TuiRuntime *runtime)
{
    if (runtime->term.inline_last_frame)
        dynamic_buffer_clear(runtime->term.inline_last_frame);
    runtime->term.inline_last_width = 0;
}

/* Finish inline mode: move cursor past all rendered content so
 * application output appears below the input. The cursor may be on
 * any row (e.g. the user moved it up); we cursor-down to the last
 * rendered row, then write \r\n to start a fresh line for output.
 * Resets tracking so the next flush renders on a fresh line. Any
 * open partial transcript row is orphaned (it stays on screen as-is;
 * a later commit starts below it instead of extending it). */
void tui_runtime_finish_inline(TuiRuntime *runtime)
{
    if (!runtime || !runtime->term.in_inline_mode)
        return;

    runtime_paint_begin(runtime);

    /* Move from current cursor row to the last rendered row */
    int last_row = runtime->term.inline_lines_rendered - 1;
    int down = last_row - runtime->term.inline_cursor_row;
    if (down > 0) {
        char down_buf[16];
        ansi_format_cursor_down(down_buf, sizeof(down_buf), down);
        runtime_emit_str(runtime, down_buf);
    }

    /* End the input line and start a fresh line for output */
    runtime_emit_str(runtime, "\r\n");

    /* Reset so the next flush doesn't cursor-up into old content */
    runtime->term.inline_lines_rendered = 0;
    runtime->term.inline_cursor_row = 0;
    runtime->term.inline_partial_open = 0;
    runtime->term.inline_partial_cols = 0;
    inline_forget_frame(runtime);

    runtime_paint_end(runtime);
}

/* Clear inline frame: erase the rendered frame IN PLACE and leave the
 * cursor at frame row 0, col 0 — the area the frame occupied becomes
 * free for direct application output, which overwrites it (so no
 * stale frame lines are abandoned in the scrollback). Unlike
 * finish_inline the cursor does NOT move below the frame.
 *
 * inline_lines_rendered is deliberately KEPT: the erased rows still
 * count as previously-rendered lines, so the next flush's stale-line
 * erase also wipes blank rows left below a shrunk frame. Only
 * inline_cursor_row resets (the cursor is now on frame row 0). */
/* The erase itself: the body of tui_runtime_clear_inline, in its own
 * paint so a direct call is still ONE delivery. */
static void clear_inline_paint(TuiRuntime *runtime)
{
    int lines = runtime->term.inline_lines_rendered;
    if (lines <= 0) {
        runtime->term.inline_cursor_row = 0;
        return;
    }

    /* Cursor-up to frame row 0 */
    if (runtime->term.inline_cursor_row > 0) {
        char up_buf[16];
        ansi_format_cursor_up(up_buf, sizeof(up_buf),
                              runtime->term.inline_cursor_row);
        runtime_emit_str(runtime, up_buf);
    }

    /* Erase each rendered row, walking down to the last one.
     * Cursor-DOWN, never "\r\n": at the bottom of the screen a line
     * feed SCROLLS the screen up (moves the frame's top row off into
     * the scrollback and shifts everything under the cursor), while
     * the frame's own bookkeeping still assumes the rows stayed put.
     * That divergence strands the frame's top row in the scrollback
     * and skews every later cursor-up — the "duplicated partial line"
     * class. CUD clamps at the last row; no scroll, frame intact. */
    for (int i = 0; i < lines; i++) {
        runtime_emit_str(runtime, "\r");
        runtime_emit_str(runtime, EL_TO_END);
        if (i < lines - 1)
            runtime_emit_str(runtime, "\x1b[1B"); /* CUD 1 */
    }

    /* Walk back up to frame row 0 so app output overwrites the area
     * from its top (finish_inline's caller instead prints BELOW the
     * frame; this one prints over it). */
    if (lines > 1) {
        char up_buf[16];
        ansi_format_cursor_up(up_buf, sizeof(up_buf), lines - 1);
        runtime_emit_str(runtime, up_buf);
    }

    runtime->term.inline_cursor_row = 0;
    /* The frame's bytes are erased; a later width change must not try to
     * erase them again. */
    inline_forget_frame(runtime);
}

void tui_runtime_clear_inline(TuiRuntime *runtime)
{
    if (!runtime || !runtime->term.in_inline_mode)
        return;
    runtime_paint_begin(runtime);
    clear_inline_paint(runtime);
    runtime_paint_end(runtime);
}

/* Transcript write: the ATOMIC inline-print seam. Erase the live frame
 * in place (exactly clear_inline's erase), write the caller's bytes
 * over the erased area, then re-render the live region below them in
 * the same call.
 *
 * Why atomic: with clear_inline + fwrite + a later flush as separate
 * steps, the bytes the app writes move the real cursor by an amount
 * nacre does not track — the window between the write and the next
 * flush is exactly where a second clear (another step, a tool
 * boundary) would erase from the wrong screen row and strand frame
 * rows in the scrollback. Doing erase + write + repaint inside one
 * call keeps the geometry consistent by construction: the repaint
 * sees the post-write cursor as its baseline and records it.
 *
 * Partial rows (byte-granular streams): when the payload does NOT end
 * on a row terminator, the last row is left OPEN — the cursor moves
 * below it for the live region, and the next call moves back up and
 * extends the row in place (same one-call, one-baseline discipline).
 * The transcript component drives this; direct callers should end on
 * \r\n.
 *
 * Without an inline frame yet (before the first flush) the erase is a
 * no-op — the bytes still go out and the next flush renders below
 * them.
 *
 * DELIVERY-ATOMIC too (the paint, see the Paint section): the erase,
 * the bytes, and the nested live repaint leave in ONE write. Geometry
 * atomicity alone was never enough — under ConPTY a write boundary is
 * a presentation boundary, so the erase's cursor position and the
 * write's would each be presented as a frame of their own (the caret
 * hop). */
static void transcript_write_paint(TuiRuntime *runtime, const char *bytes,
                                   size_t len, int replace_open_row)
{
    int open = runtime->term.inline_partial_open && runtime->term.in_inline_mode;
    int replace = open && replace_open_row;
    int extend = open && !replace;
    int cols = extend ? runtime->term.inline_partial_cols : 0;
    int old_cols = runtime->term.inline_partial_cols;

    /* Erase the current frame in place; the cursor lands at frame
     * row 0 (or wherever it is with no frame — nothing to erase). */
    tui_runtime_clear_inline(runtime);

    /* Extend path: the frame sat one row below the open partial row
     * (we wrote \r\n after it); go back up and move to its end.
     *
     * Committed rows are no longer pre-wrapped, so the open partial
     * row may have soft-wrapped. `\r\n` advanced exactly one row from
     * the row carrying the row's LAST glyph, so the append point (the
     * next glyph) is one row up with a column carry — except when the
     * last glyph exactly filled a physical row (cols % width == 0),
     * where `\r\n` already landed on the append row and no up is
     * needed. See the row/column derivation: the append point is
     * cols/width rows below the row the run started on, col
     * cols%width. */
    if (replace) {
        /* Replace path: the frame sat one row below the open row, and
         * `\r\n` advanced exactly one row from the row carrying its LAST
         * glyph, so the row's first row is ceil(old_cols / width) rows up
         * (one row for an open row that holds only zero-width bytes). The
         * same count holds when the last glyph exactly filled a physical
         * row: the pending wrap made `\r\n` land on the row after it.
         * The frame is already erased, so nothing below the cursor is
         * live: ED clears the old row's every wrapped row at once. */
        int width = runtime->term_width > 1 ? runtime->term_width : 80;
        int rows = old_cols > 0 ? (old_cols + width - 1) / width : 1;
        char up_buf[16];
        ansi_format_cursor_up(up_buf, sizeof(up_buf), rows);
        runtime_emit_str(runtime, up_buf);
        runtime_emit_str(runtime, "\r\x1b[J");
    }

    if (extend) {
        int width = runtime->term_width > 1 ? runtime->term_width : 80;
        int up = (cols > 0 && cols % width == 0) ? 0 : 1;
        int fwd = cols % width;
        if (up)
            runtime_emit_str(runtime, "\x1b[1A");
        runtime_emit_str(runtime, "\r");
        if (fwd > 0) {
            char fwd_buf[16];
            ansi_format_cursor_fwd(fwd_buf, sizeof(fwd_buf), fwd);
            runtime_emit_str(runtime, fwd_buf);
        }
    }

    /* Write the transcript bytes; a payload that does not end on \n
     * leaves the row open for the next call to extend. */
    runtime_emit(runtime, bytes, len);

    int ends_open = bytes[len - 1] != '\n';
    TuiAnsiScan esc = { 0 };
    int col = tui_rowcols_advance(cols, bytes, len, &esc);
    if (ends_open) {
        runtime->term.inline_partial_open = 1;
        runtime->term.inline_partial_cols = col;
        /* move below the open row so the live region renders on its
         * own rows; the next call moves back up to extend it */
        runtime_emit_str(runtime, "\r\n");
    } else {
        runtime->term.inline_partial_open = 0;
        runtime->term.inline_partial_cols = 0;
    }

    /* Reset BOTH trackers: the next render must not cursor-up (the
     * old frame is gone from the screen) and must not stale-erase
     * into the fresh transcript lines. */
    runtime->term.inline_lines_rendered = 0;
    runtime->term.inline_cursor_row = 0;

    /* Re-render the live region below the printed lines NOW, so the
     * geometry is re-established from the post-write cursor inside
     * this same call — no window for divergence. */
    tui_runtime_flush(runtime);
}

void tui_runtime_transcript_write(TuiRuntime *runtime, const char *bytes,
                                  size_t len, int replace_open_row)
{
    if (!runtime || !bytes || len == 0)
        return;
    runtime_paint_begin(runtime);
    transcript_write_paint(runtime, bytes, len, replace_open_row);
    runtime_paint_end(runtime);
}

/* Attach a streaming transcript; the commit pass then runs at the top
 * of every flush (see runtime.h). Not owned by the runtime. */
void tui_runtime_set_transcript(TuiRuntime *runtime, TuiTranscript *transcript)
{
    if (runtime)
        runtime->transcript = transcript;
}

/* Forget an open partial row without emitting anything (transcript
 * clear: the row above stays; the next write starts below it). */
void tui_runtime_transcript_orphan(TuiRuntime *runtime)
{
    if (!runtime)
        return;
    runtime->term.inline_partial_open = 0;
    runtime->term.inline_partial_cols = 0;
}

/* ------------------------------------------------------------------ */
/* The frame: reconcile, plan, execute                                 */
/* ------------------------------------------------------------------ */

/* The reconcile step: stage this frame's MEANING from the model and the
 * runtime's tracked state, before any byte is emitted.
 *
 * It runs first because everything after it is mechanical emission:
 *  - the transcript commit pass (all units staged since the last flush
 *    become ONE transcript_write, one geometry baseline per batch);
 *  - view(): the frame's declaration of content + terminal modes,
 *    snapshotted together with the terminal geometry it was laid out
 *    against, so the planner never reads the runtime's live fields;
 *  - the capability probe: start it (so the query precedes this frame's
 *    content) or advance it, and see any replies that landed.
 *
 * Returns 0 when there is nothing to paint — a committed batch painted
 * the live region itself. */
static int runtime_reconcile(TuiRuntime *runtime, RuntimeFrame *frame)
{
    memset(frame, 0, sizeof(*frame));

    /* Commit pass (streaming transcripts). The seam re-renders the live
     * region itself (its flush runs with committing set, so no
     * recursion), so a successful commit ends this frame's work. */
    if (runtime->transcript && !runtime->committing) {
        runtime->committing = 1;
        int wrote = tui_transcript_commit_pending(runtime->transcript, runtime);
        runtime->committing = 0;
        if (wrote)
            return 0;
    }

    /* Render content into the view buffer. */
    dynamic_buffer_clear(runtime->view_buf);
    frame->view = runtime->component->view(runtime->model, runtime->view_buf);
    frame->content = dynamic_buffer_data(runtime->view_buf);
    frame->content_len = dynamic_buffer_len(runtime->view_buf);
    frame->term_width = runtime->term_width;
    frame->term_height = runtime->term_height;

    /* Capability probe: start it (before this frame's bytes, so the
     * query precedes content and a terminal's reply arrives as the
     * next input) or advance it and drain what has landed since the
     * last flush — the transcript commit gate reads the profile. The
     * query itself is emitted exactly once, at the transition. */
    frame->probe_query = runtime_probe_maybe_start(runtime, &frame->view);
    if (!frame->probe_query && runtime->probe_state == 2)
        tui_runtime_probe_check(runtime);

    return 1;
}

/* Execute the planned frame: serialize the plan's steps — each kind's
 * byte translation is fixed and total, decided by tui_term_plan() — then
 * apply the plan's post-state wholesale.
 *
 * The undo side of a transition (the mouse-disable before a new mouse
 * mode, the keyboard-pop before a new push) reads runtime->term, which
 * is still the pre-plan state by construction: post is applied once,
 * here, at the end. Nothing mutates tracked state while emitting, so
 * "what does the runtime believe?" has one answer, read once, after the
 * bytes are staged.
 *
 * Mode steps precede TERM_CONTENT by the planner's construction, so the
 * content lands on the right screen buffer / sees the right mouse mode;
 * a frame that ends hidden carries its TERM_HIDE before the content and
 * a frame that ends visible carries its TERM_SHOW after its placement
 * (never both — see the Paint section for the ConPTY strobe this shape
 * exists to prevent).
 *
 * Nothing here delivers: the bytes are staged and the enclosing paint
 * pushes them in ONE write. */
static void runtime_execute_plan(TuiRuntime *runtime, const RuntimeFrame *frame,
                                 const TuiTermPlan *plan)
{
    char buf[512];

    for (int i = 0; i < plan->step_count; i++) {
        const TuiTermStep *s = &plan->steps[i];
        switch (s->kind) {
        case TERM_PROBE_QUERY:
        {
            char query[TUI_TERM_PROBE_QUERY_MAX];
            size_t qlen = tui_term_probe_query(query, sizeof(query));
            if (qlen > 0)
                runtime_emit(runtime, query, qlen);
            break;
        }
        case TERM_ALT:
            runtime_emit_str(runtime, s->a ? ANSI_ENTER_ALT_SCREEN
                                           : ANSI_EXIT_ALT_SCREEN);
            break;
        case TERM_MOUSE:
            if (runtime->term.cur_mouse_mode != TUI_MOUSE_MODE_NONE)
                runtime_emit_str(runtime, ANSI_DISABLE_MOUSE);
            if (s->a != TUI_MOUSE_MODE_NONE)
                runtime_emit_str(runtime, ANSI_ENABLE_MOUSE);
            break;
        case TERM_KBD:
        {
            if (kbd_wire_flags(runtime->term.cur_kbd_enhancements) != 0)
                runtime_emit_str(runtime, ANSI_DISABLE_KITTY_KBD);
            char push[ANSI_KBD_PUSH_BUFSIZE];
            ansi_format_kbd_push(
                push, sizeof(push),
                kbd_wire_flags((TuiKeyboardEnhancements)s->a));
            if (push[0] != '\0')
                runtime_emit_str(runtime, push);
            break;
        }
        case TERM_PASTE:
            if (runtime->term.cur_bracketed_paste)
                runtime_emit_str(runtime, ANSI_DISABLE_BRACKETED_PASTE);
            if (s->a)
                runtime_emit_str(runtime, ANSI_ENABLE_BRACKETED_PASTE);
            break;
        case TERM_CLIP_EVENTS:
            if (runtime->term.cur_clipboard_events)
                runtime_emit_str(runtime, ANSI_DISABLE_CLIPBOARD_EVENTS);
            if (s->a) {
                runtime_emit_str(runtime, ANSI_ENABLE_CLIPBOARD_EVENTS);
                runtime_clip_capture(runtime);
            }
            break;
        case TERM_HIDE:
            runtime_emit_str(runtime, ANSI_HIDE_CURSOR);
            break;
        case TERM_SHOW:
            runtime_emit_str(runtime, ANSI_SHOW_CURSOR);
            break;
        case TERM_UP:
            ansi_format_cursor_up(buf, sizeof(buf), s->a);
            runtime_emit_str(runtime, buf);
            break;
        case TERM_CR:
            runtime_emit_str(runtime, "\r");
            break;
        case TERM_ED:
            runtime_emit_str(runtime, ED_TO_END);
            break;
        case TERM_WIPE_ROWS:
            /* CR + EL per row, cursor-down between (never a line feed:
             * at the screen bottom a feed scrolls, and the return trip
             * would then be measured against a shifted screen). Ends on
             * the last wiped row. */
            for (int r = 0; r < s->a; r++) {
                runtime_emit_str(runtime, "\r");
                runtime_emit_str(runtime, EL_TO_END);
                if (r + 1 < s->a)
                    runtime_emit_str(runtime, "\x1b[1B"); /* CUD 1 */
            }
            break;
        case TERM_WIPE_STALE:
            /* Step down wiping each row, then return: ends where it
             * began, on the content's last row. */
            for (int r = 0; r < s->a; r++) {
                runtime_emit_str(runtime, "\x1b[1B"); /* CUD 1 */
                runtime_emit_str(runtime, "\r");
                runtime_emit_str(runtime, EL_TO_END);
            }
            ansi_format_cursor_up(buf, sizeof(buf), s->a);
            runtime_emit_str(runtime, buf);
            break;
        case TERM_CONTENT:
            runtime_emit(runtime, frame->content, frame->content_len);
            break;
        case TERM_TITLE:
            ansi_set_window_title(buf, sizeof(buf), plan->title);
            runtime_emit_str(runtime, buf);
            break;
        case TERM_PLACE_INLINE:
            if (s->a > 0) {
                ansi_format_cursor_up(buf, sizeof(buf), s->a);
                runtime_emit_str(runtime, buf);
            }
            runtime_emit_str(runtime, "\r");
            if (s->b > 0) {
                ansi_format_cursor_fwd(buf, sizeof(buf), s->b);
                runtime_emit_str(runtime, buf);
            }
            break;
        case TERM_PLACE_ABS:
            ansi_format_cursor_pos(buf, sizeof(buf), s->a, s->b);
            runtime_emit_str(runtime, buf);
            break;
        }
    }

    /* The wholesale application — BEFORE the buffer ops below: post
     * carries the tracked pointer as the planner saw it, and the record
     * op may create the buffer object when it is still NULL; applying
     * post afterwards would clobber that with the stale NULL (leaking
     * the buffer and losing the reflow evidence). After this, the
     * runtime believes exactly what the plan said the terminal will
     * have. */
    runtime->term = plan->post;

    /* Buffer ops on the reflow evidence: record this frame's bytes (a
     * later width change erases them reflow-aware) or forget the
     * recorded ones (they are no longer on screen). */
    if (plan->record_frame) {
        if (!runtime->term.inline_last_frame)
            runtime->term.inline_last_frame =
                dynamic_buffer_create(frame->content_len + 64);
        if (runtime->term.inline_last_frame) {
            dynamic_buffer_clear(runtime->term.inline_last_frame);
            dynamic_buffer_append(runtime->term.inline_last_frame,
                                  frame->content, frame->content_len);
        }
    }
    if (plan->forget_frame && runtime->term.inline_last_frame)
        dynamic_buffer_clear(runtime->term.inline_last_frame);
}

/* Render the view and paint the frame: the reconcile step (commit
 * pass, view, probe) decides the frame, tui_term_plan() turns it into
 * terminal transitions against the tracked state, the executor
 * serializes them — and ONE delivery carries everything the paint
 * emits, including any nested paint a commit pass opened. A paint is
 * the unit of delivery; see the Paint section. */
void tui_runtime_flush(TuiRuntime *runtime)
{
    if (!runtime || !runtime->component || !runtime->model)
        return;

    runtime_paint_begin(runtime);
    RuntimeFrame frame;
    if (runtime_reconcile(runtime, &frame)) {
        TuiTermPlan plan;
        tui_term_plan(&runtime->term, &frame, &plan);
        runtime_execute_plan(runtime, &frame, &plan);
    }
    runtime_paint_end(runtime);
}

/* Execute a TuiCmd synchronously, outside the runtime's event loop.
 * Escape hatch for embedding scenarios; not for use inside update(). */
void tui_runtime_exec(TuiRuntime *runtime, TuiCmd *cmd)
{
    if (!runtime || !cmd)
        return;
    execute_cmd(runtime, cmd);
}

/* --- Message/Command scheduling API --- */

/* Post a message to the mailbox: it is delivered by the NEXT round —
 * the first dispatch of the following turn, the loop's wait being 0
 * while anything is queued. This is Elm's async delivery: a Msg
 * produced while handling an event is a future event, never a
 * re-entrant call; update() returns before it runs, and each
 * delivery paints in its own turn. A thread outside the loop does
 * not get its post seen by waiting — it declares its own source
 * (fill_io_sources, the subscription idiom) and posts from
 * on_io_ready, on the loop thread. */
void tui_runtime_post(TuiRuntime *runtime, TuiMsg msg)
{
    if (!runtime)
        return;

    /* Grow queue if full */
    if (runtime->msg_queue_count >= runtime->msg_queue_cap) {
        int new_cap =
            runtime->msg_queue_cap ? runtime->msg_queue_cap * 2 : QUEUE_INITIAL_CAP;
        TuiMsg *new_buf =
            (TuiMsg *)realloc(runtime->msg_queue, new_cap * sizeof(TuiMsg));
        if (!new_buf)
            return; /* OOM — drop the message */
        runtime->msg_queue = new_buf;
        runtime->msg_queue_cap = new_cap;
    }

    runtime->msg_queue[runtime->msg_queue_count++] = msg;
}

/* Defer a command to the mailbox, delivered by the next round like
 * post(); any resulting message flows back through update(). */
void tui_runtime_schedule(TuiRuntime *runtime, TuiCmd *cmd)
{
    if (!runtime || !cmd)
        return;

    /* Grow queue if full */
    if (runtime->cmd_queue_count >= runtime->cmd_queue_cap) {
        int new_cap =
            runtime->cmd_queue_cap ? runtime->cmd_queue_cap * 2 : QUEUE_INITIAL_CAP;
        TuiCmd **new_buf = (TuiCmd **)realloc(runtime->cmd_queue,
                                              new_cap * sizeof(TuiCmd *));
        if (!new_buf) {
            tui_cmd_free(cmd); /* OOM — free the command we own */
            return;
        }
        runtime->cmd_queue = new_buf;
        runtime->cmd_queue_cap = new_cap;
    }

    runtime->cmd_queue[runtime->cmd_queue_count++] = cmd;
}

/* One round of the mailbox: swap-and-process what the queues hold
 * NOW — once. Posts made during the round (an update's Cmd handler
 * posting) land in the fresh queues and are the NEXT round's: a post
 * is delivered by the following turn, never re-entered into the
 * update that posted it. Commands run before messages; both keep
 * FIFO order within the round.
 *
 * The loop calls this as its FIRST post-wait dispatch whenever
 * anything is queued (the wait is 0 while it is), so a post costs one
 * bare turn — the event loop is the scheduler Elm's runtime is. An
 * embedding consumer calls it once per its own turn; the
 * loop-thread-only posting contract is what makes the queue count a
 * safe ready bit. */
void tui_runtime_drain(TuiRuntime *runtime)
{
    if (!runtime)
        return;

    /* Snapshot and swap command queue */
    TuiCmd **snap_cmds = NULL;
    int snap_cmd_count = 0;

    if (runtime->cmd_queue_count > 0) {
        snap_cmds = runtime->cmd_queue;
        snap_cmd_count = runtime->cmd_queue_count;

        /* Install fresh empty queue */
        runtime->cmd_queue =
            (TuiCmd **)malloc(QUEUE_INITIAL_CAP * sizeof(TuiCmd *));
        runtime->cmd_queue_count = 0;
        runtime->cmd_queue_cap =
            runtime->cmd_queue ? QUEUE_INITIAL_CAP : 0;
    }

    /* Snapshot and swap message queue */
    TuiMsg *snap_msgs = NULL;
    int snap_msg_count = 0;

    if (runtime->msg_queue_count > 0) {
        snap_msgs = runtime->msg_queue;
        snap_msg_count = runtime->msg_queue_count;

        /* Install fresh empty queue */
        runtime->msg_queue =
            (TuiMsg *)malloc(QUEUE_INITIAL_CAP * sizeof(TuiMsg));
        runtime->msg_queue_count = 0;
        runtime->msg_queue_cap =
            runtime->msg_queue ? QUEUE_INITIAL_CAP : 0;
    }

    /* Nothing queued — the round is empty */
    if (snap_cmd_count == 0 && snap_msg_count == 0)
        return;

    /* Execute commands first (direct side effects) */
    for (int i = 0; i < snap_cmd_count; i++)
        execute_cmd(runtime, snap_cmds[i]);
    free(snap_cmds);

    /* Process messages through update() */
    for (int i = 0; i < snap_msg_count; i++) {
        tui_runtime_send(runtime, snap_msgs[i]);
        /* posted messages may own heap payloads (stream text,
         * paste buffers); free after dispatch, per the msg.h
         * ownership contract */
        tui_msg_free(&snap_msgs[i]);
    }
    free(snap_msgs);
}

/* The mailbox's ready bit: is a round owed? Queues are touched only
 * on the loop thread (the posting contract), so a plain count is the
 * scheduler's readiness — no descriptor, no race. */
static int runtime_mailbox_pending(TuiRuntime *runtime)
{
    return runtime->msg_queue_count > 0 || runtime->cmd_queue_count > 0;
}

/* Run the full event loop (blocking). Owns raw mode, signals, select().
 * Returns 0 on normal exit, -1 on error. */
int tui_runtime_run(TuiRuntime *runtime)
{
    if (!runtime)
        return -1;

#ifndef _WIN32
    /* Get initial terminal size and send to component */
    runtime_update_size(runtime);
    TuiMsg size_msg = { .type = TUI_MSG_WINDOW_SIZE,
                        .data.size = { .width = runtime->term_width,
                                       .height = runtime->term_height } };
    tui_runtime_send(runtime, size_msg);
    if (runtime->config.on_resize)
        runtime->config.on_resize(runtime->term_width,
                                  runtime->term_height,
                                  runtime->config.event_data);

    /* Enable raw mode if configured */
    if (runtime->config.raw_mode) {
        if (runtime_enable_raw_mode(runtime) < 0)
            return -1;
    }

    /* Install signal handlers (save old ones for restoration) */
    struct sigaction sa_winch, sa_int, old_winch, old_int;
    s_sigwinch_received = 0;
    s_sigint_received = 0;

    memset(&sa_winch, 0, sizeof(sa_winch));
    sa_winch.sa_handler = runtime_sigwinch_handler;
    sa_winch.sa_flags = SA_RESTART;
    sigaction(SIGWINCH, &sa_winch, &old_winch);

    memset(&sa_int, 0, sizeof(sa_int));
    sa_int.sa_handler = runtime_sigint_handler;
    sa_int.sa_flags = 0;
    sigaction(SIGINT, &sa_int, &old_int);

    /* Register for atexit safety */
    s_active_runtime = runtime;
    atexit(runtime_atexit_cleanup);

    /* Start terminal mode (alt screen, mouse, keyboard) */
    tui_runtime_start(runtime);
    tui_runtime_flush(runtime);

    /* Main event loop */
    while (runtime->running && !s_sigint_received) {
        /* Check for deferred SIGWINCH */
        if (s_sigwinch_received) {
            s_sigwinch_received = 0;
            runtime_update_size(runtime);
            TuiMsg ws_msg = {
                .type = TUI_MSG_WINDOW_SIZE,
                .data.size = { .width = runtime->term_width,
                               .height = runtime->term_height }
            };
            tui_runtime_send(runtime, ws_msg);
            if (runtime->config.on_resize)
                runtime->config.on_resize(runtime->term_width,
                                          runtime->term_height,
                                          runtime->config.event_data);
            /* The resize batch does not drain: a post it made is the
             * mailbox's, delivered by the next round (the wait below
             * is 0 while anything is queued). */
            tui_runtime_flush(runtime);
        }

        /* Fill the external-fd subscriptions for this wait (Elm
         * subscriptions in C idiom: re-declared every cycle, the
         * runtime waits on whatever the app currently wants — no
         * register/unregister lifecycle). Zeroed first: a fill that sets
         * only handle + flags must not inherit this frame's garbage in
         * `kind`, where any value but TUI_SRC_FD silently drops the
         * source from the wait set (see TuiFillIoSources). */
        TuiIoSource ext[TUI_IO_SOURCE_MAX];
        size_t ext_n = 0;
        nfds_t ext_idx[TUI_IO_SOURCE_MAX]; /* poll index per filled entry */
        memset(ext, 0, sizeof(ext));
        if (runtime->config.fill_io_sources) {
            ext_n = runtime->config.fill_io_sources(
                ext, TUI_IO_SOURCE_MAX, runtime->config.event_data);
            if (ext_n > TUI_IO_SOURCE_MAX)
                ext_n = TUI_IO_SOURCE_MAX;
        }

        /* Wait core: poll(2) — array-native for the subscription
         * slots, POLLOUT first-class, no FD_SETSIZE ceiling.
         * Slots: stdin, one per declared source.  On
         * POSIX every source is a descriptor (TUI_SRC_FD); a source
         * of any other kind is not waitable here and is skipped. */
        struct pollfd fds[1 + TUI_IO_SOURCE_MAX];
        nfds_t n_fds = 0;

        fds[n_fds].fd = STDIN_FILENO;
        fds[n_fds].events = POLLIN;
        fds[n_fds].revents = 0;
        nfds_t idx_stdin = n_fds++;

        for (size_t i = 0; i < ext_n; i++) {
            ext_idx[i] = (nfds_t)-1;
            if (ext[i].handle < 0 || ext[i].kind != TUI_SRC_FD)
                continue;
            fds[n_fds].fd = (int)ext[i].handle;
            fds[n_fds].events = 0;
            if (ext[i].flags & TUI_IO_READ)
                fds[n_fds].events |= POLLIN;
            if (ext[i].flags & TUI_IO_WRITE)
                fds[n_fds].events |= POLLOUT;
            fds[n_fds].revents = 0;
            ext_idx[i] = n_fds++;
        }

        /* The tick's deadline: the app's ETA to its next timed event
         * (-1: nothing armed, block without a tick). With no
         * get_tick_timeout_ms there is no deadline at all — the loop
         * owns no cadence of its own, so it blocks until a key, an
         * fd, the mailbox's ready bit or a signal. */
        int timeout_ms;
        if (runtime->config.get_tick_timeout_ms) {
            timeout_ms = runtime->config.get_tick_timeout_ms(
                runtime->config.event_data);
            if (timeout_ms < 0)
                timeout_ms = -1; /* Block indefinitely */
        } else {
            timeout_ms = -1;
        }
        long long tick_at_ms =
            timeout_ms >= 0 ? runtime_now_ms() + timeout_ms : -1;

        /* A parked lone ESC shortens the WAIT only: the tick keeps its
         * own deadline (tick_at_ms). */
        int wait_ms = timeout_ms;
        int esc_ms = tui_runtime_input_timeout_ms(runtime);
        if (esc_ms >= 0 && (wait_ms < 0 || esc_ms < wait_ms))
            wait_ms = esc_ms;

        /* The probe's deadline caps the wait (runtime_probe_wait_ms):
         * nacre's one deadline of its own, honored even when the app
         * declares nothing timed. */
        int probe_ms = runtime_probe_wait_ms(runtime);
        if (probe_ms >= 0 && (wait_ms < 0 || probe_ms < wait_ms))
            wait_ms = probe_ms;

        /* The mailbox's ready bit caps the wait to 0: a queued post
         * is a dispatch source of its own, so the loop must not sleep
         * on it. Delivery is the NEXT turn's round — prompt (a bare
         * poll(0)), never blocked, never re-entrant. */
        int mailbox = runtime_mailbox_pending(runtime);
        if (mailbox)
            wait_ms = 0;

        /* The post-wait batch: the mailbox round first (oldest owed
         * delivery), then everything the wait brought — stdin bytes,
         * external fds, the ESC expiry, the tick, the probe verdict.
         * All of it is painted by ONE flush at the bottom of this
         * iteration; no dispatched event crosses the next wait
         * unpainted, and per-dispatch flushes would publish, under
         * ConPTY, intermediate frames this same iteration overwrites
         * (each delivery is a presented frame). `dispatched` is the
         * batch's dirty flag: an iteration that dispatched nothing
         * delivers nothing. */
        int dispatched = 0;

        int ready = poll(fds, n_fds, wait_ms);

        if (ready < 0) {
            if (errno == EINTR)
                continue; /* Will check signal flags next iteration */
            break;        /* Real error */
        }

        /* The mailbox round — the first post-wait dispatch. Posts
         * made during it (an update's Cmd handler) land in the fresh
         * queues and are the round after THIS one: one round per
         * turn, the Elm scheduler's cadence. */
        if (mailbox) {
            tui_runtime_drain(runtime);
            dispatched = 1;
        }

        /* stdin ready. POLLHUP without POLLIN is a closed stdin with no
         * data left — still dispatch it so the read below observes EOF;
         * checking POLLIN alone spins the loop forever on a terminal
         * that went away. */
        if (ready > 0 &&
            (fds[idx_stdin].revents & (POLLIN | POLLHUP))) {
            unsigned char buf[STDIN_READ_BUF_SIZE];
            ssize_t n = read(STDIN_FILENO, buf, sizeof(buf));
            if (n > 0) {
                tui_runtime_process_input(runtime, buf, n);
                if (runtime->config.on_stdin_processed)
                    runtime->config.on_stdin_processed(
                        runtime->config.event_data);
                dispatched = 1; /* painted by the batch's one flush */
            } else if (n == 0) {
                /* EOF on stdin */
                break;
            } else if (errno != EAGAIN && errno != EWOULDBLOCK) {
                break; /* Read error */
            }
        }

        /* The terminal went quiet with an ESC parked: it was the key. A
         * batch just processed above re-armed the deadline, so this only
         * fires after a full quiet timeout. */
        dispatched |= tui_runtime_input_expire(runtime);

        /* External fds ready — one dispatch PER fd with activity.
         * POLLERR/POLLHUP/POLLNVAL arrive in revents even when not
         * requested (failed connect): dispatch READ|WRITE so the
         * app's write path learns of it. `ready` bits delivered are
         * masked to what the app declared for the fd. */
        if (ready > 0 && runtime->config.on_io_ready && ext_n > 0) {
            for (size_t i = 0; i < ext_n; i++) {
                if (ext_idx[i] == (nfds_t)-1)
                    continue;
                short rev = fds[ext_idx[i]].revents;
                /* Errors map to both bits; otherwise only what fired
                 * AND was declared. */
                unsigned fired = 0;
                if (rev & (POLLERR | POLLHUP | POLLNVAL))
                    fired = TUI_IO_READ | TUI_IO_WRITE;
                else {
                    if (rev & POLLIN)
                        fired |= TUI_IO_READ;
                    if (rev & POLLOUT)
                        fired |= TUI_IO_WRITE;
                }
                if (fired) {
                    runtime->config.on_io_ready(
                        ext[i].handle, fired & ext[i].flags,
                        runtime->config.event_data);
                    dispatched = 1; /* painted by the batch's one flush */
                }
            }
        }

        /* The tick is due when ITS deadline has passed (see
         * runtime_tick_due). The probe check that follows resolves a
         * probe whose deadline capped the wait — a terminal that
         * never answers must not hold the commit gate forever. A
         * probe settling HERE fired on_term_reply — a dispatch,
         * painted by the same flush. */
        dispatched |= runtime_tick_due(runtime, tick_at_ms);
        int probe_before = runtime->probe_state;
        tui_runtime_probe_check(runtime);
        if (probe_before == 2 && runtime->probe_state == 3)
            dispatched = 1;

        /* The batch's one paint: nothing dispatched above crosses the
         * next wait unpainted, and nothing undispatched is repainted.
         * Posts made above are NOT here — they are the next round's,
         * painted by their own turn. */
        if (dispatched)
            tui_runtime_flush(runtime);
    }

    /* An unresolved probe must still reach a verdict (the callback is a
     * guaranteed one-shot), so resolve conservatively on exit — the
     * deadline is irrelevant once the loop is gone: a terminal that
     * vanished (EOF) will never answer. */
    if (runtime->probe_state == 2) {
        runtime->probe_deadline_ms = 1; /* expire it */
        tui_runtime_probe_check(runtime);
    }

    /* Teardown */
    tui_runtime_stop(runtime);
    runtime_disable_raw_mode(runtime);
    s_active_runtime = NULL;

    /* Restore old signal handlers */
    sigaction(SIGWINCH, &old_winch, NULL);
    sigaction(SIGINT, &old_int, NULL);

    return 0;
#else
    /* Windows event loop using WaitForMultipleObjects.
     *
     * A background reader thread handles stdin. ReadFile on a console
     * input handle blocks until key events arrive, even though the
     * handle is signaled by WaitForMultipleObjects for non-key events
     * (focus changes, mode changes, resize). Blocking ReadFile in the
     * main loop starves other wait handles — notably the socket event,
     * so server data goes unread until the user presses a key. The
     * reader thread does the blocking read and signals a manual-reset
     * event when bytes are available; the main loop waits on that
     * event alongside the I/O-source events. */
    runtime_update_size_win(runtime);
    TuiMsg size_msg = { .type = TUI_MSG_WINDOW_SIZE,
                        .data.size = { .width = runtime->term_width,
                                       .height = runtime->term_height } };
    tui_runtime_send(runtime, size_msg);
    if (runtime->config.on_resize)
        runtime->config.on_resize(runtime->term_width,
                                  runtime->term_height,
                                  runtime->config.event_data);

    /* Enable raw mode if configured */
    if (runtime->config.raw_mode)
        runtime_enable_raw_mode_win(runtime);

    /* Create events */
    runtime->stdin_event = CreateEvent(NULL, TRUE, FALSE, NULL);
    runtime->stdin_consumed = CreateEvent(NULL, FALSE, FALSE, NULL);
    runtime->stdin_done = CreateEvent(NULL, TRUE, FALSE, NULL);
    InitializeCriticalSection(&runtime->stdin_lock);
    runtime->stdin_buf_len = 0;
    runtime->stdin_eof = 0;

    /* I/O-source pool: one WSAEVENT per socket slot, created once and
     * reused for the runtime's lifetime (rebound per cycle). A
     * TUI_SRC_HANDLE source is waited on directly, so it uses no slot
     * event. */
    for (int i = 0; i < TUI_IO_SOURCE_MAX; i++) {
        runtime->io_events[i] = WSACreateEvent();
        runtime->io_handles[i] = -1;
        runtime->io_flags[i] = 0;
        runtime->io_kinds[i] = -1;
    }
    runtime->io_count = 0;

    /* Start terminal mode */
    tui_runtime_start(runtime);
    tui_runtime_flush(runtime);

    /* Launch stdin reader thread */
    runtime->stdin_thread = CreateThread(NULL, 0, stdin_reader_thread,
                                         runtime, 0, NULL);

    while (runtime->running) {
        /* Budget: stdin + TUI_IO_SOURCE_MAX slots = 33
         * handles, well under MAXIMUM_WAIT_OBJECTS (64). */
        HANDLE handles[1 + TUI_IO_SOURCE_MAX];
        DWORD n_handles = 0;
        DWORD idx_stdin;
        DWORD idx_ext[TUI_IO_SOURCE_MAX];

        handles[n_handles] = runtime->stdin_event;
        idx_stdin = n_handles++;

        /* Fill the I/O-source subscriptions for this wait, then
         * reconcile: a socket slot whose (handle, flags, kind) changed
         * since last cycle is rebound via WSAEventSelect. A
         * TUI_SRC_HANDLE source is waited on directly — no binding,
         * no slot event. App-array reordering just triggers extra
         * rebinds — correct, negligible. Zeroed first, same contract as
         * the POSIX loop: unset fields mean TUI_SRC_FD / no handle. */
        TuiIoSource ext[TUI_IO_SOURCE_MAX];
        size_t ext_n = 0;
        /* A dispatch happened during the fill (the rebind drain
         * below): it must be painted BEFORE the wait, which may block
         * indefinitely. */
        int prewait = 0;
        memset(ext, 0, sizeof(ext));
        if (runtime->config.fill_io_sources) {
            ext_n = runtime->config.fill_io_sources(
                ext, TUI_IO_SOURCE_MAX, runtime->config.event_data);
            if (ext_n > TUI_IO_SOURCE_MAX)
                ext_n = TUI_IO_SOURCE_MAX;
        }

        for (size_t i = 0; i < ext_n; i++) {
            idx_ext[i] = (DWORD)-1;
            if (ext[i].handle < 0)
                continue;

            if (ext[i].kind != TUI_SRC_SOCKET) {
                /* A waitable HANDLE (or, on Windows, an FD the app
                 * wrapped): wait on it directly. The wait set's
                 * auto-reset semantics clear the event when it fires,
                 * so the app must re-declare it while work remains. */
                runtime->io_handles[i] = ext[i].handle;
                runtime->io_flags[i] = ext[i].flags;
                runtime->io_kinds[i] = ext[i].kind;
                idx_ext[i] = n_handles;
                handles[n_handles++] = (HANDLE)ext[i].handle;
                continue;
            }

            if (ext[i].handle != runtime->io_handles[i] ||
                ext[i].flags != runtime->io_flags[i] ||
                ext[i].kind != runtime->io_kinds[i]) {
                /* Rebind. WSAEventSelect implicitly flips the socket
                 * non-blocking — nevermore's async connect does that
                 * anyway; documented, not fought. FD_CLOSE is always
                 * armed so a failed connect can't be missed. */
                long mask = FD_CLOSE;
                if (ext[i].flags & TUI_IO_READ)
                    mask |= FD_READ;
                if (ext[i].flags & TUI_IO_WRITE)
                    mask |= FD_WRITE | FD_CONNECT;

                WSAEventSelect((SOCKET)ext[i].handle,
                               runtime->io_events[i], mask);
                runtime->io_handles[i] = ext[i].handle;
                runtime->io_flags[i] = ext[i].flags;
                runtime->io_kinds[i] = ext[i].kind;

                /* Data may have arrived between connect and this
                 * first binding. Drain any already-pending data. */
                if (WaitForSingleObject(runtime->io_events[i], 0) ==
                    WAIT_OBJECT_0) {
                    WSANETWORKEVENTS ne;
                    WSAEnumNetworkEvents((SOCKET)ext[i].handle,
                                         runtime->io_events[i], &ne);
                    unsigned ready = 0;
                    if (ne.lNetworkEvents & FD_READ)
                        ready |= TUI_IO_READ;
                    if (ne.lNetworkEvents & (FD_WRITE | FD_CONNECT))
                        ready |= TUI_IO_WRITE;
                    if (ne.lNetworkEvents & FD_CLOSE)
                        ready |= TUI_IO_READ | TUI_IO_WRITE;
                    if (runtime->config.on_io_ready && ready) {
                        runtime->config.on_io_ready(
                            ext[i].handle, ready & ext[i].flags,
                            runtime->config.event_data);
                        prewait = 1;
                    }
                }
            }
            idx_ext[i] = n_handles;
            handles[n_handles++] = runtime->io_events[i];
        }
        runtime->io_count = (int)ext_n;

        /* Retire slots that went away from the declaration (the fill
         * array shrank). NOTE: do NOT dissociate here when the old
         * socket merely moved to another slot — WSAEventSelect(fd, ev,
         * 0) drops the fd's association entirely, which would undo the
         * fresh binding in the slot it moved to. Only clear the
         * bookkeeping; a socket that is closed by the app releases its
         * association on close. A retired socket that stays open keeps
         * its (never-again-signaled) event association, which is
         * harmless: nothing waits on that slot. */
        for (int i = (int)ext_n; i < TUI_IO_SOURCE_MAX; i++) {
            runtime->io_handles[i] = -1;
            runtime->io_flags[i] = 0;
            runtime->io_kinds[i] = -1;
        }

        /* The pre-wait batch's one paint: data that arrived between
         * connect and the first binding was dispatched above, and no
         * dispatched event may cross the wait unpainted — the wait may
         * block indefinitely. Previously this dispatch was invisible
         * until the next keystroke. The batch does not drain: a post
         * it made is the mailbox's, delivered by this iteration's
         * round below (the ready bit caps the wait to 0). */
        if (prewait)
            tui_runtime_flush(runtime);

        /* The tick's deadline (see the Unix branch). With no
         * get_tick_timeout_ms there is no deadline at all — the loop
         * owns no cadence of its own, so it waits until stdin, an
         * I/O slot, the mailbox's ready bit or the probe's cap. */
        DWORD timeout_ms;
        if (runtime->config.get_tick_timeout_ms) {
            int ms = runtime->config.get_tick_timeout_ms(
                runtime->config.event_data);
            if (ms < 0)
                timeout_ms = INFINITE;
            else
                timeout_ms = (DWORD)ms;
        } else {
            timeout_ms = INFINITE;
        }
        long long tick_at_ms = timeout_ms == INFINITE
                                   ? -1
                                   : runtime_now_ms() + (long long)timeout_ms;

        /* A parked lone ESC shortens the WAIT only: the tick keeps its
         * own deadline (tick_at_ms). */
        DWORD wait_ms = timeout_ms;
        int esc_ms = tui_runtime_input_timeout_ms(runtime);
        if (esc_ms >= 0 && (wait_ms == INFINITE || (DWORD)esc_ms < wait_ms))
            wait_ms = (DWORD)esc_ms;

        /* The probe's deadline caps the wait (runtime_probe_wait_ms):
         * nacre's one deadline of its own, honored even when the app
         * declares nothing timed. */
        int probe_ms = runtime_probe_wait_ms(runtime);
        if (probe_ms >= 0 &&
            (wait_ms == INFINITE || (DWORD)probe_ms < wait_ms))
            wait_ms = (DWORD)probe_ms;

        /* The mailbox's ready bit caps the wait to 0 (see the Unix
         * branch): a queued post is a dispatch source of its own, and
         * delivery is the next turn's round. */
        int mailbox = runtime_mailbox_pending(runtime);
        if (mailbox)
            wait_ms = 0;

        /* The post-wait batch (see the Unix branch): the mailbox round
         * first, then everything the wait brought — painted by ONE
         * flush at the bottom of this iteration, gated on whether
         * anything dispatched. An idle iteration delivers nothing. */
        int dispatched = 0;

        DWORD wait = WaitForMultipleObjects(n_handles, handles, FALSE,
                                            wait_ms);

        /* The mailbox round — the FIRST post-wait dispatch, whichever
         * way the wait returned (a simultaneously-signaled stdin does
         * not outrank the older delivery; WaitForMultipleObjects
         * reports the handle, the round runs regardless). */
        if (mailbox) {
            tui_runtime_drain(runtime);
            dispatched = 1;
        }

        if (wait == WAIT_OBJECT_0 + idx_stdin) {
            /* Stdin data available from reader thread */
            EnterCriticalSection(&runtime->stdin_lock);
            ResetEvent(runtime->stdin_event);
            if (runtime->stdin_eof) {
                LeaveCriticalSection(&runtime->stdin_lock);
                break;
            }
            size_t bytes = runtime->stdin_buf_len;
            unsigned char buf[256];
            if (bytes > 0)
                memcpy(buf, runtime->stdin_buf, bytes);
            runtime->stdin_buf_len = 0;
            LeaveCriticalSection(&runtime->stdin_lock);

            if (bytes > 0) {
                tui_runtime_process_input(runtime, buf, bytes);
                if (runtime->config.on_stdin_processed)
                    runtime->config.on_stdin_processed(
                        runtime->config.event_data);
                dispatched = 1; /* painted by the batch's one flush */
            }
            /* Tell reader thread we consumed the data — it can read more */
            SetEvent(runtime->stdin_consumed);
        } else if (wait != WAIT_TIMEOUT && wait < WAIT_OBJECT_0 + n_handles) {
            /* An I/O slot signaled — find which one and dispatch PER
             * source. A socket slot maps its network events to ready
             * bits (WSAEnumNetworkEvents clears the internal network
             * event record and re-arms the event object; WSAResetEvent
             * alone would leave the record uncleared, so later data
             * arrivals would NOT re-trigger). A HANDLE slot is
             * auto-reset by the wait itself, so its declared bits are
             * the ready set. */
            for (size_t i = 0; i < ext_n; i++) {
                if (idx_ext[i] == (DWORD)-1 ||
                    wait != WAIT_OBJECT_0 + idx_ext[i])
                    continue;
                if (ext[i].kind == TUI_SRC_SOCKET) {
                    WSANETWORKEVENTS ne;
                    WSAEnumNetworkEvents((SOCKET)ext[i].handle,
                                         runtime->io_events[i], &ne);
                    unsigned ready = 0;
                    if (ne.lNetworkEvents & FD_READ)
                        ready |= TUI_IO_READ;
                    if (ne.lNetworkEvents & (FD_WRITE | FD_CONNECT))
                        ready |= TUI_IO_WRITE;
                    if (ne.lNetworkEvents & FD_CLOSE)
                        ready |= TUI_IO_READ | TUI_IO_WRITE;
                    if (runtime->config.on_io_ready && ready) {
                        runtime->config.on_io_ready(
                            ext[i].handle, ready & ext[i].flags,
                            runtime->config.event_data);
                        dispatched = 1;
                    }
                } else {
                    if (runtime->config.on_io_ready && ext[i].flags) {
                        runtime->config.on_io_ready(
                            ext[i].handle, ext[i].flags,
                            runtime->config.event_data);
                        dispatched = 1;
                    }
                }
                break;
            }
        }

        /* Quiet with an ESC parked: it was the key (see the Unix branch). */
        dispatched |= tui_runtime_input_expire(runtime);

        /* The tick is due when ITS deadline has passed (see the Unix
         * branch). The probe check that follows resolves a probe whose
         * deadline capped the wait. A probe settling HERE fired
         * on_term_reply — a dispatch, painted by the same flush. */
        dispatched |= runtime_tick_due(runtime, tick_at_ms);
        int probe_before = runtime->probe_state;
        tui_runtime_probe_check(runtime);
        if (probe_before == 2 && runtime->probe_state == 3)
            dispatched = 1;

        /* The batch's one paint (see the Unix branch): nothing
         * dispatched above crosses the next wait unpainted, and
         * nothing undispatched is repainted. Posts made above are NOT
         * here — they are the next round's, painted by their own
         * turn. */
        if (dispatched)
            tui_runtime_flush(runtime);
    }

    /* Guaranteed one-shot verdict (see the Unix branch): a vanished
     * terminal will never answer, so the deadline is irrelevant here. */
    if (runtime->probe_state == 2) {
        runtime->probe_deadline_ms = 1;
        tui_runtime_probe_check(runtime);
    }

    /* Teardown: stop the reader thread. It is normally parked in a
     * blocking ReadFile, which stdin_done cannot interrupt — the thread
     * only looks at that event before its next read — so cancel the
     * pending I/O. ONE cancel is not enough: a runtime that quits on its
     * first iteration tears down in under a millisecond (an app whose
     * tick is due now), and a cancel that lands before the thread has
     * issued its read cancels nothing — the thread then parks in a read
     * nobody will interrupt. So signal stdin_done, then cancel and wait
     * until the thread has actually exited. Without this the thread
     * outlives the runtime and keeps the app's stdin handle busy:
     * whoever closes that handle next blocks in CloseHandle until the
     * pipe's write end goes away (the 2026-09-22 CI hang in
     * test_handle_source_dispatch, which came back through this window
     * on the v0.11.2 run once the tick deadline made teardown fast). */
    SetEvent(runtime->stdin_done);
    if (runtime->stdin_thread) {
        for (int waited = 0; waited < 2000; waited += 10) {
            CancelSynchronousIo(runtime->stdin_thread);
            if (WaitForSingleObject(runtime->stdin_thread, 10) ==
                WAIT_OBJECT_0)
                break;
        }
        CloseHandle(runtime->stdin_thread);
        runtime->stdin_thread = NULL;
    }

    tui_runtime_stop(runtime);
    runtime_disable_raw_mode_win(runtime);

    for (int i = 0; i < TUI_IO_SOURCE_MAX; i++) {
        if (runtime->io_events[i]) {
            WSACloseEvent(runtime->io_events[i]);
            runtime->io_events[i] = NULL;
        }
        runtime->io_handles[i] = -1;
        runtime->io_flags[i] = 0;
    }
    runtime->io_count = 0;

    if (runtime->stdin_event) {
        CloseHandle(runtime->stdin_event);
        runtime->stdin_event = NULL;
    }

    if (runtime->stdin_consumed) {
        CloseHandle(runtime->stdin_consumed);
        runtime->stdin_consumed = NULL;
    }

    if (runtime->stdin_done) {
        CloseHandle(runtime->stdin_done);
        runtime->stdin_done = NULL;
    }

    DeleteCriticalSection(&runtime->stdin_lock);

    return 0;
#endif
}

/* Get current terminal width */
int tui_runtime_get_width(TuiRuntime *runtime)
{
    return runtime ? runtime->term_width : 0;
}

/* Get current terminal height */
int tui_runtime_get_height(TuiRuntime *runtime)
{
    return runtime ? runtime->term_height : 0;
}
