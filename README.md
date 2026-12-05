# nacre

**Homepage:** <https://chest.so/nacre/>

A C library for building terminal user interfaces with the
[Elm Architecture](https://guide.elm-lang.org/architecture/)
(Model-View-Update), translated into idiomatic C. nacre ships the whole stack
in one package: a runtime, a style/layout system, and a component collection.

The API is declarative by design: `view()` returns a `TuiView` that declares
cursor placement, alt-screen, mouse mode, keyboard enhancements, focus
reporting, bracketed paste, and window title each frame, and the runtime
reconciles against tracked terminal state. Focus is message-driven
(`TUI_MSG_FOCUS` / `TUI_MSG_BLUR`) and a value-typed `TuiStyle` covers
colors, text attributes, padding/margin, alignment, and borders. A handful of
legacy imperative setters remain marked `NACRE_DEPRECATED` with their
declarative replacements documented inline.

## Why "nacre"?

Nacre is mother-of-pearl: the iridescent material a shell builds up one thin
layer at a time, and the stuff pearls are made of. It fits a library that
composes a display layer by layer, and it joins the chest-and-treasure naming
family (chest, coffer, mudlark). The project was formerly called **boba**,
after the tapioca pearls in bubble tea — the pearl moved from the teacup to
the treasure chest.

## What nacre Provides

nacre has three parts:

**Runtime** (`TuiRuntime`) — The event loop that:

- Receives input and converts it to messages
- Calls your model's `update()` function
- Executes returned commands
- Calls `view()` to get a `TuiView` (content + terminal-mode declarations)
- Reconciles the requested terminal state and writes the next frame
- Supports two rendering modes: **alt-screen** (traditional full-screen TUI) and **inline** (renders in the primary buffer like Python's pyrepl — no alt screen, cursor-up + erase + repaint per frame)
- Repeats

**Style** (`TuiStyle`) — A value-typed style record covering
colors (ANSI / 256 / truecolor / adaptive), text attributes, padding/margin,
alignment, and borders. Composable without mutation.

**Components** — Reusable UI building blocks:

- `textinput` — Text input with history, completion, Unicode support, multi-line editing, soft-wrap, syntax-highlighting callback, focus-aware styling
- `viewport` — Scrollable content area with software scrolling and tmux-style copy-mode

## Philosophy

nacre implements the [Elm Architecture](https://guide.elm-lang.org/architecture/),
a pattern for building interactive programs that emerged from the Elm programming
language. The architecture consists of three parts:

- **Model** — the state of your application
- **View** — a way to turn your state into terminal output
- **Update** — a way to update your state based on messages

Data flows in one direction:

```mermaid
flowchart LR
    Input([Input bytes]) --> Msg[Msg]
    Msg --> Update["update(Model, Msg)"]
    Update -- mutates --> Model[(Model)]
    Update --> Cmd[Cmd]
    Model --> View["view(Model)"]
    View --> TV["TuiView<br/>(content + cursor + mode flags)"]
    TV --> Reconcile["reconcile against<br/>tracked terminal state"]
    Reconcile --> Output([Output bytes])
    Cmd --> Exec[execute]
    Exec -. callback Msg .-> Msg
```

This unidirectional flow makes programs predictable and easy to reason about.

## Adapting for C

Since C lacks garbage collection, sum types, and method chaining, nacre
makes pragmatic choices:

- **Mutable models** — Update modifies the model in place rather than returning a copy
- **Tagged unions** — `TuiMsg` and `TuiCmd` use `enum` + `union` to simulate sum types
- **Explicit memory** — Components provide matching `*_create()` / `*_free()` functions
- **Declarative `TuiView`** — `view()` returns a small struct (content buffer +
  terminal-mode flags + cursor) that the runtime diffs against tracked state.
  This is the C analogue of returning a declarative `View` value.
- **Value-typed styles** — `TuiStyle` is a plain struct; setters take and
  return a value (`s = tui_style_bold(s, 1)`) instead of mutating, giving
  value-typed composition without method chains.

## Runtime

The runtime can be used in two modes:

**Event-loop owned** — `tui_runtime_run()` owns the event loop, raw mode, and signal handling:

```c
TuiRuntime *rt = tui_runtime_create(&my_component, NULL, NULL);
tui_runtime_run(rt);  /* Blocks until quit */
tui_runtime_free(rt);
```

The runtime handles SIGWINCH (resize), SIGINT, stdin polling, and external-FD
subscriptions via `TuiRuntimeConfig` callbacks (`on_tick`, `on_resize`,
`fill_io_sources`, `on_io_ready`, `on_stdin_processed`,
`get_tick_timeout_ms`): declare up to `TUI_IO_SOURCE_MAX` (32) I/O
sources per wait with per-source read/write interest, re-declared before every wait
(Elm subscriptions in C idiom — no register/unregister lifecycle).

On Windows, the event loop uses `WaitForMultipleObjects` with a `CreateEvent` wakeup
mechanism. It auto-detects ConPTY pipe handles vs real console handles: under ConPTY
(e.g. portty), raw bytes pass through and VT sequences work natively; on a real
console, `SetConsoleMode` enables virtual-terminal processing.

A background reader thread handles stdin. `ReadFile` on a console input handle
blocks until key events arrive, even though `WaitForMultipleObjects` signals the
handle for non-key events (focus changes, mode changes, resize). Blocking
`ReadFile` in the main loop starves other wait handles — notably the socket
event from `WSAEventSelect`, so server data goes unread until the user presses a
key. The reader thread does the blocking `ReadFile` in a separate thread and
signals a manual-reset event when bytes are available; the main loop waits on
that event alongside the socket and wakeup events, so external FDs are serviced
immediately regardless of stdin state.

**Lower-level** — caller owns the event loop, drives the runtime manually:

```c
tui_runtime_start(rt);                        /* Enter raw mode */
tui_runtime_process_input(rt, buf, len);      /* Feed raw bytes */
tui_runtime_flush(rt);                        /* Render + write */
tui_runtime_stop(rt);                         /* Restore terminal */
```

### Inline Rendering Mode

Components can render in the primary terminal buffer instead of the alternate
screen by setting `v.render_mode = TUI_RENDER_INLINE` on the `TuiView`. This is
useful for REPL-style applications (like Python's pyrepl) where output should
flow into the terminal's own scrollback.

The runtime tracks how many visual lines were rendered and where the cursor was
placed, so each frame can cursor-up to the first line and repaint in place.
`tui_runtime_finish_inline()` moves the cursor past all rendered content and
writes `\r\n`, letting the application print output below the input before the
next flush renders a fresh prompt:

```c
/* Before printing eval results: */
tui_runtime_finish_inline(rt);
printf("result: %s\n", value);
/* The next flush renders the new prompt below the output */
```

### Message and Command Scheduling

External code (callbacks, signal handlers, other modules) can schedule work for the
event loop to process on its next iteration, following the usual post-and-send
pattern.

**Posting messages** — goes through the full Elm Architecture cycle (`update()` → command execution):

```c
/* From a callback, signal handler, or another thread's context */
TuiMsg msg = tui_msg_custom(MY_MSG_TYPE, my_data);
tui_runtime_post(rt, msg);  /* Wakes up select() immediately */
```

**Scheduling commands** — executed directly, bypassing `update()`:

```c
/* e.g. push something onto the system clipboard from a worker thread */
TuiCmd *cmd = tui_cmd_clipboard_copy(text, len);
tui_runtime_schedule(rt, cmd);  /* Runtime takes ownership */
```

When using `tui_runtime_run()`, queued items are drained automatically each iteration.
Use `tui_runtime_wakeup(rt)` to wake the event loop from `select()` when external state
changes and the tick timeout needs recomputing (thread-safe, async-signal-safe).

For lower-level usage where the caller owns the event loop, add the wakeup FD to your
`select()`/`poll()` and call `tui_runtime_drain()` when it becomes readable:

```c
int wakeup_fd = tui_runtime_wakeup_fd(rt);  /* -1 if unavailable */

/* In your select() loop: */
if (wakeup_fd >= 0)
    FD_SET(wakeup_fd, &read_fds);

/* After select() returns: */
if (wakeup_fd >= 0 && FD_ISSET(wakeup_fd, &read_fds)) {
    tui_runtime_drain(rt);
    tui_runtime_flush(rt);
}
```

## Example

```c
#include <nacre/tui.h>

int main(void) {
    /* Initialize component */
    TuiTextInput *input = tui_textinput_create(NULL);

    /* Handle a key press */
    TuiMsg msg = tui_msg_key(0, 'H', 0);
    tui_textinput_update(input, msg);

    /* Render */
    DynamicBuffer *out = dynamic_buffer_create(256);
    tui_textinput_view(input, out);
    printf("%s", dynamic_buffer_data(out));

    /* Cleanup */
    tui_textinput_free(input);
    dynamic_buffer_destroy(out);
    return 0;
}
```

## Component Interface

The component interface follows the Elm Architecture pattern:

```c
typedef struct TuiComponent {
  TuiInitResult (*init)(void *config);                          /* Create model + initial command */
  TuiUpdateResult (*update)(TuiModel *model, TuiMsg msg);        /* Handle message */
  TuiView (*view)(const TuiModel *model, DynamicBuffer *out);    /* Render content + declare modes */
  void (*free)(TuiModel *model);                                 /* Cleanup */
} TuiComponent;
```

`view()` writes content bytes to `out` and returns a `TuiView` describing the
desired terminal state for the frame:

```c
typedef struct TuiView {
  DynamicBuffer *layer;                     /* Rendered content (== out) */
  int alt_screen;                            /* 1 = alternate screen (legacy) */
  TuiRenderMode render_mode;                 /* ALT_SCREEN (default) or INLINE */
  TuiMouseMode mouse_mode;                   /* NONE / CELL_MOTION / ALL_MOTION */
  TuiKeyboardEnhancements kbd_enhancements;  /* Kitty keyboard protocol bitmask */  int report_focus;                          /* 1 = enable focus events */
  int bracketed_paste;                       /* 1 = enable bracketed paste */
  const char *window_title;                  /* NULL = leave alone */
  TuiCursor cursor;                          /* visible=0 = hidden */
} TuiView;
```

`TuiRenderMode` is an enum: `TUI_RENDER_ALT_SCREEN` (0, default — full-screen
TUI in the alternate buffer) or `TUI_RENDER_INLINE` (renders in the primary
buffer with cursor-up repaint). The `alt_screen` field is kept for backward
compatibility; new code should use `render_mode`.

`TuiKeyboardEnhancements` is a bitmask of the kitty protocol's progressive
enhancement flags — `TUI_KBD_KITTY` (1, disambiguate escape codes: Esc,
alt+key and ctrl+key arrive as `CSI u`), `TUI_KBD_KITTY_ALL_KEYS` (8, report
all keys as escape codes, which is what makes Shift+Enter tellable from
Enter) and `TUI_KBD_KITTY_TEXT` (16, report associated text, so a capital
arrives as `A` and not as a lowercase key code plus SHIFT). The flags are
pushed onto the terminal's own stack and popped on change and at stop; a
terminal that does not answer `CSI ? u` ignores them and keeps sending the
legacy encodings, which the parser still accepts in every tier. Declaring
`probe_terminal` reports what the terminal granted
(`TuiTerminalProfile::kbd_protocol` / `kbd_flags`).

The parser decodes the associated text into `TuiKeyMsg::text` (bounded, one
grapheme): a text key's `rune` is the first codepoint of that text, so a
consumer that only reads `rune` gets the common single-codepoint case right,
and the textinput inserts `text` when it is there. A terminal that reports
keys without their text still types: a shifted ASCII letter with no reported
text is recovered as its capital, and a shifted digit or punctuation key is
left to a terminal that reports what it produced.

The runtime diffs each frame's `TuiView` against the terminal state it tracks
and emits only the bytes needed to reach the requested state — no imperative
"enter alt screen" / "show cursor" commands. Use `tui_view_default(out)` to
start with everything off, set the fields you care about, and return the
struct. Set `cursor.visible = 0` (or use `tui_cursor_hidden()`) to keep the
cursor hidden for that frame.

### Init returns (Model, Cmd)

Following Elm's `init : () -> (Model, Cmd Msg)`, the init function returns both
a model and an optional initial command:

```c
typedef struct {
  TuiModel *model;  /* Initialized model */
  TuiCmd *cmd;      /* Initial command (NULL for none) */
} TuiInitResult;
```

This allows components to trigger effects at startup (e.g., start a timer,
fetch initial data).

## Messages and Commands

### Message Types

Messages represent events flowing into the update function:

| Type                                                          | Description                                            |
| ------------------------------------------------------------- | ------------------------------------------------------ |
| `TUI_MSG_KEY_PRESS`                                           | Key press with modifiers (Ctrl, Alt, Shift, Meta)      |
| `TUI_MSG_MOUSE`                                               | Mouse button/wheel/motion with SGR coordinates         |
| `TUI_MSG_WINDOW_SIZE`                                         | Terminal resized                                       |
| `TUI_MSG_FOCUS` / `TUI_MSG_BLUR`                              | Focus state — dispatched by parents to children        |
| `TUI_MSG_PASTE_START` / `TUI_MSG_PASTE` / `TUI_MSG_PASTE_END` | Bracketed paste (opt in via `TuiView.bracketed_paste`) |
| `TUI_MSG_LINE_SUBMIT`                                         | Line submitted from text input                         |
| `TUI_MSG_EOF`                                                 | End of input (Ctrl+D)                                  |
| `TUI_MSG_INTERRUPT`                                           | Interrupt (Ctrl+C)                                     |
| `TUI_MSG_CUSTOM_BASE`                                         | Base value for application-defined messages            |

### Command Types

Commands represent effects returned from the update function:

| Type                     | Description                                     |
| ------------------------ | ----------------------------------------------- |
| `TUI_CMD_NONE`           | No-op (returned by helpers when no work needed) |
| `TUI_CMD_QUIT`           | Exit the application                            |
| `TUI_CMD_BATCH`          | Run multiple commands                           |
| `TUI_CMD_LINE_SUBMIT`    | Line submitted (contains text)                  |
| `TUI_CMD_TAB_COMPLETE`   | Tab completion request (prefix + word position) |
| `TUI_CMD_CLIPBOARD_COPY` | Copy text to system clipboard (OSC 52)          |
| `TUI_CMD_CUSTOM_BASE`    | Base value for application-defined commands     |

Terminal-mode toggles (alt screen, mouse, keyboard enhancements, cursor
visibility, focus reporting, bracketed paste, window title) are no longer
commands — declare them on the `TuiView` returned from `view()` and the
runtime reconciles each frame.

## Components

### textinput

A text input field with Emacs-style editing, similar to an HTML `<input type="text">` but with advanced terminal capabilities.

Features:

- **Multi-line support** - Toggle between single-line and multi-line text areas
- **Unicode/UTF-8 support** - Full international character handling with proper cursor positioning
- **Emacs keybindings** - Ctrl+A/E (line start/end), Ctrl+B/F (char movement), Ctrl+P/N (history/line navigation), Ctrl+K/U/W (kill), Ctrl+Y (yank), Ctrl+T (transpose), **Ctrl+Space** (set/toggle mark), **Alt+w** (copy region or whole input), **Ctrl+G / Esc** (clear mark)
- **Selection** - `C-SPC` sets a mark; the active region (between mark and cursor) is rendered with `SGR_REVERSE`. Motion extends the selection; any edit clears it. A **Shift**-made selection follows emacs' `shift-select-mode`: typing, pasting, Backspace and Delete replace it, and an unshifted motion collapses it.
- **Windows / macOS editing keys** - Both families are accepted at once, decided by modifiers and never by the platform: Cmd+Left/Right (line start/end), Cmd+Up/Down (buffer start/end), Ctrl/Alt+Left/Right and Alt+b/f (word motion), Cmd+Backspace (kill to line start), Ctrl/Alt+Backspace (kill word backward), Ctrl+Delete and Alt+d (kill word forward), Cmd+A (select all), Cmd+C / Ctrl+Insert / Ctrl+Shift+C (copy), Cmd+X / Shift+Delete (cut), Cmd+V / Shift+Insert / Ctrl+Shift+V (paste request), Cmd+Z / Ctrl+Z (undo). Ctrl+A is the one exception the app declares: line start (readline) by default, select-all with `tui_textinput_set_ctrl_a_select_all(input, 1)`.
- **System clipboard** - The component **reports**, it does not emit: every kill, cut, copy and paste request is handed to `tui_textinput_set_clipboard_hook`, and `update()` returns no `TUI_CMD_CLIPBOARD_COPY` by default. An app that wants the runtime's OSC 52 clipboard opts in with `tui_textinput_set_clipboard_cmd(input, 1)` (kills and cuts only — never a copy) or schedules its own command from the hook (see the [Clipboard](#clipboard) section).
- **Command history** - Up/down navigation with saved current input
- **Tab completion** - Emits `TUI_CMD_TAB_COMPLETE` with prefix and word position
- **Kill ring** - Consecutive kills join the same buffer in document order (backward kills prepend), readable through `tui_textinput_kill_buffer`
- **Undo** - Multiple undo levels with Ctrl+\_ (Ctrl+Shift+Minus on keyboards where \_ is the shifted minus), Ctrl+X Ctrl+U, Ctrl+Z or Cmd+Z
- **Absolute or inline placement** - Flicker-free rendering at a parent-supplied row, or relative rows the runtime counts
- **A window over tall content** - The input never paints a row outside the screen: it caps itself to the space it was given and scrolls vertically inside it, with the cursor always visible (`tui_textinput_geometry`, `tui_textinput_scroll_state`). The caps need the terminal size, so the app must route `TUI_MSG_WINDOW_SIZE` to the input — see [Content larger than the terminal](#content-larger-than-the-terminal)
- **Prompt support** - Custom prompt strings with proper UTF-8 width calculation
- **Configurable word characters** - Whitelist-based word boundaries for completion and movement
- **Echo mode** - Password masking (shows `*` per codepoint)
- **Focus-aware styling** - Separate focused / blurred `TuiStyle` for the prompt
- **Continuation prompt** - Custom prompt for lines after the first in multi-line mode
- **Wrap or clip** - Long lines either wrap to the next visual row or scroll under one horizontal window shared by every row (`tui_textinput_set_wrap`)
- **Resize-aware** - `TUI_MSG_WINDOW_SIZE` updates the layout; a resize in either direction leaves a correct frame, with no stale or duplicated rows
- **Syntax-highlighting callback** - Host applications can inject per-token styling via `tui_textinput_set_text_renderer`; the callback returns a malloc'd ANSI-escaped string that replaces raw text in the rendered output
- **Style spans, revision and range replace** - `tui_textinput_set_spans` styles absolute byte ranges (a file mention, a command word); spans compose with selection and echo mode, survive soft-wrap splits, and stop painting after an edit until re-declared. `tui_textinput_revision` changes whenever the text's bytes do (not on movement), and `tui_textinput_replace_range` replaces `[start, end)` as one undoable edit
- **List popup note rows** - `tui_list_popup_set_empty_text` draws a muted "no matches" row instead of nothing, `tui_list_popup_set_footer` adds a one-line key hint, and `tui_list_popup_set_selected` opens on a chosen item
- **Ctrl+D deletes char** - The input parser turns Ctrl+D into `TUI_MSG_EOF`, never a key press, and the textinput handles that message as `delete-char`: the character under the cursor goes. The component never decides to quit — an app that wants an end of input to close something decides that itself
- **Bracketed paste** - A `TUI_MSG_PASTE` payload is inserted as TEXT, as one edit (one undo entry), never as synthesized keystrokes: line endings (CRLF / CR / LF) become `\n` in multi-line mode and a single space in single-line mode, so a pasted line break is a line break and never an Enter that submits

For decorative horizontal lines above or below the input, parents
compose `tui_border_render_horizontal()` (see [Styles](#styles)) — the
textinput renders only the input line(s).

```c
TuiTextInput *input = tui_textinput_create(NULL);
tui_textinput_set_prompt(input, "> ");
tui_textinput_set_history_size(input, 100);
tui_textinput_set_word_chars(input, "abc..."); /* Word boundary chars */
tui_textinput_set_echo_mode(input, 1);         /* Password masking */

/* Size and placement live in ONE struct. A zeroed geometry is NATURAL
 * sizing, inline placement, no caps: the input paints every row the text
 * needs and the app owns the frame. */
TuiTextInputGeometry g = { 0 };
g.place = TUI_TEXTINPUT_AT_ROW; /* absolute rows... */
g.row = 23;                     /* ...starting at screen row 23 */
tui_textinput_set_geometry(input, &g);
/* Absolute rows are clamped to the screen only once the input has been told
 * how tall it is — forward the resize (see below). */

/* Focus-aware prompt styling */
TuiStyle pink = tui_style_foreground(tui_style_new(), tui_color_hex("#ff06b7"));
TuiStyle dim  = tui_style_faint(tui_style_new(), 1);
tui_textinput_set_focused_prompt_style(input, pink);
tui_textinput_set_blurred_prompt_style(input, dim);
```

#### Content larger than the terminal

The input never paints a row outside the screen. Set one of the named
sizing modes and it works out its own height every frame:

| sizing    | height                                                                                                           |
| --------- | ---------------------------------------------------------------------------------------------------------------- |
| `NATURAL` | every row the text needs (the default)                                                                           |
| `FIXED`   | `geometry.rows`, scrolling vertically inside it                                                                  |
| `FLOW`    | what the terminal can give: `term_h - reserve_above - reserve_below`, floored by `min_rows` and capped by `rows` |

All three need the terminal size to clamp against, and the input learns it
from one place only: a `TUI_MSG_WINDOW_SIZE` that reaches its `update()`. The
runtime sends that to the **root** component, so a composing parent has to
forward it down — in every mode and in both placements, not just `FLOW`:

```c
/* update(): forward the resize — the input consumes it itself. */
if (msg.type == TUI_MSG_WINDOW_SIZE)
    return tui_textinput_update(input, msg);
```

Without that message the input has no screen to clamp to: an `AT_ROW` box
paints `rows` rows from `row` even when they run past the bottom, and an
inline frame is not capped either. Nothing warns you — the frame simply runs
off the screen, exactly as it did before the window existed. `width == 0`
(no constraint) is the same story horizontally: the terminal width does not
bound a row, so a 200-column line is emitted whole on an 80-column terminal.

`FLOW` is the one to reach for in a full-screen app: it derives the width
from the terminal too (`term_w - side_margin`), so the whole recipe is that
`TUI_MSG_WINDOW_SIZE` handler and nothing else:

```c
TuiTextInputGeometry g = {
    .sizing = TUI_TEXTINPUT_FLOW,
    .place = TUI_TEXTINPUT_AT_ROW,
    .row = 1,            /* the input's first screen row */
    .reserve_below = 1,  /* keep a hint line at the bottom */
    .rows = 8,           /* never taller than 8 rows */
};
tui_textinput_set_geometry(input, &g);

/* update(): the same forwarded resize as above. */
if (msg.type == TUI_MSG_WINDOW_SIZE)
    return tui_textinput_update(input, msg);
```

The window follows the cursor: `scrolloff` rows of context are kept where
the text allows, and the window never leaves blank rows at the bottom.
PgUp/PgDn move the cursor by a screenful (`visible_rows - 1`), so scrolling
is always cursor motion.

To draw an "↑ 12 more" indicator in your own chrome row, read the window
instead of guessing:

```c
TuiTextInputScroll s = tui_textinput_scroll_state(input);
if (s.hidden_above > 0)
    printf("↑ %d more", s.hidden_above);
```

`tui_textinput_visible_rows()` is the height the input will paint (H);
`tui_textinput_total_rows()` is the height the text needs. The two are
equal whenever nothing caps the input, which is why an app that never sets
a geometry sees the old behaviour.

### viewport

A sophisticated scrollable content area that stores lines in memory and renders with absolute cursor positioning. This is the recommended component for displaying scrollable output (like a terminal's main content area) with advanced features.

Features:

- **Software-based scrolling** - No ANSI scroll regions for maximum compatibility
- **Line storage** - Configurable maximum line count with automatic trimming
- **Auto-scroll** - Automatically scrolls to bottom when new content is added (optional)
- **Manual scrolling** - Scroll up/down/page commands with proper boundary checking
- **Wrap/clip modes** - Choose between line wrapping or truncation at viewport width
- **ANSI sequence support** - Proper handling of VT100/ANSI color codes and SGR sequences
- **UTF-8 aware** - Correct display width calculation for international characters
- **Memory efficient** - Automatic cleanup of old lines when exceeding maximum
- **Visual line calculation** - Handles long lines that wrap across multiple screen rows
- **State preservation** - Maintains ANSI SGR state across wrapped line segments
- **Copy-mode (tmux-style)** - When focused, `C-SPC` enters a navigation mode with cursor + mark in scrollback coordinates, so selections can extend across content scrolled off the visible window. Emacs keybindings: `C-n/p/f/b/a/e`, arrow keys, `Home/End`, `C-v`/`M-v` page, `M-<`/`M->` top/bottom, `M-w` copy, `C-g`/`Esc` cancel
- **Selection rendering** - Selected range overlaid with `SGR_REVERSE` while preserving existing per-line SGR state
- **Mouse selection** - Left-click + drag selects (entering copy-mode automatically); drag past the top/bottom edge autoscrolls; mouse wheel scrolls without disturbing the selection
- **System clipboard** - `M-w` returns a `TUI_CMD_CLIPBOARD_COPY` command; the runtime emits OSC 52 by default or calls a user-provided handler (see "Clipboard" below)

```c
TuiViewport *vp = tui_viewport_create();
tui_viewport_set_size(vp, 80, 20);
tui_viewport_set_render_position(vp, 1, 1);  /* Start at row 1, col 1 */
tui_viewport_set_max_lines(vp, 1000);        /* Limit memory usage */
tui_viewport_set_wrap_mode(vp, 1);           /* Enable line wrapping */
tui_viewport_append(vp, "Hello, world!\n", 14);

/* Enable copy-mode: the parent decides who is focused and dispatches
 * TUI_MSG_FOCUS / TUI_MSG_BLUR through the viewport's update path. */
tui_viewport_component()->update((TuiModel *)vp, tui_msg_focus());

/* Hit-test for routing mouse events from a parent component: */
if (tui_viewport_contains(vp, mouse_row, mouse_col)) {
    /* forward the mouse event to the viewport */
}
```

## Clipboard

Components emit `TUI_CMD_CLIPBOARD_COPY` (e.g., the viewport's `M-w` in copy-mode). The runtime handles it in one of two ways:

- **Default — OSC 52** (`ESC ] 52 ; c ; <base64> ESC \`): the bytes are written to the configured output. Modern terminals (kitty, alacritty, wezterm, iTerm2, foot, ghostty, recent xterm) honor this and push to the system clipboard. VTE-based terminals (GNOME Terminal, XFCE Terminal, Terminator) silently drop it.
- **App-supplied handler**: install `clipboard_handler` on `TuiRuntimeConfig` to override (e.g., shell out to `xclip` / `wl-copy` / `pbcopy` on terminals that don't support OSC 52). When set, the runtime calls the handler instead of emitting OSC 52.

```c
static void my_clipboard_copy(const char *text, size_t len, void *user_data) {
    /* Pipe to xclip, wl-copy, pbcopy, or store somewhere else. */
}

TuiRuntimeConfig cfg = { 0 };
cfg.clipboard_handler = my_clipboard_copy;
TuiRuntime *rt = tui_runtime_create(&my_component, NULL, &cfg);
```

Apps can also emit the command directly:

```c
return tui_update_result(tui_cmd_clipboard_copy(text, len));
```

## Styles

`TuiStyle` is nacre's value-typed style record
covering colors, text attributes, padding/margin, alignment, and borders.
Setters take and return a `TuiStyle` so styles compose without mutation:

```c
TuiStyle title = tui_style_padding_x(
    tui_style_bold(
        tui_style_foreground(tui_style_new(),
                             tui_color_hex("#ff06b7")),
        1),
    1);

DynamicBuffer *out = dynamic_buffer_create(64);
tui_style_render(&title, "Hello, world", out);
```

Colors come from `tui_color_ansi(n)` (16-color), `tui_color_rgb(r,g,b)`,
`tui_color_hex("#rrggbb")`, or `tui_color_adaptive(light, dark)` (picks the
right one based on detected background). Borders ship as five prefab
`TuiBorder` styles (normal, rounded, thick, double, hidden). Use
`tui_style_get_width()` / `tui_style_get_height()` to measure rendered
content without producing the bytes.

For single horizontal-line dividers — the
`strings.Repeat(border.Top, n)` styled idiom, used when you want a
decorative line above or below another component rather than a full
4-sided box — use `tui_border_render_horizontal()`. It tiles the chosen
edge across the requested width, applies a `TuiStyle` inline, and
optionally embeds a title at left/center/right alignment (nacre's
small extension over the plain edge, which has no built-in
title-in-border API):

```c
char *line = tui_border_render_horizontal(
    &TUI_BORDER_NORMAL, /* top= */ 1, /* width= */ 80,
    &my_dim_style,
    /* title= */ "Session", TUI_BORDER_TITLE_CENTER,
    /* pad_left= */ 1, /* pad_right= */ 1);
/* position cursor with CSI <row>;1H, write line, free(line) */
```

The textinput component consumes `TuiStyle` values directly via
`tui_textinput_set_focused_prompt_style()` and friends; the same shape is
how user code is expected to style its own components.

## Component Composition

nacre follows a single-model composition pattern:
the runtime manages ONE model, and composition happens inside that model.

### Embedding Child Components

A parent component embeds children as struct fields:

```c
typedef struct {
  TuiModel base;           /* Component base type */
  TuiViewport *viewport;   /* Child: scrollable output */
  TuiTextInput *textinput; /* Child: user input */
} MyAppModel;
```

### Routing Messages

The parent's update function routes messages to children:

```c
TuiUpdateResult my_app_update(MyAppModel *app, TuiMsg msg) {
  /* Handle window resize at parent level */
  if (msg.type == TUI_MSG_WINDOW_SIZE) {
    tui_viewport_set_size(app->viewport,
        msg.data.size.width, msg.data.size.height - 3);
    return tui_update_result_none();
  }

  /* Route key messages to focused child */
  if (msg.type == TUI_MSG_KEY_PRESS) {
    return tui_textinput_update(app->textinput, msg);
  }

  return tui_update_result_none();
}
```

### Composing Views

The parent's view function writes children's content into `out` and
returns a `TuiView` carrying the desired terminal-mode declarations:

```c
TuiView my_app_view(const TuiModel *m, DynamicBuffer *out) {
  const MyAppModel *app = (const MyAppModel *)m;

  /* Children render via absolute positioning into `out` */
  tui_viewport_view(app->viewport, out);
  tui_textinput_view(app->textinput, out);

  /* Parent declares terminal state for the frame */
  TuiView v = tui_view_default(out);
  v.bracketed_paste = 1;
  v.cursor = tui_textinput_cursor_pos(app->textinput);
  return v;
}
```

### Composing Cursor Across Multiple Focusable Children

`tui_textinput_cursor_pos()` and `tui_viewport_cursor_pos()` return
`tui_cursor_hidden()` when the child is unfocused, so for two-pane layouts
the focused child's cursor naturally wins:

```c
TuiCursor pick_cursor(const MyAppModel *app) {
  return app->focus_idx == 0
      ? tui_textinput_cursor_pos(app->input)
      : tui_viewport_cursor_pos(app->viewport);
}
```

### Batching Commands

When children return commands, use `tui_cmd_batch2` to combine them:

```c
TuiCmd *cmd1 = child1_result.cmd;
TuiCmd *cmd2 = child2_result.cmd;
TuiCmd *combined = tui_cmd_batch2(cmd1, cmd2);  /* Handles NULL gracefully */
return tui_update_result(combined);
```

### Focus

Focus is owned by the parent. There is no library-side focus router — the parent tracks which child is active and dispatches `TUI_MSG_FOCUS` / `TUI_MSG_BLUR` when focus moves. Components that care about focus (`textinput`, `viewport`) update their own `focused` flag in response.

```c
typedef struct {
    TuiModel base;
    TuiTextInput *input;
    TuiViewport *viewport;
    int focus_idx;  /* 0 = input, 1 = viewport */
} App;

static void cycle_focus(App *app, int dir) {
    /* Tell the previously focused child it lost focus. */
    if (app->focus_idx == 0)
        tui_textinput_update(app->input, tui_msg_blur());
    else
        tui_viewport_component()->update((TuiModel *)app->viewport, tui_msg_blur());

    app->focus_idx = (app->focus_idx + dir + 2) % 2;

    /* And tell the new one it gained focus. */
    if (app->focus_idx == 0)
        tui_textinput_update(app->input, tui_msg_focus());
    else
        tui_viewport_component()->update((TuiModel *)app->viewport, tui_msg_focus());
}

/* In the parent's update: cycle on Tab / Shift+Tab. */
if (msg.type == TUI_MSG_KEY_PRESS && msg.data.key.key == TUI_KEY_TAB) {
    cycle_focus(app, (msg.data.key.mods & TUI_MOD_SHIFT) ? -1 : +1);
    return tui_update_result_none();
}
```

The parser produces Shift+Tab as `{TUI_KEY_TAB, mods: TUI_MOD_SHIFT}` (xterm `CSI Z` and the kitty keyboard protocol), and Ctrl+Space as `{rune: ' ', mods: TUI_MOD_CTRL}`.

## How nacre Adapts the Elm Architecture

### Software Scrolling

Terminals offer ANSI scroll regions (DECSTBM) for hardware-assisted scrolling, but
nacre's viewport redraws content with absolute cursor positioning instead. ANSI
scroll regions behave inconsistently across
terminal emulators — cursor positioning at region boundaries causes visual glitches,
and the host terminal controls what happens in the scrollback buffer. Software
scrolling avoids all of this: the viewport owns every pixel it draws, wrapping,
clipping, and scroll position are just arithmetic on an in-memory line buffer.

### Commands and TuiView

In Elm, commands are opaque values the runtime interprets. nacre splits
"things that happen" into two channels: discrete one-shot effects flow as
`TuiCmd` values returned from `update()` (`TUI_CMD_QUIT`, `TUI_CMD_LINE_SUBMIT`,
`TUI_CMD_CLIPBOARD_COPY`, etc.) and the runtime switches over the tag, while
ongoing terminal state (alt screen, mouse, keyboard enhancements, cursor,
focus reporting, bracketed paste, window title) is declared per frame on the
`TuiView` returned from `view()`. The runtime tracks current terminal state
and emits only the bytes needed to reach the requested state, reconciling the
declared view against what the terminal already shows. Application-defined custom commands add a
callback, because that is the simplest way for application code to define
arbitrary effects without the runtime needing to know about them in advance.

### Subscriptions

Elm's `subscriptions : Model -> Sub Msg` lets a program declaratively describe
ongoing event sources that change based on model state — subscribe to a WebSocket
only when connected, start a timer only in a certain mode. nacre covers the
same use cases through runtime config callbacks:

| Elm subscription               | nacre equivalent                                                 |
| ------------------------------ | ---------------------------------------------------------------- |
| `Time.every 1000 Tick`         | `on_tick` + `get_tick_timeout_ms`                                |
| Window resize                  | Automatic `TUI_MSG_WINDOW_SIZE` + `on_resize`                    |
| Ports / external event sources | `fill_io_sources` + `on_io_ready`                                |
| Post-input hooks               | `on_stdin_processed`                                             |
| Any external source            | `tui_runtime_post()` from callbacks, threads, or signal handlers |

I/O sources follow the Elm subscriptions model directly — the fill callback is
the subscriptions function in C idiom:

- **A function of app state, evaluated before every wait.** Like Elm's
  `subscriptions : Model -> Sub Msg` called after every update,
  `fill_io_sources(out, cap, data)` is a callback the app defines once at
  startup; the runtime invokes it before every wait and it returns what the
  app currently wants: an array of
  `{handle, flags, kind}` entries — `kind` saying what `handle` names
  (`TUI_SRC_FD` on POSIX; `TUI_SRC_SOCKET` or `TUI_SRC_HANDLE` on Windows)
  and `flags` the interest (`TUI_IO_READ` / `TUI_IO_WRITE`) — up to
  `TUI_IO_SOURCE_MAX` = 32. It is the _runtime_ that re-evaluates it each
  cycle — the app isn't asked to do anything per loop. Interest or connection
  changes need no subscribe/unsubscribe call — just return a different set
  next time; the runtime reconciles the diff between waits (Unix: poll(2),
  POLLOUT first-class, every source a descriptor; Windows: a per-slot
  WSAEVENT pool + rebind diff for sockets, a direct
  `WaitForMultipleObjects` slot for `TUI_SRC_HANDLE` sources).

- **One dispatch per source with activity.** `on_io_ready(handle, ready, data)`
  fires once per source with everything that fired, `ready` masked to the bits
  the app declared (a failed connect arrives as `READ|WRITE`). Spurious
  wakeups are allowed — re-check state (`getsockopt(SO_ERROR)` after connect
  completes, EAGAIN-safe reads/writes). Clear `TUI_IO_WRITE` when drained; a
  perpetually-writable idle source with WRITE declared busy-loops the runtime.
  A `TUI_SRC_HANDLE` source must be an auto-reset event (or one the app resets
  itself) — a manual-reset event left signaled spins the loop.

- **C already has event loop primitives.** Callbacks compose directly with
  `poll()`, signal handlers, and threads. Keep the distinction clear: the
  _wait_ is event-driven — a blocking `poll(2)` with no busy-looping (or a
  blocking `WaitForMultipleObjects` on Windows) sits at the heart of the loop.
  Only the _subscriptions_ are pull-based: `fill_io_sources` re-declares
  the wanted set each cycle rather than mutating a registered pool, so state
  changes flow through the returned array with no subscribe/unsubscribe
  lifecycle. A declarative `Sub` value layer would need value
  semantics/ownership for composed subscriptions in C — indirection without
  expressiveness. The pull-per-wait fill callback IS the subscriptions
  function, spelled idiomatically.

A minimal example — wait on a socket and a timer, state-driven:

```c
/* App-defined event data (value is app-owned; free it in update()) */
typedef struct { int fd; unsigned bits; } FdReady;

/* Model-derived interest: what do we want to wait on? */
static size_t
fill_io_sources(TuiIoSource *out, size_t cap, void *user_data)
{
    App *app = user_data;
    size_t n = 0;
    if (app->sock >= 0)     /* only when connected; TUI_SRC_FD on POSIX */
        out[n++] = (TuiIoSource){ app->sock, TUI_IO_READ, TUI_SRC_FD };
    if (app->want_write)    /* drop WRITE once drained */
        out[n++] = (TuiIoSource){ app->sock, TUI_IO_WRITE, TUI_SRC_FD };
    return n;
}

/* Per-fd dispatch; forward into the model as a custom message */
static void
on_io_ready(intptr_t handle, unsigned ready, void *user_data)
{
    App *app = user_data;
    FdReady *ev = malloc(sizeof *ev);
    ev->fd = (int)handle;
    ev->bits = ready & (TUI_IO_READ | TUI_IO_WRITE);
    tui_runtime_post(app->rt, tui_msg_custom(TUI_MSG_CUSTOM_BASE, ev));
}

/* Wire up once at startup */
cfg.fill_io_sources     = fill_io_sources;
cfg.on_io_ready         = on_io_ready;
cfg.get_tick_timeout_ms = get_tick_timeout_ms;   /* e.g. 500ms */
```

The app writes the callbacks once; `tui_runtime_run()` re-invokes
`fill_io_sources` before every wait, dispatching `on_io_ready` per source
that fires. The returned `TuiIoSource` array is filled in place by the
callback and consumed by the runtime; nothing is registered or unregistered.

### Input Parsing

The input parser (`TuiInputParser`) converts raw terminal bytes into typed messages:

- ANSI CSI sequences (cursor keys, function keys, modifiers)
- SS3 sequences (alternate cursor encoding)
- SGR extended mouse sequences (`CSI < Cb;Cx;Cy M/m`)
- Kitty keyboard protocol (`CSI keycode;modifiers u`)
- UTF-8 multi-byte sequences
- Control characters with modifier detection
- `Ctrl+C` (0x03) → `TUI_MSG_INTERRUPT` — semantic interrupt event
- `Ctrl+D` (0x04) → `TUI_MSG_EOF` — semantic end-of-file event

## Building

### Dependencies

Required:

- `gcc` — C compiler
- `autoconf` — Generate configure scripts
- `automake` — Generate Makefile.in files
- `make` — Build system

Optional (for development):

- `bear` — Generate `compile_commands.json` for clang tooling
- `clang-tools-extra` — Provides `clang-format` for code formatting
- `shfmt` — Shell script formatting
- `dprint` — Markdown formatting

On Fedora 41+:

```bash
sudo dnf install gcc autoconf automake make
sudo dnf install bear clang-tools-extra shfmt   # optional
```

### Build Commands

Pure GNU Autotools — no wrapper script. From a clean checkout:

```bash
./autogen.sh
mkdir build && cd build
../configure --prefix=$HOME/.local
make -j$(nproc)
make check          # run the test suite
make install        # install library + headers + pkg-config file
```

Useful targets, all run from `build/`:

- `make` — build `libnacre.a`
- `make check` — run the test suite (folds in tmux end-to-end tests when tmux is detected)
- `make install` — install to `--prefix`
- `make format` — clang-format on C sources, shfmt on shell, dprint on Markdown
- `make bear` — produce `compile_commands.json` for clangd

Release build: omit `--enable-debug` and pass `CFLAGS="-O2 -DNDEBUG"` to `configure`.

Output: `build/src/libnacre.a` (static library). After `make install`, use
pkg-config to get the correct flags:

```bash
gcc -o myapp myapp.c $(pkg-config --cflags --libs nacre)
```

## Testing

`make check` runs both suites in one go:

```bash
cd build && make check
```

### Unit tests

Fast, hermetic state-based tests under `tests/`. Each test binary links `libnacre.a`, constructs a component directly, drives it with messages, and asserts on internal state.

### Terminal end-to-end tests

Purpose-built mini-apps that run inside a real `tmux` session. A bash driver sends keystrokes with `tmux send-keys`, captures the visible grid via `tmux capture-pane -p`, and inspects the cursor with `tmux display-message -p '#{cursor_x}'`. This catches rendering regressions that unit tests miss — e.g., a malformed CSI sequence, off-by-one cursor positioning, or content overflowing the visible area.

These tests are folded into `make check` automatically when `tmux` is on `PATH` at configure time. If `tmux` is absent, the unit-test suite still runs and the tmux scripts are simply not registered with automake.

#### Layout

```
tests/
├── apps/                       # mini-apps (one per scenario)
│   ├── tmux_textinput_multi.c
│   └── tmux_focus_swap.c
└── tmux/
    ├── lib.sh                  # bash helpers
    ├── scroll_multiline.sh
    └── focus_shift_tab.sh
```

A mini-app is a few dozen lines of C that wraps a component, forwards `TUI_MSG_WINDOW_SIZE` to it (or resizes it), and calls `tui_runtime_run()`. No quit key is needed — the driver tears down with `tmux kill-session`.

`lib.sh` exposes `tmux_start`, `tmux_send`, `tmux_capture`, `tmux_cursor`, `tmux_kill`, `tmux_wait_for`, `tmux_wait_row_count`, `dump_pane`, `assert_pane_contains`, `assert_pane_lacks`, and `assert_cursor_x_lt`.

#### Adding a new tmux test

1. Write `tests/apps/foo.c`.
2. Register the binary under `if HAVE_TMUX` in `tests/Makefile.am`:

   ```makefile
   check_PROGRAMS += apps/foo
   apps_foo_SOURCES = apps/foo.c
   ```

3. Write `tests/tmux/foo.sh`. Source `lib.sh`, launch the mini-app with `tmux_start`, drive it, assert.
4. Append the script to `TMUX_TESTS` in `tests/Makefile.am`.

Two patterns worth reusing from `scroll_multiline.sh`:

- **Sentinel sync**: append a unique character to a `send-keys` batch, then `tmux_wait_for` it. Confirms every keystroke was processed before assertions run.
- **Cleanup trap**: `trap 'tmux_kill "$SESSION"' EXIT` always fires, even on assertion failure. `tmux_start` enables `remain-on-exit` so a crashed mini-app leaves a debuggable pane — pair with `dump_pane` in failure paths.

## Contributing

See [AUTHORS](AUTHORS) for the list of contributors.

This project is licensed under the [MIT License](COPYING).
