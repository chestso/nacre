# nacre

**Homepage:** <https://chest.so/nacre/>

A C library for building terminal user interfaces with the
[Elm Architecture](https://guide.elm-lang.org/architecture/)
(Model-View-Update), translated into idiomatic C. nacre ships the whole stack
in one package: a runtime, a style/layout system, and a component collection.

**[Using nacre](docs/USING-NACRE.md) is the guide**: build an app from
nothing, see how a turn and a paint work, watch the Elm Architecture map onto
C, and find out where it bends. It walks through
[`docs/pulse.c`](docs/pulse.c), a complete app you can compile and run.

## Why "nacre"?

Nacre is mother-of-pearl: the iridescent material a shell builds up one thin
layer at a time, and the stuff pearls are made of. It fits a library that
composes a display layer by layer, and it joins the chest-and-treasure naming
family (chest, coffer, mudlark). The project was formerly called **boba**,
after the tapioca pearls in bubble tea — the pearl moved from the teacup to
the treasure chest.

## What nacre Provides

nacre has three parts:

**Runtime** (`TuiRuntime`) — owns the event loop, raw mode and signals.
It converts input to messages, calls your `update()`, executes the commands
that come back, calls `view()`, and reconciles the declared terminal state
into one write per frame. Two rendering modes: **alt-screen** (full-screen)
and **inline** (primary buffer, cursor-up repaint, like Python's pyrepl).
Runs on Unix (poll, termios, signals) and Windows (ConPTY or a real console,
`WaitForMultipleObjects` over the same declared sources — see
[ARCHITECTURE.md](ARCHITECTURE.md) § Runtime modes).

**Style** (`TuiStyle`) — A value-typed style record covering
colors (ANSI / 256 / truecolor / adaptive), text attributes, padding/margin,
alignment, and borders. Composable without mutation.

**Components** — Reusable UI building blocks:

- `textinput` — Text input with history, completion, Unicode support, multi-line editing, soft-wrap, syntax-highlighting callback, focus-aware styling
- `viewport` — Scrollable content area with software scrolling and tmux-style copy-mode
- `list_popup`, `statusline` — completion popup and a one-row chrome composer
- `stream` (`TuiTranscript`) — the streaming transcript: staged units, committed in one atomic write

## Getting started

```sh
./autogen.sh && ./configure --prefix="$HOME/.local" && make && make install
cc -o pulse docs/pulse.c $(pkg-config --cflags --libs nacre)
./pulse
```

That is a development install: `./configure` with no flag builds with
AddressSanitizer and UndefinedBehaviorSanitizer on Unix, and the installed
`nacre.pc` carries those sanitizer flags in its `Libs` line, so the `cc`
command above links against the archive that was actually installed. For a
production install, configure with `--enable-release` instead and the same
two commands produce an unsanitized build with an unsanitized `.pc`. Details
in [CONTRIBUTING.md](CONTRIBUTING.md) § Configure flags.

An app is one `TuiComponent`, and `update` is the only place state changes:

```c
typedef struct TuiComponent {
  TuiInitResult (*init)(void *config);                        /* model + optional command */
  TuiUpdateResult (*update)(TuiModel *model, TuiMsg msg);     /* handle a message */
  TuiView (*view)(const TuiModel *model, DynamicBuffer *out); /* content + declared modes */
  void (*free)(TuiModel *model);                              /* cleanup */
} TuiComponent;
```

`view()` writes content rows and returns a `TuiView` declaring what the
terminal should look like for that frame — render mode, mouse, keyboard
flags, bracketed paste, cursor, window title. The runtime diffs those
against the state it tracks, so there is no "enter alt screen" command to
remember.

### Where to read what

| Topic                                                        | Read                                                                                                       |
| ------------------------------------------------------------ | ---------------------------------------------------------------------------------------------------------- |
| Your first app, step by step                                 | [docs/USING-NACRE.md](docs/USING-NACRE.md) §1–2                                                            |
| A turn, a paint, and why one paint is one write              | [docs/USING-NACRE.md](docs/USING-NACRE.md) §3                                                              |
| `send` vs `post`, custom messages and commands               | [docs/USING-NACRE.md](docs/USING-NACRE.md) §1.3–1.4, §3.4                                                  |
| Where the design departs from Elm                            | [docs/USING-NACRE.md](docs/USING-NACRE.md) §4                                                              |
| Internals: core types, components, the frame, the parser     | [ARCHITECTURE.md](ARCHITECTURE.md)                                                                         |
| Building, configure flags, Windows/MSYS2, tests, conventions | [CONTRIBUTING.md](CONTRIBUTING.md)                                                                         |
| Message, command and view types                              | [`msg.h`](include/nacre/msg.h), [`cmd.h`](include/nacre/cmd.h), [`component.h`](include/nacre/component.h) |
| Every runtime knob, in the source's own words                | [`include/nacre/runtime.h`](include/nacre/runtime.h)                                                       |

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
    TV --> Reconcile["reconcile + plan<br/>against tracked terminal state"]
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

## Input Parsing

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

Pure GNU Autotools, no wrapper script:

```sh
./autogen.sh
./configure --prefix=$HOME/.local
make -j"$(nproc)"
make check          # unit tests + tmux end-to-end tests
make install
```

The default configuration is a development build with ASan and UBSan on Unix;
use `./configure --enable-release` for a production build, and `make format` to
run clang-format, shfmt and dprint. Because nacre installs only a static
archive, the sanitizer runtime is not recorded in it: `nacre.pc` carries the
sanitizer flags in its `Libs` line whenever the installed archive is
instrumented and leaves them out otherwise, so `pkg-config --libs nacre`
matches the build you installed. Configure flags, the Windows/MSYS2 build
and linking against the installed library are in
[CONTRIBUTING.md](CONTRIBUTING.md).

## Testing

`make check` runs both suites: hermetic unit tests under `tests/`, and
terminal end-to-end tests that drive a mini-app inside a real `tmux` session
(send keys, capture the pane, assert on the grid). The tmux scripts register
themselves only when `tmux` is found at configure time. Adding one, and the
layout of `tests/apps` and `tests/tmux`, is documented in
[CONTRIBUTING.md](CONTRIBUTING.md).

## Contributing

See [AUTHORS](AUTHORS) for the list of contributors.

This project is licensed under the [MIT License](COPYING).
