/* runtime.h - Runtime and event loop for nacre TUI library
 *
 * The runtime handles:
 * - Terminal setup/teardown (raw mode, alternate screen)
 * - Reading input and parsing to messages
 * - Executing commands
 * - Rendering views
 *
 * Two usage modes:
 * 1. tui_runtime_run() — owns the event loop, raw mode, signals (Bubbletea-style)
 * 2. Lower-level functions — caller owns the event loop and calls process_input/flush
 */

#ifndef NACRE_RUNTIME_H
#define NACRE_RUNTIME_H

#include "cmd.h"
#include "component.h"
#include "dynamic_buffer.h"
#include "input_parser.h"
#include "msg.h"
#include "terminal_profile.h"

#include <stdio.h>

#ifndef _WIN32
#include <termios.h>
#else
#include <winsock2.h>
#include <windows.h>
#endif

/* Forward declaration */
typedef struct TuiRuntime TuiRuntime;

/* Forward declaration: streaming transcript component (stream.h). */
typedef struct TuiTranscript TuiTranscript;

/* Callback for commands the runtime doesn't handle natively */
typedef void (*TuiCmdHandler)(TuiCmd *cmd, void *user_data);

/* ---- I/O sources (Elm subscriptions, C idiom) ----
 *
 * The app declares its live I/O sources BEFORE EVERY WAIT via a fill
 * callback; the runtime reconciles the diff (rebinds what changed).
 * Interest/connection changes need no register/unregister call — just
 * return a different set next time. This is Elm's
 * `subscriptions : Model -> Sub Msg` spelled as a pull callback:
 * "model, what do you want now".
 *
 * A SOURCE is (handle, kind, flags). The kind says what `handle`
 * names and therefore HOW the platform can wait on it; the POSIX loop
 * treats every source as a pollable descriptor, so only Windows
 * consults the kind. This is the seam that lets an app hand the loop
 * something that is NOT a socket — a pipe's readiness event, say —
 * without the loop knowing how that readiness is produced. */

/* What `handle` names. */
#define TUI_SRC_FD     0 /* a POSIX file descriptor (poll) */
#define TUI_SRC_SOCKET 1 /* a Windows SOCKET (WSAEventSelect readiness) */
#define TUI_SRC_HANDLE 2 /* a Windows waitable HANDLE (signaled = ready) */

/* Per-source interest flags. */
#define TUI_IO_READ  (1u << 0) /* readable / EOF (a closed peer IS readable) */
#define TUI_IO_WRITE (1u << 1) /* pending connect finished (writable =   \
                                * completion signal), or send buffer has \
                                * room again */

#ifndef TUI_IO_SOURCE_MAX
#define TUI_IO_SOURCE_MAX 32
#endif

/* One declared I/O source: the object to wait on, what to wait for,
 * and how the platform should wait. */
typedef struct TuiIoSource
{
    intptr_t handle; /* fd / SOCKET / HANDLE; < 0 = no entry (rest of
                      * struct ignored). POSIX: an int fd. */
    unsigned flags;  /* TUI_IO_READ / TUI_IO_WRITE / both */
    int kind;        /* TUI_SRC_FD / TUI_SRC_SOCKET / TUI_SRC_HANDLE
                      * (0 = TUI_SRC_FD, so a zero-initialized struct is
                      * a plain descriptor) */
} TuiIoSource;

/* Fill `out` with the sources to wait on this cycle, at most `cap`.
 * Return the number filled (<= cap). Called before EVERY wait: the
 * app re-declares its live set each cycle — connections or interests
 * that went away simply stop being returned; new ones appear. This is
 * the subscriptions function (see above). Zero = nothing to wait on.
 *
 * The array the runtime hands you is ZEROED before each call, so a fill
 * may set only the fields it means (handle + flags) and leave `kind` at
 * TUI_SRC_FD. Set `kind` explicitly only for a Windows SOCKET or HANDLE.
 *
 * Consumer obligations:
 * - Spurious wakeups are allowed; re-check state (getsockopt(SO_ERROR)
 *   after connect completes, EAGAIN-safe reads/writes).
 * - Clear TUI_IO_WRITE when drained: a perpetually-writable idle source
 *   with WRITE declared busy-loops the runtime.
 * - Do not declare the same handle twice across slots (undefined).
 * - EOF is readable — a closed peer must be dispatched READ.
 * - TUI_SRC_HANDLE sources must be auto-reset events (or events the app
 *   resets itself): the loop resets nothing it did not create. A
 *   manual-reset event left signaled wakes the loop forever. */
typedef size_t (*TuiFillIoSources)(TuiIoSource *out, size_t cap,
                                   void *user_data);

/* Dispatched once PER source with activity, carrying everything that
 * fired on that source. `ready` contains only bits the app declared
 * for that source (a failed connect is dispatched READ|WRITE so the
 * app's write path learns of it). `handle` is the same value the fill
 * returned. Runs on the loop thread only; reach update() via
 * tui_runtime_post from inside. */
typedef void (*TuiOnIoReady)(intptr_t handle, unsigned ready,
                             void *user_data);

/* Callback: the deadline named by TuiGetTickTimeoutMs has arrived.
 * A tick is a PAIR: on_tick names the event, get_tick_timeout_ms
 * names when. The loop owns no cadence of its own — with no
 * get_tick_timeout_ms installed, on_tick is never due. */
typedef void (*TuiOnTick)(void *user_data);

/* Return the ETA in ms to the next on_tick, or -1 to block with no
 * tick. 0 is DUE NOW: it is dispatched in the same iteration, never
 * substituted with a default interval. The ETA is re-asked every
 * iteration and turned into an absolute deadline, so an early wake
 * for an fd, a key or the ESC deadline neither moves nor fires the
 * tick — it must be the time LEFT, not a fresh period, or every early
 * wake would push the deadline out. */
typedef int (*TuiGetTickTimeoutMs)(void *user_data);

/* Callback: terminal resized (width, height already updated in runtime) */
typedef void (*TuiOnResize)(int width, int height, void *user_data);

/* Callback: called after stdin input is processed through the runtime */
typedef void (*TuiOnStdinProcessed)(void *user_data);

/* Synchronized output (DECSET 2026): whether each paint is wrapped in
 * the begin/end pair so the terminal presents it as one frame. */
typedef enum
{
    TUI_SYNC_OUTPUT_AUTO = 0, /* the environment hint or the probe's answer */
    TUI_SYNC_OUTPUT_OFF,      /* never bracket */
    TUI_SYNC_OUTPUT_ON        /* always bracket */
} TuiSyncOutput;

/* Callback: the terminal capability probe reached its verdict — a
 * profile arrived, or the deadline passed (see terminal_profile.h).
 * Fires exactly once per probe, on the loop thread. The profile is
 * borrowed and lives as long as the runtime. Components then commit
 * any content that was gated on capability (e.g. IMAGE blocks) by
 * posting a message; they must not commit from inside this callback. */
typedef void (*TuiOnTermReply)(const struct TuiTerminalProfile *profile,
                               void *user_data);

/* Callback: handle a clipboard-copy command. If installed, the runtime calls
 * this instead of emitting OSC 52 to the output. Useful when running inside
 * a terminal that does not implement OSC 52 (notably VTE-based terminals
 * such as GNOME Terminal, XFCE, Terminator), where the app should shell out
 * to xclip / wl-copy / pbcopy or use another mechanism.
 *
 * The text is owned by the runtime (do not free). */
typedef void (*TuiClipboardHandler)(const char *text, size_t len,
                                    void *user_data);

/* Runtime configuration.
 *
 * Bubbletea v2 alignment: terminal-mode flags (alt screen, mouse,
 * keyboard enhancements, cursor visibility) are no longer set here.
 * Components declare them on the TuiView returned from view() and the
 * runtime reconciles each frame. */
typedef struct TuiRuntimeConfig
{
    int raw_mode;              /* Enable raw terminal mode */
    FILE *output;              /* Output target (NULL = stdout) */
    TuiCmdHandler cmd_handler; /* App command callback */
    void *cmd_handler_data;    /* Callback context */

    /* The terminal's cell-width model (see unicode.h). AUTO (zero)
     * resolves from the startup environment before the component's
     * init() runs — see terminal_profile.h for the grammar. An explicit
     * value overrides detection, which is the escape hatch for a
     * terminal whose identity is not visible (kitty over ssh without
     * the ssh kitten, an unusual terminfo override).
     *
     * The model is pinned for the runtime's lifetime: it decides the
     * geometry of committed scrollback, so it must not change after
     * the first byte is emitted. */
    TuiWidthModel width_model;

    /* Wrap every paint in DECSET 2026 so the terminal presents it as one
     * frame. AUTO (zero) brackets when the environment names a terminal
     * that supports it (tui_sync_output_detect, only when the output is
     * a terminal) or the probe's DECRQM answer says so. OFF and ON are
     * the escape hatches for an embedding that knows better. */
    TuiSyncOutput sync_output;

    /* How long the terminal gets to answer the capability probe before
     * the verdict is whatever arrived plus the environment hints
     * (terminal_profile.h). The deadline caps the event loop's wait,
     * so it holds even when the app declares nothing timed. 0 =
     * TUI_TERM_PROBE_TIMEOUT_MS, so a zeroed config keeps the default.
     * A NEGATIVE value arms no deadline at
     * all: the probe stays outstanding until the host ends it with
     * tui_runtime_probe_settle() — the shape a harness takes when it
     * feeds the terminal's own replies, because a self-resolving
     * deadline would settle the probe on whichever flush came first
     * rather than when the answer arrived. The transcript's commit gate
     * settles such a probe rather than hold an IMAGE unit forever. */
    int probe_timeout_ms;

    /* Event loop callbacks (used by tui_runtime_run) */
    TuiFillIoSources fill_io_sources;        /* Declare I/O sources (per wait) */
    TuiOnIoReady on_io_ready;                /* Per-source: (handle, bits) fired */
    TuiOnTick on_tick;                       /* Tick at the app's deadline */
    TuiGetTickTimeoutMs get_tick_timeout_ms; /* Dynamic tick timeout */
    TuiOnResize on_resize;                   /* Terminal resized */
    TuiOnStdinProcessed on_stdin_processed;  /* After stdin processed */
    TuiOnTermReply on_term_reply;            /* Capability probe resolved */
    void *event_data;                        /* Context pointer for event callbacks */

    /* Clipboard override. If non-NULL, the runtime calls this for
     * TUI_CMD_CLIPBOARD_COPY instead of emitting OSC 52. */
    TuiClipboardHandler clipboard_handler;
    void *clipboard_handler_data;

    /* Cap on one OSC 5522 clipboard transfer, in bytes. 0 = 16 MiB. */
    size_t clipboard_max_bytes;
} TuiRuntimeConfig;

/* Tracked terminal state — what the runtime believes the terminal has
 * been told. Every frame's TuiView is diffed against this to decide
 * which transitions a paint emits; the runtime holds it as
 * TuiRuntime.term. All fields keep the value the last paint left (or 0
 * before the first one), never the value the next frame wants — the
 * reconcile step reads the view, the paint updates this after emitting.
 *
 * The eventual shape this feeds is the frame planner: a pure function
 * from (this state, the frame's declarations) to the transitions a paint
 * executes plus the next state. Keeping the group named is step one of
 * that. */
typedef struct TuiTermState
{
    /* Screen */
    int in_alt_screen;  /* 1 = alternate buffer is current */
    int in_inline_mode; /* 1 if last flush was inline mode */

    /* Input modes, as pushed to the terminal. */
    TuiMouseMode cur_mouse_mode;
    TuiKeyboardEnhancements cur_kbd_enhancements;
    int cur_bracketed_paste;
    int cur_clipboard_events; /* 1 = OSC 5522 paste events are on */
    /* Cursor visibility as the terminal has it: 1 visible, 0 hidden, -1
     * not established (no frame yet, or a screen-buffer swap since the
     * last one). Edge-triggered like the modes above; see the
     * visibility edges in the frame planner (tui_term_plan). */
    int cur_cursor_visible;

    /* Inline frame geometry — the last inline frame's extent. */
    int inline_lines_rendered; /* lines drawn last frame in inline mode */
    int inline_cursor_row;     /* 0-indexed row where cursor was placed */
    /* Last inline frame's rendered bytes + cursor column, captured per
     * inline flush. A terminal WIDTH change re-wraps (reflows) the drawn
     * lines to the new width, so the frame then spans a different number
     * of PHYSICAL rows than inline_lines_rendered recorded (kitty and
     * portty reflow; xterm does not). The next flush uses this to erase
     * the OLD frame reflow-aware instead of stranding its top rows.
     * NULL/0 before the first inline flush. Runtime-owned. */
    DynamicBuffer *inline_last_frame;
    int inline_last_width;
    int inline_last_cursor_col;
    /* Inline transcript partial row (byte-granular commits end
     * mid-row): the seam can extend the open row on the next write.
     * inline_partial_cols is the display column of the row's end;
     * zero/off when no row is open. */
    int inline_partial_open;
    int inline_partial_cols;
} TuiTermState;

/* Runtime state */
struct TuiRuntime
{
    TuiComponent *component; /* Component interface */
    TuiModel *model;         /* Current model state */
    TuiInputParser *parser;  /* Input parser */
    DynamicBuffer *view_buf; /* Buffer for view rendering */
    TuiRuntimeConfig config; /* Runtime configuration */
    FILE *output;            /* Resolved output target */
    int running;             /* Whether runtime is running */
    int quit_requested;      /* Quit has been requested */
    int started;             /* Idempotent start/stop guard */
    int term_width;          /* Current terminal width */
    int term_height;         /* Current terminal height */

    /* Cell-width model installed before the component's init(). The
     * runtime pins the ambient model while it is alive and restores
     * prev_width_model on free. owns_width_model_pin is 0 when another
     * live runtime already held the pin (this runtime joins its model
     * rather than measuring with a different one). */
    TuiWidthModel width_model;
    TuiWidthModel prev_width_model;
    int owns_width_model_pin;

    /* Tracked terminal state — diffed against TuiView each flush.
     * See TuiTermState above; the field-by-field reasoning lives there. */
    TuiTermState term;
    /* Monotonic time (ms) at which a parked lone ESC becomes the Escape
     * key; 0 when none is parked. Re-armed on every input batch. */
    long long esc_deadline_ms;
#ifndef _WIN32
    struct termios orig_termios; /* Saved terminal settings */
    int raw_mode_active;         /* Raw mode currently enabled */
#else
    DWORD orig_input_mode;  /* Saved console input mode (real console) */
    DWORD orig_output_mode; /* Saved console output mode */
    int is_pty;             /* 1 = ConPTY/pipe, 0 = real console */
    int raw_mode_active;    /* Console modes currently set by us */
    /* I/O-source subscription pool: one WSAEVENT per socket slot,
     * reused across waits. Each cycle the fill callback declares up to
     * TUI_IO_SOURCE_MAX sources; the runtime waits on a socket slot's
     * WSAEVENT (bound via WSAEventSelect) or, for a TUI_SRC_HANDLE
     * source, on the app's own (auto-reset) handle directly. A socket
     * slot whose (handle, flags) differs from last cycle is rebound —
     * the rebind is the reconcile diff. FD_CLOSE is always armed so a
     * failed connect can't be missed. */
    HANDLE io_events[TUI_IO_SOURCE_MAX];
    intptr_t io_handles[TUI_IO_SOURCE_MAX]; /* Last handle bound per slot */
    unsigned io_flags[TUI_IO_SOURCE_MAX];   /* Last flags bound per slot */
    int io_kinds[TUI_IO_SOURCE_MAX];        /* Kind bound per slot */
    int io_count;                           /* Slots bound last cycle (0 = none) */
    /* Stdin reader thread: ReadFile on a console handle blocks for
     * non-key events (focus, resize) even when WaitForMultipleObjects
     * signals it. A background thread does the blocking read and
     * signals stdin_event when actual bytes arrive, so the main loop
     * can wait on stdin_event alongside socket_event without starving. */
    HANDLE stdin_thread;
    HANDLE stdin_event;    /* Manual-reset, signaled when data is ready */
    HANDLE stdin_consumed; /* Auto-reset, signaled by main loop after consuming */
    HANDLE stdin_done;     /* Manual-reset, signaled to stop the thread */
    CRITICAL_SECTION stdin_lock;
    unsigned char stdin_buf[256]; /* Buffered data from reader thread */
    size_t stdin_buf_len;         /* Valid bytes in stdin_buf */
    int stdin_eof;                /* Set when ReadFile returns 0 bytes */
#endif

    /* Message queue (for tui_runtime_post) */
    TuiMsg *msg_queue;
    int msg_queue_count;
    int msg_queue_cap;

    /* Attached streaming transcript (see tui_runtime_set_transcript).
     * Not owned. The commit pass runs at the top of tui_runtime_flush. */
    TuiTranscript *transcript;
    int committing; /* re-entrancy guard for the commit pass */

    /* --- Paint: the emit/deliver transaction ------------------------
     *
     * A PAINT is the runtime's unit of terminal work and its unit of
     * DELIVERY: everything one public entry point emits (tui_runtime_flush,
     * tui_runtime_transcript_write, clear/finish_inline, start/stop)
     * reaches the terminal in ONE write. paint_depth > 0 while a paint is
     * open; nested paints — the commit pass's transcript_write, its nested
     * live repaint — join the enclosing paint and deliver nothing
     * themselves. The outermost close is the single delivery.
     *
     * This is a correctness property, not an optimization: under ConPTY
     * the presentation boundary IS the write boundary, so a paint that
     * delivers more than once publishes its intermediate cursor positions
     * as frames of their own (the "caret hop"). Note that this is
     * DELIVERY atomicity, distinct from the GEOMETRY atomicity of
     * tui_runtime_transcript_write (erase + write + repaint share one
     * baseline) — conflating the two is how the bug shipped. See the
     * Paint section in runtime.c. */
    int paint_depth;               /* >0: a paint is open; interior emits
                                    * buffer instead of delivering */
    DynamicBuffer *out_stage;      /* bytes staged for the open paint */
    int out_bracketed;             /* out_stage opens with the 2026 begin marker */
    int sync_env_hint;             /* the environment names a 2026 terminal */
    unsigned long out_write_count; /* deliveries (writes pushed to the
                                    * terminal), for tests asserting the
                                    * boundary rather than byte content */

    /* Terminal capability probe (see terminal_profile.h).
     *
     * probe_state: 0 = idle, 1 = declared and about to be emitted,
     * 2 = outstanding (replies claimed, deadline armed),
     * 3 = resolved (callback fired).
     * probe_deadline_ms is a monotonic absolute time (0 = not armed). */
    TuiTerminalProfile profile;
    int probe_state;
    long long probe_deadline_ms;

    /* Command queue (for tui_runtime_schedule) */
    TuiCmd **cmd_queue;
    int cmd_queue_count;
    int cmd_queue_cap;
};

/* Create runtime with component
 *
 * Parameters:
 *   component: Component interface (init/update/view/free)
 *   config: Optional configuration (NULL for defaults)
 *
 * Returns: New runtime, or NULL on failure
 */
TuiRuntime *tui_runtime_create(TuiComponent *component, void *component_config,
                               const TuiRuntimeConfig *runtime_config);

/* Free runtime and associated resources */
void tui_runtime_free(TuiRuntime *runtime);

/* Process a single message through the runtime
 *
 * Parameters:
 *   runtime: Runtime state
 *   msg: Message to process
 *
 * Returns: 1 if should continue, 0 if should quit
 */
int tui_runtime_send(TuiRuntime *runtime, TuiMsg msg);

/* Process raw input bytes
 *
 * Parameters:
 *   runtime: Runtime state
 *   input: Input bytes
 *   len: Number of bytes
 *
 * Returns: 1 if should continue, 0 if should quit
 */
int tui_runtime_process_input(TuiRuntime *runtime, const unsigned char *input,
                              size_t len);

/* How long a lone ESC waits for the rest of a sequence before it is the
 * Escape key. Long enough for a sequence split across reads (ssh), short
 * enough to feel instant (neovim's ttimeoutlen is 50). */
#define TUI_ESC_TIMEOUT_MS 50

/* Milliseconds until a parked lone ESC must be settled as the Escape key
 * (TUI_ESC_TIMEOUT_MS after the last input), or -1 when none is parked.
 * tui_runtime_run() folds this into its wait; a caller driving its own
 * loop does the same and calls tui_runtime_input_expire() when it hits 0. */
int tui_runtime_input_timeout_ms(TuiRuntime *runtime);

/* Deliver a parked lone ESC as TUI_KEY_ESCAPE if its deadline has passed.
 * Returns 1 if it delivered a key (the caller should flush). */
int tui_runtime_input_expire(TuiRuntime *runtime);

/* Render current state to buffer
 *
 * Parameters:
 *   runtime: Runtime state
 *
 * Returns: Rendered view as string (owned by runtime, do not free)
 */
const char *tui_runtime_render(TuiRuntime *runtime);

/* Get the current model */
TuiModel *tui_runtime_model(TuiRuntime *runtime);

/* Check if runtime should quit */
int tui_runtime_should_quit(TuiRuntime *runtime);

/* Request runtime to quit */
NACRE_DEPRECATED("return tui_cmd_quit() from update() instead")
void tui_runtime_quit(TuiRuntime *runtime);

/* Start terminal mode: enter alt screen, enable mouse/keyboard per config */
void tui_runtime_start(TuiRuntime *runtime);

/* Stop terminal mode: reverse of start */
void tui_runtime_stop(TuiRuntime *runtime);

/* Finish inline mode: move cursor past all rendered content and write
 * \r\n so application output appears below the input. Resets
 * inline_lines_rendered and inline_cursor_row to 0 so the next flush
 * renders on a fresh line. Called before writing output directly. */
void tui_runtime_finish_inline(TuiRuntime *runtime);

/* Clear inline frame: erase the rendered frame in place (cursor-up to
 * frame row 0, EL each rendered row) and leave the cursor at frame
 * row 0, col 0 — the area the frame occupied is free for direct
 * application output, which overwrites it instead of abandoning stale
 * frame lines in the scrollback. inline_lines_rendered is KEPT so the
 * next flush's stale-line erase still wipes leftover blank rows; only
 * the cursor row resets. No-op before the first inline flush. */
void tui_runtime_clear_inline(TuiRuntime *runtime);

/* Transcript write: the ATOMIC inline-print seam — erase the live
 * frame in place, write whole transcript lines (each ending \r\n)
 * over the erased area, and re-render the live region below them in
 * the same call. This is the correct way to print scrollback lines
 * while an inline frame is live: the erase, the write, and the
 * repaint share one geometry baseline, so no interleaving (a second
 * print, an event-loop step between the write and the next flush)
 * can strand frame rows in the scrollback. Bytes must be line-safe
 * (every line \r\n-terminated); keep partial lines in the live
 * region. See also tui_runtime_clear_inline for the erase-only form.
 *
 * Partial-row extension (byte-granular transcripts): when `bytes`
 * does NOT end on a row terminator, the last written row stays OPEN
 * and the next transcript_write moves back up and continues it —
 * one call, one geometry baseline, same atomicity family. The
 * transcript component drives this via its commit pass; direct
 * callers should end with \r\n.
 *
 * `replace_open_row` makes the bytes REPLACE that open row instead of
 * extending it (a terminal's carriage return: see
 * tui_msg_stream_text / TUI_STREAM_TERMINAL in stream.h, whose commit
 * pass is the caller). The row a previous write left open is erased (the
 * cursor goes back up its rows, to its first column, and clears to the
 * end of the screen: the frame below it is already erased) and the bytes
 * are written from there, in the same one-call, one-baseline, one-write
 * paint as every transcript write. The open row's column count restarts
 * from 0. With no open row (or outside inline mode) the argument does
 * nothing and the write is an ordinary one.
 *
 * The rows to go back up are derived from the row's display columns and
 * the terminal width, the arithmetic extending a row already trusts; a
 * row that scrolled off the top of the screen cannot be reached, and the
 * terminal clamps the move there. A wide glyph that wraps early at the
 * right edge can make a real terminal use one row more than the count
 * (the extend path shares that edge; both would need a width-aware wrap
 * model to fix).
 *
 * DELIVERY-atomic as well: this whole call — erase, bytes, and the
 * nested live repaint — leaves in exactly ONE write (a paint; see the
 * paint fields on TuiRuntime). Geometry atomicity alone does not save
 * the caret under ConPTY, where each write is presented as its own
 * frame. */
void tui_runtime_transcript_write(TuiRuntime *runtime, const char *bytes,
                                  size_t len, int replace_open_row);

/* Attach a streaming transcript (stream.h) to the runtime. The
 * transcript's commit pass then runs at the top of every
 * tui_runtime_flush: all emission units staged since the last flush
 * reach the scrollback through exactly ONE transcript_write (one
 * geometry baseline per batch). The runtime does not own the
 * transcript; pass NULL to detach. Inline mode only. */
void tui_runtime_set_transcript(TuiRuntime *runtime, TuiTranscript *transcript);

/* Resolve the outstanding capability probe now, conservatively, and
 * fire on_term_reply if it has not fired yet. Called by the runtime
 * itself when the probe's deadline caps the wait and on teardown;
 * exposed because embedding consumers that drive their own event loop
 * must call it from their own timer, exactly as they call
 * tui_runtime_drain() themselves. */
void tui_runtime_probe_check(TuiRuntime *runtime);

/* Guarantee a profile verdict right now (conservative resolution if no
 * probe is outstanding). The transcript commit gate calls this when it
 * is holding an IMAGE unit, so a gated batch can never deadlock against
 * a probe the component forgot to declare — or against one whose host
 * armed no deadline (probe_timeout_ms < 0): that one is settled with
 * whatever has arrived. */
void tui_runtime_probe_ensure(TuiRuntime *runtime);

/* End the probe now with whatever the terminal has answered so far,
 * exactly as the deadline would — the host's verb where the clock had
 * one. Fires on_term_reply once; a no-op once the probe has a verdict
 * (and on a probe that never started). Under probe_timeout_ms < 0 this
 * is the only thing that ends the probe, so a host that arms no
 * deadline must call it, from wherever it knows no further reply is
 * coming: after feeding the terminal's answers itself, or on EOF. */
void tui_runtime_probe_settle(TuiRuntime *runtime);

/* Terminal capability profile accessor. The profile lives in
 * terminal_profile.h; declared here so runtime.h clients get it
 * without an extra include. Never NULL; `resolved` says whether the
 * probe reached its verdict. */
const TuiTerminalProfile *tui_runtime_terminal_profile(TuiRuntime *rt);

/* Render the view and paint the frame.
 *
 * A paint is two phases (see the paint fields on TuiRuntime):
 *   1. RECONCILE — decide what the frame means before any byte leaves:
 *      run the transcript commit pass, call view(), and advance the
 *      capability probe. It touches no output.
 *   2. EMIT + DELIVER — reconcile the declared terminal state (alt
 *      screen, mouse, keyboard flags, bracketed paste, cursor
 *      visibility) against what the terminal already has, emit the
 *      bytes, and push the whole paint to the output in ONE write.
 *
 * DELIVERY atomicity is the invariant: one paint = one write. Under
 * ConPTY the presentation boundary IS the write boundary, so a paint
 * that writes twice publishes its intermediate cursor positions as
 * frames of their own (the caret hop between the prompt and the last
 * committed row). This is why interior sites (clear_inline,
 * transcript_write, the commit pass's nested repaint) join the enclosing
 * paint instead of flushing their own way out. See the Paint section in
 * runtime.c.
 *
 * Cursor visibility is reconciled against the frame's declaration, never
 * toggled per frame (the plan's TERM_HIDE / TERM_SHOW edges — see
 * tui_term_plan). */
void tui_runtime_flush(TuiRuntime *runtime);

/* Execute a TuiCmd synchronously, outside the runtime's event loop.
 *
 * Escape hatch for callers that are NOT inside an update() / view()
 * invocation — typically embedding scenarios (e.g. a Lisp builtin
 * reaching in to set the window title). For effects driven by message
 * handling, return the Cmd from update() and let the runtime execute
 * it; do not call this from inside update(). */
NACRE_DEPRECATED(
    "return the command from update() instead of executing imperatively")
void tui_runtime_exec(TuiRuntime *runtime, TuiCmd *cmd);

/* Run the full event loop (blocking). Owns raw mode, signals, select().
 * Returns 0 on normal exit, -1 on error.
 *
 * The loop paints what it dispatched: no dispatched event crosses the
 * wait unpainted. Everything dispatched after a wait — the mailbox
 * round, stdin bytes, external fds, a lone ESC's expiry, the tick, a
 * capability verdict — is painted by ONE flush at the bottom of that
 * iteration, and an iteration that dispatched nothing delivers
 * nothing. A callback that posts or mutates the model from an fd or
 * a timer therefore becomes visible with no help of its own.
 *
 * Posts are ASYNC, in Elm's sense: the mailbox is a dispatch source,
 * one round per turn (the wait is 0 while anything is queued), and a
 * post made during a turn is delivered by the next one — update() is
 * never re-entered; each delivery is painted in its own turn. A
 * thread OUTSIDE the loop gets no such service — it declares its own
 * wake source (an eventfd, a pipe, an auto-reset event) in
 * fill_io_sources, the subscription idiom, and posts from
 * on_io_ready, on the loop thread. The lower-level embedding mode is
 * different — there the app is the loop and keeps its own
 * drain/flush/probe_check duties. */
int tui_runtime_run(TuiRuntime *runtime);

/* Get current terminal dimensions */
int tui_runtime_get_width(TuiRuntime *runtime);
int tui_runtime_get_height(TuiRuntime *runtime);

/* Post a message to be processed through update() → cmd execution
 * (the full Elm Architecture cycle). Delivery is the NEXT round: the
 * loop treats the mailbox as a dispatch source (the wait is 0 while
 * anything is queued), so a post is prompt — one bare turn — but
 * never re-entrant; a message produced while handling an event is a
 * future event, and each delivery is painted in its own turn. A
 * thread outside the loop must pair its post with a declared wake
 * source (fill_io_sources) — posting alone does not wake the loop. */
void tui_runtime_post(TuiRuntime *runtime, TuiMsg msg);

/* Defer a command to the mailbox, delivered by the next round like
 * post(). Any resulting message flows back through update(). Runtime
 * takes ownership of the command. */
void tui_runtime_schedule(TuiRuntime *runtime, TuiCmd *cmd);

/* One round of the mailbox: swap-and-process what the queues hold
 * now, once. tui_runtime_run() calls this as its first post-wait
 * dispatch whenever anything is queued; lower-level API users call it
 * once per their own event-loop turn — a post made during a round is
 * the NEXT round's, so a consumer's loop re-checks the queue each
 * turn. */
void tui_runtime_drain(TuiRuntime *runtime);

#endif /* NACRE_RUNTIME_H */
