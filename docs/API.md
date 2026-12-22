# nacre API reference

The reference follows nacre's subsystems. Read the sections you need.
Each shows the entry points and ownership rules, with a small example. For the mental model and the design reasoning, see
[USING-NACRE.md](USING-NACRE.md); for internals,
[ARCHITECTURE.md](../ARCHITECTURE.md).

Every example here compiles against nacre **0.16.x**.

---

## Contents

1. [Getting started](#1-getting-started)
2. [Core types](#2-core-types)
3. [Runtime](#3-runtime)
4. [Messages](#4-messages)
5. [Commands](#5-commands)
6. [The view: content and declarations](#6-the-view-content-and-declarations)
7. [Event loop callbacks](#7-event-loop-callbacks)
8. [Styling and layout](#8-styling-and-layout)
9. [Text measurement](#9-text-measurement)
10. [Components](#10-components)
11. [Streaming transcript](#11-streaming-transcript)
12. [Terminal capability probe](#12-terminal-capability-probe)
13. [Utilities](#13-utilities)
14. [Embedding and testing](#14-embedding-and-testing)
15. [Rules and gotchas](#15-rules-and-gotchas)
16. [Header map](#16-header-map)

---

## 1. Getting started

### 1.1 Build

Link against an installed nacre with pkg-config:

```sh
cc -std=c11 -Wall -Wextra -Werror -o myapp myapp.c \
   $(pkg-config --cflags --libs nacre)
```

A default `./configure` build carries ASan+UBSan. Its `nacre.pc` puts
the sanitizer flags in `Libs`. Configure nacre with `--enable-release`
for shipping builds. Include the umbrella header:

```c
#include <nacre/tui.h>
```

or individual headers (`<nacre/runtime.h>`, `<nacre/components/textinput.h>`, …).

### 1.2 The smallest complete app

A counter app: `+` and `-` change the count, `q` quits. The rest of this
document covers the parts around it.

```c
#include <nacre/tui.h>
#include <stdio.h>
#include <stdlib.h>

typedef struct
{
    TuiModel base; /* MUST be first: update()/view() cast back */
    int count;
} App;

static TuiInitResult app_init(void *config)
{
    return tui_init_result((TuiModel *)config, NULL);
}

static TuiUpdateResult app_update(TuiModel *model, TuiMsg msg)
{
    App *a = (App *)model;
    switch ((int)msg.type) /* the cast keeps -Wswitch quiet (§4.4) */
    {
    case TUI_MSG_KEY_PRESS:
        if (msg.data.key.rune == '+')
            a->count++;
        if (msg.data.key.rune == '-')
            a->count--;
        if (msg.data.key.rune == 'q')
            return tui_update_result(tui_cmd_quit());
        break;
    case TUI_MSG_EOF:
    case TUI_MSG_INTERRUPT:
        return tui_update_result(tui_cmd_quit());
    default:
        break;
    }
    return tui_update_result_none();
}

static TuiView app_view(const TuiModel *model, DynamicBuffer *out)
{
    const App *a = (const App *)model;
    dynamic_buffer_append_printf(out, "count: %d  [+/-] q", a->count);
    dynamic_buffer_append_str(out, EL_TO_END); /* every row erases itself */

    TuiView v = tui_view_default(out);
    v.render_mode = TUI_RENDER_ALT_SCREEN;
    v.cursor = tui_cursor_at(1, 1);
    return v;
}

static void app_free(TuiModel *model)
{
    free(model);
}

static TuiComponent k_app = {
    .init = app_init,
    .update = app_update,
    .view = app_view,
    .free = app_free,
};

int main(void)
{
    App *a = calloc(1, sizeof *a);
    TuiRuntime *rt = tui_runtime_create(&k_app, a, NULL);
    if (!rt)
        return 1;
    int rc = tui_runtime_run(rt);
    tui_runtime_free(rt); /* frees `a` via component->free */
    return rc == 0 ? 0 : 1;
}
```

Notes that apply everywhere:

- `tui_runtime_create` calls `init`, then runs `init`'s Cmd, **before
  the first frame** (§3.1).
- `tui_runtime_run` owns raw mode, signals and the event loop; it returns
  0 on normal exit, -1 on error.
- `view` writes **content only**; declare terminal modes on the
  returned `TuiView` (§6).

---

## 2. Core types

### 2.1 `TuiComponent`: the vtable (`component.h`)

Every app (and every reusable widget) is four functions:

```c
typedef struct TuiComponent
{
    TuiInitResult   (*init)  (void *config);
    TuiUpdateResult (*update)(TuiModel *model, TuiMsg msg);
    TuiView         (*view)  (const TuiModel *model, DynamicBuffer *out);
    void            (*free)  (TuiModel *model);
} TuiComponent;
```

| Elm slot                       | nacre slot          | difference                                                 |
| ------------------------------ | ------------------- | ---------------------------------------------------------- |
| `init : Flags -> (Model, Cmd)` | `init(config)`      | same shape                                                 |
| `update : Msg -> Model -> …`   | `update(model,msg)` | the model is **mutated in place**; only the Cmd comes back |
| `view : Model -> Html Msg`     | `view(model,out)`   | writes bytes + returns declarations                        |
| `subscriptions : Model -> Sub` | `fill_io_sources`   | a pull callback re-asked before every wait (§7.1)          |

### 2.2 `TuiModel`: the base struct (`component.h`)

```c
struct TuiModel
{
    int type; /* component type identifier */
};
```

An empty base with one int. Put it **first** in your struct so the
`(MyApp *)model` cast in `update`/`view` is legal. One allocation is
usually the model, the app state, and the loop callbacks' `event_data`
at once.

### 2.3 `TuiMsg`: the tagged union (`msg.h`)

```c
typedef struct TuiMsg
{
    TuiMsgType type;
    union
    {
        TuiKeyMsg key;             /* TUI_MSG_KEY_PRESS       */
        TuiMouseMsg mouse;         /* TUI_MSG_MOUSE            */
        TuiWindowSizeMsg size;     /* TUI_MSG_WINDOW_SIZE      */
        TuiPasteMsg paste;         /* TUI_MSG_PASTE            */
        TuiStreamMsg stream;       /* TUI_MSG_STREAM_*         */
        TuiSubmitMsg submit;       /* TUI_MSG_TRANSCRIPT_SUBMIT*/
        void *custom;              /* app-defined (>= 1000)    */
    } data;
} TuiMsg;
```

Full catalogue in §4.

### 2.4 `TuiCmd`: the effect (`cmd.h`)

```c
struct TuiCmd
{
    TuiCmdType type;
    union { /* custom callback, batch, line, tab-complete, clipboard */ };
};
```

Returned from `update`/`init`; executed **immediately** by the runtime
after `update` returns (§5). Full catalogue in §5.

### 2.5 `TuiView`: content plus declarations (`component.h`)

What `view` returns: the content buffer, plus the terminal modes the
frame wants. Each paint, the runtime compares them with the terminal's
current state and sends only the changes. Full detail in §6.

---

## 3. Runtime

All functions take `TuiRuntime *rt` (opaque; created by
`tui_runtime_create`). Threading rule of thumb: everything in this
section runs on the **loop thread** unless noted.

### 3.1 Lifecycle

```c
TuiRuntime *tui_runtime_create(TuiComponent *component,
                               void *component_config,
                               const TuiRuntimeConfig *runtime_config);
void tui_runtime_free(TuiRuntime *runtime);
```

- `init(void *config)` receives `component_config`, typically your
  app struct.
- `runtime_config` may be `NULL` (defaults). Fields in §7.
- `create` calls `init`, then executes `init`'s Cmd, **before any
  frame**. Anything needing the terminal or the capability profile must
  wait for the first frame or `on_term_reply`.
- `free` releases the runtime and calls `component->free` on the model.

```c
TuiRuntime *rt = tui_runtime_create(&k_app, app, &cfg);
...
tui_runtime_free(rt);
```

### 3.2 The event loop

```c
int tui_runtime_run(TuiRuntime *runtime);   /* blocking; 0 ok, -1 error */
void tui_runtime_start(TuiRuntime *runtime);/* enter terminal modes      */
void tui_runtime_stop(TuiRuntime *runtime); /* reverse of start          */
```

`tui_runtime_run` owns raw mode, signals and `select()`/wait. Each
iteration (**turn**) dispatches at most one batch, then paints once:

```
wait (mailbox ⇒ 0, tick ETA, ESC deadline, probe deadline)
dispatch: mailbox round → stdin → parked ESC → io sources → tick → probe
if anything dispatched: flush()   ← ONE paint, ONE write
```

An iteration that dispatched nothing paints nothing. A full replacement
loop is possible; see §14.

### 3.3 Dispatch verbs

| Call                           | When the work happens                          | Legal from                                |
| ------------------------------ | ---------------------------------------------- | ----------------------------------------- |
| `tui_runtime_send(rt, msg)`    | **now**, synchronously (may re-enter `update`) | `update`, loop callbacks                  |
| `tui_runtime_post(rt, msg)`    | **next turn** (mailbox; never re-entrant)      | anywhere on the loop thread, incl. `view` |
| `tui_runtime_schedule(rt,cmd)` | next round, **before** messages                | loop thread                               |
| `tui_runtime_drain(rt)`        | one mailbox round, once                        | embedding loops                           |

```c
int tui_runtime_send(TuiRuntime *runtime, TuiMsg msg);
/* 1 = continue, 0 = should quit. Runs update(msg) + its Cmd NOW. */

void tui_runtime_post(TuiRuntime *runtime, TuiMsg msg);
/* Queued; delivered by the NEXT turn. The runtime frees the message
 * after dispatch (custom payloads remain yours; see §4.5). */

void tui_runtime_schedule(TuiRuntime *runtime, TuiCmd *cmd);
/* Runtime takes ownership of the cmd. */

void tui_runtime_drain(TuiRuntime *runtime);
/* ONE round of the mailbox: swap-and-process what is queued, once.
 * A post made during a round is the NEXT round's. */
```

Pick `send` or `post` by ordering. `send` re-enters
`update` and yields one paint. `post` defers a turn and yields one
extra paint. A foreign thread gets neither: it declares a
wake source in `fill_io_sources` and posts from `on_io_ready` (§7.1).

```c
/* Inside update(): */
case TUI_MSG_KEY_PRESS:
    if (msg.data.key.rune == 'r')
        tui_runtime_post(a->rt, load_config_cmd_result()); /* next turn */
    return tui_update_result_none();
```

### 3.4 Input

```c
int tui_runtime_process_input(TuiRuntime *runtime,
                              const unsigned char *input, size_t len);
/* Feed raw terminal bytes: parse → dispatch each message.
 * 1 = continue, 0 = should quit. */

int tui_runtime_input_timeout_ms(TuiRuntime *runtime);
/* ms until a parked lone ESC becomes the Escape key, or -1.
 * TUI_ESC_TIMEOUT_MS is 50. */

int tui_runtime_input_expire(TuiRuntime *runtime);
/* Deliver a parked ESC whose deadline passed. 1 = delivered a key. */
```

The parser holds a lone ESC until the next byte decides (Escape key vs
start of a sequence). `tui_runtime_run` folds the deadline into its
wait; a hand-rolled loop must call `input_expire` when the ETA hits 0.

### 3.5 Painting and inspection

```c
void tui_runtime_flush(TuiRuntime *runtime);
/* Render + paint: transcript commit pass, view(), probe advance,
 * then compare with terminal state and deliver in ONE write. */

const char *tui_runtime_render(TuiRuntime *runtime);
/* Last rendered view bytes. Owned by the runtime; do not free. */

TuiModel *tui_runtime_model(TuiRuntime *runtime);
int tui_runtime_should_quit(TuiRuntime *runtime);
int tui_runtime_get_width(TuiRuntime *runtime);
int tui_runtime_get_height(TuiRuntime *runtime);
```

**One paint = one write.** A flush reaches the terminal in a single
write. If it wrote twice, the terminal could show a half-finished frame
(ConPTY presents each write as its own frame). Never call `flush` from
inside `update` or `view`; the turn paints once.

Inline-mode exits:

```c
void tui_runtime_finish_inline(TuiRuntime *runtime);
/* Move past all rendered content and write \r\n, so later direct
 * output appears BELOW the frame (scrollback). Call before printing
 * anything of your own in inline mode. */

void tui_runtime_clear_inline(TuiRuntime *runtime);
/* Erase the live frame in place; the area is free for direct output. */
```

### 3.6 Deprecated entry points

```c
NACRE_DEPRECATED void tui_runtime_quit(TuiRuntime *runtime);
/* Return tui_cmd_quit() from update() instead. */

NACRE_DEPRECATED void tui_runtime_exec(TuiRuntime *runtime, TuiCmd *cmd);
/* Execute a Cmd outside update(). Call it only from code that is not
 * inside update() or view(). If a message handler needs the effect,
 * return the Cmd from update() instead. */
```

---

## 4. Messages

### 4.1 Built-in message types (`msg.h`)

| Type                                                 | Payload (`msg.data.*`) | Meaning                            |
| ---------------------------------------------------- | ---------------------- | ---------------------------------- |
| `TUI_MSG_NONE`                                       | —                      | null message                       |
| `TUI_MSG_KEY_PRESS`                                  | `key`                  | key press (default action)         |
| `TUI_MSG_MOUSE`                                      | `mouse`                | mouse press/release/motion         |
| `TUI_MSG_WINDOW_SIZE`                                | `size`                 | terminal resized                   |
| `TUI_MSG_FOCUS`                                      | —                      | component gained focus             |
| `TUI_MSG_BLUR`                                       | —                      | component lost focus               |
| `TUI_MSG_LINE_SUBMIT`                                | —                      | Enter in single-line mode          |
| `TUI_MSG_EOF`                                        | —                      | Ctrl+D (meaning is the app's call) |
| `TUI_MSG_INTERRUPT`                                  | —                      | Ctrl+C                             |
| `TUI_MSG_PASTE_START` / `_PASTE` / `_PASTE_END`      | `paste` on `_PASTE`    | bracketed paste                    |
| `TUI_MSG_STREAM_DELTA` / `_TEXT` / `_IMAGE` / `_END` | `stream`               | transcript streams (§11)           |
| `TUI_MSG_TRANSCRIPT_SUBMIT` / `_CLEAR`               | `submit` / —           | transcript (§11)                   |
| `TUI_MSG_CLIPBOARD`                                  | `clip`                 | OSC 5522 clipboard event (§7.5)    |
| `TUI_MSG_CUSTOM_BASE` (1000)                         | `custom`               | app-defined                        |

### 4.2 Key events

```c
typedef struct
{
    int key;             /* TuiKeyCode, or 0 for a regular character */
    uint32_t rune;       /* Unicode codepoint for regular characters */
    int mods;            /* TuiKeyMod flags */
    TuiKeyAction action; /* PRESS (default) or RELEASE */
    char text[TUI_KEY_TEXT_MAX]; /* produced text, if the terminal reported it */
    int text_len;        /* 0 = not reported */
} TuiKeyMsg;
```

Special keys are `TuiKeyCode` values (`TUI_KEY_ENTER`, `TUI_KEY_UP`,
`TUI_KEY_F1`…`TUI_KEY_F12`, `TUI_KEY_ESCAPE`, …); printable characters
arrive with `key == 0` and `rune` set. Modifiers: `TUI_MOD_CTRL`,
`TUI_MOD_ALT`, `TUI_MOD_SHIFT`, `TUI_MOD_META`. Release events only
arrive under the Kitty keyboard protocol (§6.3).

```c
case TUI_MSG_KEY_PRESS:
    if (tui_msg_is_key(msg, TUI_KEY_ENTER))
        ...;
    if (tui_msg_is_char(msg, 's') && tui_msg_has_mod(msg, TUI_MOD_CTRL))
        ...;
```

Helpers: `tui_msg_is_key(msg, key)`, `tui_msg_is_char(msg, rune)`,
`tui_msg_has_mod(msg, mod)`.

### 4.3 Constructors

```c
TuiMsg tui_msg_none(void);
TuiMsg tui_msg_key(int key, uint32_t rune, int mods);
TuiMsg tui_msg_key_release(int key, uint32_t rune, int mods);
TuiMsg tui_msg_char(uint32_t rune, int mods);
TuiMsg tui_msg_window_size(int width, int height);
TuiMsg tui_msg_focus(void);
TuiMsg tui_msg_blur(void);
TuiMsg tui_msg_interrupt(void);
TuiMsg tui_msg_eof(void);
TuiMsg tui_msg_mouse(TuiMouseButton button, TuiMouseAction action,
                     int col, int row, int mods);   /* col/row 1-indexed */
TuiMsg tui_msg_paste_start(void);
TuiMsg tui_msg_paste(char *text, size_t len);       /* takes ownership */
TuiMsg tui_msg_paste_end(void);
TuiMsg tui_msg_clipboard(const TuiClipboardMsg *m); /* takes ownership */
TuiMsg tui_msg_custom(int type, void *data);        /* type >= 1000 */
```

`TUI_MSG_CLIPBOARD` carries one completed OSC 5522 transfer:

```c
typedef enum
{
    TUI_CLIP_TYPES = 1, /* data: space-separated MIME list */
    TUI_CLIP_DATA,      /* mime + data: one type's bytes */
    TUI_CLIP_ERROR,     /* data: status text (EPERM, EIO, EFBIG, ...) */
} TuiClipboardKind;

typedef struct
{
    TuiClipboardKind kind;
    int primary; /* loc=primary was seen */
    char *id;    /* owned or NULL */
    char *pw;    /* owned or NULL: the paste event's one-time password */
    char *mime;  /* owned; DATA only, else NULL */
    char *data;  /* owned, NUL-terminated; `len` bytes */
    size_t len;
} TuiClipboardMsg;
```

Use these to drive an app from tests or from embedding code:

```c
tui_runtime_send(rt, tui_msg_key(TUI_KEY_ENTER, 0, 0));
tui_runtime_process_input(rt, (const unsigned char *)"hello", 5);
```

### 4.4 Custom messages

Number your own types from `TUI_MSG_CUSTOM_BASE` (1000) up; below that
you collide with nacre's types. `TuiMsg.type` is an enum that does not
contain your numbers, so cast: `switch ((int)msg.type)`. Without the
cast, `-Werror=switch` rejects the file.

```c
enum { APP_REFRESHED = TUI_MSG_CUSTOM_BASE + 1 };

/* produce: */
tui_runtime_post(rt, tui_msg_custom(APP_REFRESHED, payload));

/* consume: */
case APP_REFRESHED:
    free(msg.data.custom);   /* a custom payload is the app's to free */
    break;
```

### 4.5 Ownership

- `tui_msg_free(msg)` frees the payloads nacre knows about (paste,
  stream, submit, clipboard). It is safe to call repeatedly.
- It does **not** touch `data.custom`: whoever consumes a custom
  message frees its payload (or passes it on).
- The runtime frees messages it drains from the mailbox. A message you
  `send` yourself is yours: free any heap payload after the call.

---

## 5. Commands

### 5.1 Built-in command types (`cmd.h`)

| Type                         | Effect when executed                                |
| ---------------------------- | --------------------------------------------------- |
| `TUI_CMD_NONE`               | nothing                                             |
| `TUI_CMD_QUIT`               | ends the loop at the next turn                      |
| `TUI_CMD_BATCH`              | runs children in order; a child returning 0 aborts  |
| `TUI_CMD_CLIPBOARD_COPY`     | `clipboard_handler` if installed, else OSC 52       |
| `TUI_CMD_CLIPBOARD_READ`     | OSC 5522 read request (enables capture, emits)      |
| `TUI_CMD_LINE_SUBMIT`        | delegated to `cmd_handler` (handler owns the cmd)   |
| `TUI_CMD_TAB_COMPLETE`       | delegated to `cmd_handler` (handler owns the cmd)   |
| `TUI_CMD_CUSTOM_BASE` (1000) | calls your callback; its message re-enters `update` |

A returned Cmd runs **immediately** inside the same `send`: after
`update` has returned, but before the turn's paint. That is why a custom
command's result can appear in the same frame as the key that triggered
it.

### 5.2 Constructors

```c
TuiCmd *tui_cmd_none(void);
TuiCmd *tui_cmd_quit(void);
TuiCmd *tui_cmd_batch(TuiCmd **cmds, int count);
TuiCmd *tui_cmd_batch2(TuiCmd *cmd1, TuiCmd *cmd2); /* skips NULLs */
TuiCmd *tui_cmd_custom(TuiCmdCallback cb, void *data,
                       void (*free_data)(void *));
TuiCmd *tui_cmd_line_submit(char *line);            /* takes ownership */
TuiCmd *tui_cmd_tab_complete(char *prefix, int word_start);
TuiCmd *tui_cmd_clipboard_copy(const char *text, size_t len); /* copies */
TuiCmd *tui_cmd_clipboard_read(const char *mimes, const char *password,
                               const char *name, int primary); /* copies */
void tui_cmd_free(TuiCmd *cmd);
int tui_cmd_is_none(TuiCmd *cmd);
```

Return them from `update` wrapped in a result:

```c
return tui_update_result(tui_cmd_quit());   /* with a Cmd   */
return tui_update_result_none();            /* without one  */
```

### 5.3 Custom commands

```c
typedef TuiMsg (*TuiCmdCallback)(void *data);

static TuiMsg fetch_done(void *data)
{
    char *body = do_the_work(data);          /* your code    */
    return body ? tui_msg_custom(APP_FETCHED, body)
                : tui_msg_none();            /* no message → no update */
}

/* in update(): */
case TUI_MSG_KEY_PRESS:
    if (msg.data.key.rune == 'f')
        return tui_update_result(
            tui_cmd_custom(fetch_done, strdup(url), free));
```

Execution order inside `execute_cmd`:

```
cb(data) → returned TuiMsg → tui_runtime_send(msg) → tui_cmd_free(cmd)
                                                        └─ free_data(data)
```

Two payloads, two owners: `data` lives until `free_data`; the message's
custom payload lives until its handler frees it. Returning
`tui_msg_none()` skips the nested `update`.

To land the effect one round later, have the callback post its message
with `tui_runtime_post` instead of returning it. Or defer the whole
command with `tui_runtime_schedule(rt, cmd)`.

### 5.4 Ownership

The runtime always frees the Cmd, except in the `cmd_handler` branch
(`TUI_CMD_LINE_SUBMIT` / `TUI_CMD_TAB_COMPLETE`). There the handler owns
the command and must free it. This is the only ownership exception.

---

## 6. The view: content and declarations

`view` produces two things: **content bytes** appended to `out`, and a
`TuiView` saying which terminal modes the frame wants. Each paint, the
runtime compares them with what the terminal already has and sends only
the changes.

### 6.1 Writing content

Separate rows with `"\r\n"` (the runtime counts frame rows by `\n`).
No cursor moves, no erase-screen, no SGR framing of your own; those
are declarations or styling. Two rules that prevent the classic bugs:

1. **Every row erases itself**: end each row with `EL_TO_END` before
   the `\r\n`. The inline plan only wipes rows _below_ the new content.
   Without `EL_TO_END`, a row that shrinks keeps its old tail.
2. **No leading `\r`** in inline content: the runtime anchors row 0.

```c
static TuiView app_view(const TuiModel *model, DynamicBuffer *out)
{
    const App *a = (const App *)model;
    dynamic_buffer_append_printf(out, "user:%s  %dx%d", a->user,
                                 a->w, a->h);
    dynamic_buffer_append_str(out, EL_TO_END);
    dynamic_buffer_append_str(out, "\r\n");
    dynamic_buffer_append_str(out, "> ");
    dynamic_buffer_append_str(out, EL_TO_END);

    TuiView v = tui_view_default(out);
    v.render_mode = TUI_RENDER_INLINE;
    v.cursor = tui_cursor_at(2, 3);   /* after "> " */
    return v;
}
```

### 6.2 `TuiView` fields (`component.h`)

```c
typedef struct TuiView
{
    DynamicBuffer *layer;             /* the content buffer (tui_view_default sets it) */
    TuiRenderMode render_mode;        /* ALT_SCREEN (default) or INLINE */
    TuiMouseMode mouse_mode;          /* NONE / CELL_MOTION / ALL_MOTION */
    TuiKeyboardEnhancements kbd_enhancements;
    int bracketed_paste;              /* 1 = enable */
    int clipboard_events;             /* 1 = enable OSC 5522 paste events */
    const char *window_title;         /* NULL = leave alone */
    int probe_terminal;               /* 1 = ask the terminal's capabilities once */
    TuiCursor cursor;                 /* placement + visibility */
} TuiView;
```

```c
TuiView tui_view_default(DynamicBuffer *layer);  /* all modes off */
TuiCursor tui_cursor_at(int row, int col);       /* 1-indexed, visible */
TuiCursor tui_cursor_hidden(void);
```

### 6.3 Render modes

- `TUI_RENDER_ALT_SCREEN` (default): full-screen alternate buffer;
  repaint from (1,1) each frame.
- `TUI_RENDER_INLINE`: primary buffer, frame rewritten in place above
  the prompt (chat/REPL shape). Exit with `tui_runtime_finish_inline`
  before printing anything of your own.

### 6.4 Keyboard enhancements

Kitty-protocol tiers, cumulative:

| Bit                      | Gives                                                    |
| ------------------------ | -------------------------------------------------------- |
| `TUI_KBD_KITTY`          | Esc/alt/ctrl keys as CSI u (disambiguated)               |
| `TUI_KBD_KITTY_ALL_KEYS` | every key reported as escape code (Shift+Enter tellable) |
| `TUI_KBD_KITTY_TEXT`     | produced text rides the event (`text[]` in `TuiKeyMsg`)  |

Declare on the view; the runtime pushes/pops the terminal's stack as
frames change. Key release events only exist at these tiers.

---

## 7. Event loop callbacks

Set on `TuiRuntimeConfig`; all receive `event_data` (your context
pointer) and run on the loop thread.

```c
typedef struct TuiRuntimeConfig
{
    int raw_mode;               /* raw terminal mode */
    FILE *output;               /* NULL = stdout */
    TuiCmdHandler cmd_handler;  /* app handler for LINE_SUBMIT / TAB_COMPLETE */
    void *cmd_handler_data;
    TuiWidthModel width_model;  /* AUTO (0) = detect from environment */
    int probe_timeout_ms;       /* 0 = default (250); negative = no deadline */
    TuiFillIoSources fill_io_sources;
    TuiOnIoReady on_io_ready;
    TuiOnTick on_tick;
    TuiGetTickTimeoutMs get_tick_timeout_ms;
    TuiOnResize on_resize;
    TuiOnStdinProcessed on_stdin_processed;
    TuiOnTermReply on_term_reply;
    void *event_data;
    TuiClipboardHandler clipboard_handler;
    void *clipboard_handler_data;
    size_t clipboard_max_bytes; /* cap on one 5522 transfer; 0 = 16 MiB */
} TuiRuntimeConfig;
```

### 7.1 Subscriptions: `fill_io_sources` / `on_io_ready`

The runtime asks **before every wait** which fds you want to watch, and
tracks changes itself. Return a shorter list to stop watching a source;
there is no register/unregister call.

```c
static size_t app_fill(TuiIoSource *out, size_t cap, void *ud)
{
    App *a = ud;
    if (!out || cap == 0 || a->sock < 0)
        return 0;
    out[0].handle = a->sock;
    out[0].flags = TUI_IO_READ;   /* TUI_IO_READ | TUI_IO_WRITE */
    out[0].kind = TUI_SRC_FD;     /* FD | SOCKET | HANDLE (Windows) */
    return 1;
}

static void app_io_ready(intptr_t handle, unsigned ready, void *ud)
{
    App *a = ud;
    /* consume the fd here, then: */
    tui_runtime_post(a->rt, tui_msg_custom(APP_IO, NULL));
}
```

Rules for consumers:

- expect spurious wakeups; re-check state;
- **clear `TUI_IO_WRITE` when drained**, or the loop spins at 100% CPU;
- never declare the same handle twice;
- EOF is readable: dispatch a closed peer as READ;
- `TUI_SRC_HANDLE` sources must be auto-reset events (the loop resets
  nothing it did not create);
- the array is zeroed before each call; `TUI_IO_SOURCE_MAX` is 32.

A thread **outside** the loop cannot wake it by posting alone. Declare
its wake source here (pipe, eventfd, auto-reset event) and post from
`on_io_ready`.

### 7.2 Ticks: `get_tick_timeout_ms` + `on_tick`

A tick is a **pair**: the ETA callback answers "when is my next timed
event?", `on_tick` is the event. Return the **time left** on your
deadline. A fixed period fails here: every early wake restarts the
count, and the tick may never fire.

```c
static void app_tick(void *ud)
{
    App *a = ud;
    a->next_due_ms = now_ms() + 250;   /* re-arm the ABSOLUTE deadline */
    ...                                 /* mutate the model directly, or post */
}

static int app_tick_ms(void *ud)
{
    App *a = ud;
    if (!a->timer_on)
        return -1;                      /* nothing armed: block */
    long long left = a->next_due_ms - now_ms();
    return left > 0 ? (int)left : 0;    /* 0 = due now */
}
```

`-1` = no tick (loop blocks); `0` = due now (dispatched this iteration).
With no `get_tick_timeout_ms` installed, `on_tick` never fires.

### 7.3 Resize, stdin, term reply

```c
void (*on_resize)(int width, int height, void *ud);
/* Terminal resized; runtime dimensions already updated. */

void (*on_stdin_processed)(void *ud);
/* After an stdin batch went through the parser. */

void (*on_term_reply)(const TuiTerminalProfile *profile, void *ud);
/* Capability probe result: fires exactly once, on the loop thread.
 * POST from here; never commit from inside the callback (§12). */
```

### 7.4 Clipboard override

```c
void (*clipboard_handler)(const char *text, size_t len, void *ud);
```

If installed, `TUI_CMD_CLIPBOARD_COPY` calls this instead of emitting
OSC 52, for terminals without OSC 52 (VTE-based ones especially). The
text is borrowed (runtime-owned).

### 7.5 Clipboard read (OSC 5522)

The read side asks the terminal for the clipboard through the protocol
kitty, Ghostty and portty speak (paste events + one-time-password reads):

1. Wait for the capability probe, then declare `TuiView.clipboard_events = 1` when `profile->clipboard_events` is set. The runtime emits
   `CSI ? 5522 h`, enables the parser's reassembler, and disables the
   mode at teardown.
2. The user's terminal paste key arrives as a `TUI_MSG_CLIPBOARD` with
   `kind == TUI_CLIP_TYPES` — `data` is the space-separated MIME list and
   `pw` the one-time password.
3. Pick a type and return `tui_cmd_clipboard_read(mime, pw, "Paste
   event", primary)` from `update`. The runtime emits one read request
   (`ansi_format_clipboard_read`); the reply completes as a
   `TUI_MSG_CLIPBOARD` with `kind == TUI_CLIP_DATA` (bytes in
   `mime`/`data`) or `TUI_CLIP_ERROR` (`EPERM`, `EIO`, `EFBIG`,
   `ENODATA`, ...). `TuiRuntimeConfig.clipboard_max_bytes` bounds one
   transfer (0 = 16 MiB). **The app owns the timeout and what a type
   means**; nacre only formats the request and reassembles the reply.

Windows: ConPTY may not pass 5522; the probe then never sees an answer
and the app never enables the mode.

---

## 8. Styling and layout

`style.h` provides colors, styled text, borders, and layout helpers.
Constructors return values; render functions return malloc'd strings
the caller frees.

### 8.1 Colors

```c
TuiColor tui_color_none(void);
TuiColor tui_color_ansi(int n);            /* 0..15 → ANSI16, 16..255 → ANSI256 */
TuiColor tui_color_rgb(uint8_t r, uint8_t g, uint8_t b);
TuiColor tui_color_hex(const char *hex);   /* "#rrggbb" or "rrggbb" */
TuiColor tui_color_adaptive(TuiColor light, TuiColor dark);

int tui_has_dark_background(void);         /* TUI_DARK / COLORFGBG / default dark */

size_t tui_color_format_fg(TuiColor c, char *buf, size_t bufsize);
size_t tui_color_format_bg(TuiColor c, char *buf, size_t bufsize);
```

### 8.2 Styles

A `TuiStyle` is a value; the setters return modified copies, so they
chain:

```c
TuiStyle s = tui_style_bold(
    tui_style_foreground(tui_style_new(), tui_color_hex("#ff8800")), 1);
s = tui_style_padding_x(s, 1);
s = tui_style_border(s, &TUI_BORDER_ROUNDED);

char *html = tui_style_render(&s, "hello");   /* malloc'd; caller frees */
free(html);
```

Setters: `foreground`, `background`, `bold`, `italic`, `underline`,
`strikethrough`, `reverse`, `blink`, `faint`, `width`,
`height`, `padding[_all/_x/_y]`, `margin[_all/_x/_y]`, `align_h`,
`align_v`, `border`, `border_foreground`, `border_background`, `inline`.
Box-model fields (-1 = unset) control sizing; `inline_` renders
SGR-only, ignoring the box model.

Measure without rendering:

```c
int w = tui_style_get_width(&s, "hello");   /* display columns */
int h = tui_style_get_height(&s, "hello");  /* lines */
```

### 8.3 Borders

Prefab edges (one display column wide): `TUI_BORDER_NORMAL` (`┌─┐│└─┘`),
`TUI_BORDER_ROUNDED`, `TUI_BORDER_THICK`, `TUI_BORDER_DOUBLE`,
`TUI_BORDER_HIDDEN`.

```c
char *edge = tui_border_render_horizontal(&TUI_BORDER_ROUNDED,
                                          /*top=*/1, /*width=*/40,
                                          &title_style, " chat ",
                                          TUI_BORDER_TITLE_CENTER, 1, 1);
```

### 8.4 Layout primitives

```c
char *tui_place(int width, int height, int halign, int valign,
                const char *content);
/* Place within a box; pads/truncates to the box. */

char *tui_join_horizontal(int valign, const char *const *blocks, int n);
/* Side-by-side multi-line blocks. */

char *tui_join_vertical(int halign, const char *const *blocks, int n);
/* Stacked multi-line blocks. */
```

---

## 9. Text measurement

Grapheme clusters are the counting unit for columns.
`unicode.h` measures characters and widths; `text.h` fits text into a
column limit.

### 9.1 Width models (`unicode.h`)

Cell width is a **terminal property**. The runtime pins it at startup,
from the environment or `TuiRuntimeConfig.width_model`. It stays fixed
for the runtime's lifetime: it decides committed scrollback geometry.

| Model                     | Rule                                       |
| ------------------------- | ------------------------------------------ |
| `TUI_WIDTH_MODEL_GRID`    | xterm/Windows Terminal grid rule (default) |
| `TUI_WIDTH_MODEL_WCWIDTH` | strict wcwidth                             |
| `TUI_WIDTH_MODEL_UTS51`   | portty's text-presentation rule            |
| `TUI_WIDTH_MODEL_KITTY`   | kitty's selector resolution                |
| `TUI_WIDTH_MODEL_AUTO`    | config-only: "use the ambient model"       |

```c
TuiWidthModel tui_width_model(void);            /* ambient, process-wide */
int tui_width_model_set(TuiWidthModel m);       /* 0 = refused (live pin) */
const char *tui_width_model_name(TuiWidthModel m);
TuiWidthModel tui_width_model_detect_env(void); /* the startup grammar */
```

### 9.2 Clusters and widths

```c
int tui_next_cluster(const char *utf8, size_t len, size_t *bytes);
/* Width of the next grapheme cluster; advances *bytes past it.
 * *bytes == 0 at end of input. THE column-safe walk unit. */

size_t tui_prev_cluster(const char *text, size_t len, size_t pos);
/* Start of the cluster ending at/containing pos; the editing counterpart. */

int tui_utf8_display_width(const char *str);            /* NUL-terminated */
int tui_utf8_display_width_n(const char *text, size_t len);
size_t tui_utf8_display_width_ansi(const char *text, size_t len);
/* ...skips ANSI escape sequences (they occupy no columns). */

uint32_t tui_utf8_decode(const char *ptr, int len);
int tui_utf8_encode(uint32_t cp, char buf[5]);
int tui_utf8_char_len(const char *ptr);
size_t tui_utf8_prev_char(const char *text, size_t pos);
size_t tui_utf8_byte_offset(const char *text, size_t text_len, int cp_index);
int tui_utf8_cp_index(const char *text, size_t byte_pos);
```

Each width function has a `_model` twin taking an explicit
`TuiWidthModel`.

Walking a string by columns:

```c
size_t i = 0;
while (i < len) {
    size_t step;
    int w = tui_next_cluster(text + i, len - i, &step);
    /* emit one cluster, account for w columns */
    i += step;
}
```

### 9.3 Fitting a column limit (`text.h`)

Finds the longest prefix of `text` that fits `cols` display columns.
Escape sequences take no columns, clusters are never split, and an
optional hook runs before each cluster:

```c
typedef struct TuiTextFit
{
    size_t bytes;  /* input bytes consumed (escapes included) */
    int cols;      /* display columns occupied */
    int clipped;   /* 1 when input remains after the prefix */
} TuiTextFit;

TuiTextFit tui_text_fit(const char *text, size_t len, int cols,
                        int at_least_one);

TuiTextFit tui_text_emit(DynamicBuffer *out, const char *text, size_t len,
                         int cols, int at_least_one,
                         TuiTextClusterFn on_cluster, void *user);
/* out == NULL measures without emitting. on_cluster fires before each
 * TEXT cluster with its starting column and width. */
```

`at_least_one` takes the first cluster even when it alone exceeds the
limit. Chunked walks use it to guarantee progress.

---

## 10. Components

Reusable widgets, each an opaque model with create/free/update/view
plus accessors. Call the widget's `update`/`view` from your own
component, and forward `TUI_MSG_WINDOW_SIZE` to it. Need a
`TuiComponent`? Take its `*_component()` function.

### 10.1 `textinput`: text editing (`components/textinput.h`)

Single/multi-line editor: UTF-8, kill ring, undo, selection, history,
completion insertion, styled spans, clip/wrap modes, vertical windowing.

```c
TuiTextInput *tui_textinput_create(const TuiTextInputConfig *config);
/* config (all optional): placeholder, prompt, multiline, wrap, rows,
 * geometry. NULL = defaults. */
void tui_textinput_free(TuiTextInput *input);

TuiUpdateResult tui_textinput_update(TuiTextInput *input, TuiMsg msg);
void tui_textinput_view(const TuiTextInput *input, DynamicBuffer *out);
const TuiComponent *tui_textinput_component(void);
```

Geometry is one struct, set with one call:

```c
TuiTextInputGeometry g = { 0 };   /* NATURAL sizing, INLINE placement */
g.sizing = TUI_TEXTINPUT_FLOW;    /* or FIXED: app owns width/rows    */
g.reserve_above = 1;              /* FLOW: rows the app paints above  */
g.reserve_below = 1;
tui_textinput_set_geometry(input, &g);
```

Content and cursor:

```c
const char *tui_textinput_text(const TuiTextInput *input); /* borrowed */
size_t tui_textinput_len(const TuiTextInput *input);
void tui_textinput_set_text(TuiTextInput *input, const char *text);
void tui_textinput_clear(TuiTextInput *input);
size_t tui_textinput_cursor(const TuiTextInput *input);       /* byte offset */
void tui_textinput_set_cursor(TuiTextInput *input, size_t pos);
uint64_t tui_textinput_revision(const TuiTextInput *input);   /* edits counter */
```

Selection, completion, history:

```c
int tui_textinput_has_selection(const TuiTextInput *input);
int tui_textinput_selection_range(const TuiTextInput *input,
                                  size_t *start, size_t *end);
char *tui_textinput_word_at_cursor(const TuiTextInput *input, int *word_start);
void tui_textinput_insert_completion(TuiTextInput *input, int word_start,
                                     const char *word);
void tui_textinput_replace_range(TuiTextInput *input, size_t start,
                                 size_t end, const char *text);
void tui_textinput_history_add(TuiTextInput *input, const char *line);
const char *tui_textinput_history_entry(const TuiTextInput *input, int index);
```

Presentation:

```c
void tui_textinput_set_prompt(TuiTextInput *input, const char *prompt);
void tui_textinput_set_echo_mode(TuiTextInput *input, int mode); /* 1 = masked */
void tui_textinput_set_wrap(TuiTextInput *input, TuiTextInputWrap mode);
int tui_textinput_set_spans(TuiTextInput *input, const TuiTextSpan *spans,
                            size_t n);   /* styled ranges; -1 = bad set */
TuiCursor tui_textinput_cursor_pos(const TuiTextInput *input);
/* Feed to TuiView.cursor. Hidden when unfocused or off-window. */
```

Clipboard events reach you through a hook:

```c
void tui_textinput_set_clipboard_hook(TuiTextInput *input,
                                      TuiTextInputClipboardFn fn,
                                      void *userdata);
/* kinds: KILL, COPY, CUT, PASTE_REQUEST (text == NULL: you own the
 * read and post a TUI_MSG_PASTE). */
```

Forward `TUI_MSG_WINDOW_SIZE` to the input from your `update`. Without
it the input does not know the screen exists. It can paint past the
bottom.

### 10.2 `statusline`: one chrome row (`components/statusline.h`)

A full-width row built from ordered segments. You declare the segments;
the component fits them to the terminal width (shrinking, cutting with
`…`, dropping when needed). Setters lay the row out immediately;
`view` writes the finished bytes.

```c
TuiStatusLine *sl = tui_statusline_create();

TuiSegment segs[2] = {
    { .text = " main ", .align = TUI_SEGMENT_LEFT, .priority = 0 },
    { .text = "utf-8", .align = TUI_SEGMENT_RIGHT, .priority = 1 },
};
tui_statusline_set_segments(sl, segs, 2);   /* copies texts; lays out */

void tui_statusline_view(const TuiStatusLine *sl, DynamicBuffer *out);
/* EL + the laid-out row. No leading CR, no trailing newline:
 * the caller owns position and separator. */
```

Segments carry `text`/`len` (the setter copies), `style`, `align`,
`priority`, `min_cols`, `pad_left`. LEFT packs left, RIGHT packs right,
FILL absorbs slack. Higher priority shrinks first; 0 = fixed. Update
with `TUI_MSG_WINDOW_SIZE` via `tui_statusline_update`, or call
`tui_statusline_set_terminal_width` directly.

### 10.3 `list_popup`: completion popup (`components/list_popup.h`)

Scrollable popup list for REPL completion: rounded border, highlighted
selection, optional title, filter-as-view, metadata column, empty/footer
rows. Purely presentational: the parent routes keys.

```c
TuiListPopup *popup = tui_list_popup_create();
const char *items[] = { "git push", "git pull", "git rebase" };
tui_list_popup_set_items(popup, items, 3);
tui_list_popup_show(popup, /*word_start=*/2);

/* parent's key routing: */
if (tui_list_popup_move_down(popup))
    ...;                                   /* selection changed */
const char *pick = tui_list_popup_selected_text(popup);
tui_list_popup_hide(popup);

void tui_list_popup_view(const TuiListPopup *popup, DynamicBuffer *out);
/* No bytes when hidden. */
```

Also: `set_items_meta` (right-aligned second column), `set_filter`
(case-insensitive AND tokens), `set_empty_text`, `set_footer`,
`set_selected`, `filtered_count`/`filtered_text`, `move_top`/`bottom`/
`page_up`/`page_down`, `set_colors`, `set_selected_reverse`.

### 10.4 `viewport`: scrolling pane (`components/viewport.h`)

Software-scrolling viewport: lines stored in memory, absolute-position
rendering, copy mode with selection extraction.

```c
TuiViewport *vp = tui_viewport_create();
tui_viewport_append(vp, text, len);
tui_viewport_set_size(vp, width, height);
tui_viewport_set_auto_scroll(vp, 1);
tui_viewport_scroll_to_bottom(vp);

void tui_viewport_view(const TuiViewport *vp, DynamicBuffer *out);
TuiCursor tui_viewport_cursor_pos(const TuiViewport *vp);
/* Visible only when focused AND in copy mode. */
```

Copy mode: `enter_copy_mode`/`exit_copy_mode`,
`extract_selection` (malloc'd plain text), `contains` (mouse hit-test).
Scrolling: `scroll_up/down`, `page_up/down`, `at_bottom`. Config:
`set_max_lines`, `set_wrap_mode`, `set_word_wrap`,
`set_render_position`. Focus goes through `TUI_MSG_FOCUS` /
`TUI_MSG_BLUR` sent to the viewport's component vtable
(`tui_viewport_component()`); `tui_viewport_set_focused` is deprecated.

### 10.5 Composing widgets

The runtime manages one model. Embed widgets as fields of your own
model, route messages in your `update`, and draw them in your `view`.

```c
typedef struct
{
    TuiModel base;
    TuiTextInput *input;
    TuiViewport *viewport;
    int focus_idx; /* 0 = input, 1 = viewport */
} App;
```

Route messages from your `update`:

```c
case TUI_MSG_WINDOW_SIZE:
    tui_viewport_set_size(a->viewport, msg.data.size.width,
                          msg.data.size.height - 3);
    return tui_textinput_update(a->input, msg);

case TUI_MSG_KEY_PRESS:
    return tui_textinput_update(a->input, msg);
```

Draw children from your `view`, then declare the frame:

```c
static TuiView app_view(const TuiModel *model, DynamicBuffer *out)
{
    const App *a = (const App *)model;
    tui_viewport_view(a->viewport, out);
    tui_textinput_view(a->input, out);

    TuiView v = tui_view_default(out);
    v.bracketed_paste = 1;
    v.cursor = tui_textinput_cursor_pos(a->input);
    return v;
}
```

Focus belongs to the parent. Send `TUI_MSG_FOCUS` / `TUI_MSG_BLUR`
to the child that gains or loses it, through its `update` path.

Cursor placement composes for free: `cursor_pos` returns a hidden
cursor when the widget is unfocused, so the focused child wins.

```c
TuiCursor c = a->focus_idx == 0
    ? tui_textinput_cursor_pos(a->input)
    : tui_viewport_cursor_pos(a->viewport);
```

Combine child commands with `tui_cmd_batch2`; it skips NULL results.

---

## 11. Streaming transcript

The transcript component (`stream.h`) shows text arriving in pieces.
Finished text moves into the scrollback; text still streaming stays in
a live region that repaints each frame. The rule: **only text that can
no longer change reaches the scrollback.**

Ownership boundary: nacre owns the terminal; the app owns the meaning.
Nacre never parses markdown. The app supplies, per stream:

- a **classifier**: one question per completed line (continues / blank
  / block-start / reclassify / container open/close). The shipped
  `tui_classifier_default()` (blank-line separated paragraphs) is
  correct for logs, diffs, JSON lines.
- **renderers**: `render_block` draws finished units; `render_live`
  draws content that can still change. Both write rows through the
  opaque `TuiRowSink`. The sink takes text, attributes, padding, row
  ends and images only. Framing bytes (cursor movement, erase) cannot
  get through.
- optionally a `live_attr` for nacre-painted live rows.

### 11.1 Setup

```c
TuiTranscriptConfig cfg = { 0 };
cfg.streams = specs;          /* names + live_attr, parallel arrays */
cfg.classifiers = classifiers;/* NULL entry = blank-line default    */
cfg.n_streams = 2;
cfg.render_block = my_render_block;
cfg.render_live = my_render_live;
cfg.user_data = app;

TuiTranscript *t = tui_transcript_create(&cfg);
tui_runtime_set_transcript(rt, t);   /* commit pass runs at top of flush */
```

Each `tui_runtime_flush` starts by writing everything finished since
the last flush into the scrollback. One write per batch. Inline mode
only.

### 11.2 Feeding it

State changes travel as messages (constructors in `stream.h`):

```c
tui_runtime_post(rt, tui_msg_stream_delta(stream_id, text, len));
tui_runtime_post(rt, tui_msg_stream_text(-1, bytes, len,
                                           TUI_STREAM_LINES));
/* system stream (id < 0): raw pass-through. reading = TUI_STREAM_LINES
 * (bare CR ends a row) or TUI_STREAM_TERMINAL (bare CR replaces the
 * open row, like a terminal's carriage return). */
tui_runtime_post(rt, tui_msg_stream_image(stream_id, md, len));
tui_runtime_post(rt, tui_msg_stream_end(stream_id));
tui_runtime_post(rt, tui_msg_transcript_submit(line, len));
tui_runtime_post(rt, tui_msg_transcript_clear());
```

Embedding the transcript? Send it stream messages and
`TUI_MSG_WINDOW_SIZE` through `tui_transcript_update(t, msg)`. Paint
the live region with `tui_transcript_view(t, out, width, rows_cap)`;
its return is the emitted row count from that same plan. Use
`tui_transcript_live_rows` only when counting without emitting.

### 11.3 The row sink

Inside `render_block` / `render_live` / `render_image`:

```c
void tui_row_text(TuiRowSink *s, const char *utf8, size_t len);
void tui_row_attr(TuiRowSink *s, TuiAttr a);      /* bold/dim/italic/… + fg/bg */
void tui_row_attr_reset(TuiRowSink *s);
void tui_row_pad_to(TuiRowSink *s, int display_col);
void tui_row_end(TuiRowSink *s);                  /* terminator + EL; one row */
void tui_row_image(TuiRowSink *s, const TuiImageSpec *spec); /* commit only */
```

The sink scans escape bytes instead of trusting them. SGR passes
through; framing sequences (cursor movement, EL, OSC, APC/DCS) are
dropped.

Images: pick the transport from the resolved profile
(`TUI_IMAGE_KITTY` / `TUI_IMAGE_ITERM2` / `TUI_IMAGE_SIXEL`). Fill a
`TuiImageSpec` with `tui_image_spec_init`. Emit it with `tui_row_image`.
IMAGE units whose rendering depends on the profile wait until the
probe resolves (the commit gate, §12).

### 11.4 Introspection (tests)

```c
unsigned long tui_transcript_commit_count(const TuiTranscript *t);
size_t tui_transcript_stream_raw_len(const TuiTranscript *t, int stream_id);
size_t tui_transcript_staged_bytes(const TuiTranscript *t);
int tui_transcript_commit_gated(const TuiTranscript *t);
```

---

## 12. Terminal capability probe

Some layout needs an answer from the terminal: the graphics protocol,
the cell size. The terminal answers on its own schedule, so nacre asks
asynchronously. Declare `probe_terminal = 1` on any frame's `TuiView`.
The runtime sends the query once, ahead of that frame. It calls
`on_term_reply` with the answer.

```
view declares probe_terminal = 1
  → query emitted once, replies claimed, deadline armed (250 ms default)
  → replies decode, or the deadline passes
  → profile.resolved = 1 → on_term_reply(profile)   ← exactly once
```

Read the profile any time; the accessor never returns NULL:

```c
const TuiTerminalProfile *p = tui_runtime_terminal_profile(rt);
if (p->resolved && p->kitty_graphics)
    ...;   /* query-derived fields: meaningful only once resolved */
if (p->truecolor)
    ...;   /* env-derived: readable BEFORE resolved */
```

| Field group   | Fields                                                                                                            | Provenance                      |
| ------------- | ----------------------------------------------------------------------------------------------------------------- | ------------------------------- |
| env-derived   | `iterm2_images`, `sixel`, `truecolor`                                                                             | readable from probe start       |
| query-derived | `kitty_graphics`, `kitty_placeholders`, `cell_w_px`, `cell_h_px`, `kbd_protocol`, `kbd_flags`, `clipboard_events` | meaningful only when `resolved` |

Probe control (embedding hosts):

```c
void tui_runtime_probe_check(TuiRuntime *rt);   /* resolve if deadline passed */
void tui_runtime_probe_ensure(TuiRuntime *rt);  /* force a result now         */
void tui_runtime_probe_settle(TuiRuntime *rt);  /* end it with what arrived   */
```

`probe_timeout_ms < 0` arms no deadline. Call
`tui_runtime_probe_settle` where you know no further answer is coming.
Nothing else ends the probe.

Low-level functions (for tests and embedders): `tui_term_probe_query`,
`tui_term_profile_feed`, `tui_term_profile_env`,
`tui_width_model_detect[_env]` (`terminal_profile.h`).

---

## 13. Utilities

### 13.1 `DynamicBuffer` (`dynamic_buffer.h`)

The auto-growing string buffer used for view content:

```c
DynamicBuffer *dynamic_buffer_create(size_t initial_size);
void dynamic_buffer_destroy(DynamicBuffer *buf);
int dynamic_buffer_append(DynamicBuffer *buf, const char *data, size_t len);
int dynamic_buffer_append_str(DynamicBuffer *buf, const char *str);
int dynamic_buffer_append_printf(DynamicBuffer *buf, const char *fmt, ...);
const char *dynamic_buffer_data(const DynamicBuffer *buf);
size_t dynamic_buffer_len(const DynamicBuffer *buf);
void dynamic_buffer_clear(DynamicBuffer *buf);   /* keep capacity */
void dynamic_buffer_reset(DynamicBuffer *buf, size_t initial_size);
```

### 13.2 ANSI sequences (`ansi_sequences.h`)

Symbolic constants and formatters for the sequences nacre itself uses,
handy when you style content by hand:

```c
#define EL_TO_END   "\033[K"     /* erase to end of line  */
#define ED_TO_END   "\033[J"     /* erase to end of screen */
#define SGR_RESET   "\033[0m"
#define SGR_BOLD    "\033[1m"
/* ... plus FG/BG palettes, alt-screen, cursor, mouse, paste, kitty kbd */

void ansi_format_cursor_pos(char *buf, size_t size, int row, int col);
void ansi_format_cursor_up(char *buf, size_t size, int n);
size_t ansi_format_osc52(char *buf, size_t size, const char *text,
                         size_t text_len);
void ansi_set_window_title(char *buf, size_t size, const char *title);

/* OSC 5522 clipboard events and read requests */
#define ANSI_ENABLE_CLIPBOARD_EVENTS  CSI "?5522h"
#define ANSI_DISABLE_CLIPBOARD_EVENTS CSI "?5522l"
#define ANSI_QUERY_CLIPBOARD_EVENTS   CSI "?5522$p"
size_t ansi_format_clipboard_read(char *buf, size_t size, const char *mimes,
                                  const char *password, const char *name,
                                  int primary);
#define ANSI_CLIPBOARD_READ_BUFSIZE(mimes_len, pw_len, name_len) ...
```

Prefer `TuiColor`/`TuiStyle` (§8) over hand-built SGR whenever the text
goes through nacre's renderers.

### 13.3 Input parser (`input_parser.h`)

The runtime owns a parser. Use these entry points only when you embed
the runtime in your own loop, or test parsing directly. The parser
handles CSI and SS3 sequences, SGR mouse, the kitty keyboard protocol,
UTF-8, and control characters with modifiers:

```c
TuiInputParser *tui_input_parser_create(void);
int tui_input_parser_parse(TuiInputParser *p, const unsigned char *input,
                           size_t len, TuiMsg *msgs, int max_msgs);
int tui_input_parser_pending_escape(const TuiInputParser *p);
int tui_input_parser_flush_escape(TuiInputParser *p, TuiMsg *msg);
/* Probe-reply capture (claim/release/next_reply) is the runtime's job. */
void tui_input_parser_enable_clipboard(TuiInputParser *parser,
                                       size_t max_bytes);
/* Route OSC 5522 replies to the reassembler (0 = 16 MiB cap); idempotent. */
```

---

## 14. Embedding and testing

Two shapes beyond `tui_runtime_run`:

### 14.1 Your own event loop

If you own the loop (a server, a host language, a test setup),
replicate the turn:

```
start
each iteration:
    wait: your fds, stdin, tui_runtime_input_timeout_ms, your timers
    tui_runtime_drain          # once per turn
    tui_runtime_process_input  # raw bytes
    tui_runtime_input_expire   # when the ESC ETA hits 0
    tui_runtime_probe_check
    tui_runtime_flush          # if anything dispatched
stop
free
```

Three duties come with the job. Drain once per turn. Settle the probe:
arm `probe_timeout_ms = -1` and call `tui_runtime_probe_settle`
yourself. Paint what you dispatched.

### 14.2 Headless tests

The embedding mode is the test mode: no tty, deterministic steps.

```c
FILE *sink = tmpfile();                 /* a terminal that answers nothing */
TuiRuntimeConfig cfg = { 0 };
cfg.raw_mode = 0;
cfg.output = sink;
cfg.probe_timeout_ms = -1;              /* no clock-driven probe */
TuiRuntime *rt = tui_runtime_create(&k_app, app, &cfg);

tui_runtime_flush(rt);                                  /* frame 0 */
tui_runtime_send(rt, tui_msg_window_size(60, 20));      /* a resize */
tui_runtime_process_input(rt, (const unsigned char *)"hi", 2);
tui_runtime_drain(rt);                                  /* one round */
tui_runtime_probe_settle(rt);                           /* the answer */
tui_runtime_flush(rt);
const char *frame = tui_runtime_render(rt);             /* assert here */
```

Check model state and the `TuiView` first; only check output bytes when
you must. Nacre already tests its own byte output.

---

## 15. Rules and gotchas

The five rules:

1. **Declare the terminal state; write only content bytes.** Modes,
   cursor, probe are `TuiView` members.
2. **Every row erases itself** (`EL_TO_END` before the `\r\n`).
3. **No flush inside `update` or `view`.** The turn paints once.
4. **Change the model only from `update`** (loop callbacks aside:
   they may mutate directly, but post when other modules must observe
   the change). A foreign thread declares a wake source first.
5. **Nothing is freed twice.** The runtime frees Cmds (except through
   `cmd_handler`) and drained messages. You free what you `send`. A
   custom message's `data` is yours.

Symptom → cause:

| Symptom                                | Cause                                                    |
| -------------------------------------- | -------------------------------------------------------- |
| Stray characters after a value shrinks | missing `EL_TO_END` per row                              |
| Frame drifts down the screen           | leading `\r`, or `\n` instead of `\r\n`                  |
| Two frames where you expected one      | a `post` where a `send` would do                         |
| `update` never runs                    | posted from a foreign thread, no wake source             |
| Loop at 100% CPU                       | `TUI_IO_WRITE` still declared on a drained source        |
| Blank screen, no error                 | `raw_mode` with no tty; check `isatty(0)`                |
| Probe never resolves in a test         | `probe_timeout_ms < 0`, nobody settled it                |
| Output above the frame                 | printed to stdout in inline mode without `finish_inline` |
| Cmd leak / double-free                 | `cmd_handler` owns the cmd; the runtime does not free it |
| Input runs off the bottom              | `TUI_MSG_WINDOW_SIZE` never routed to the textinput      |

---

## 16. Header map

| Header                    | Contents                                                    |
| ------------------------- | ----------------------------------------------------------- |
| `tui.h`                   | umbrella header; includes everything below                  |
| `component.h`             | `TuiComponent`, `TuiModel`, `TuiView`, `TuiCursor`, results |
| `msg.h`                   | `TuiMsg`, key/mouse/paste payloads, constructors            |
| `cmd.h`                   | `TuiCmd`, constructors, callback type                       |
| `runtime.h`               | `TuiRuntime`, config, loop callbacks, dispatch verbs        |
| `stream.h`                | streaming transcript, row sink, classifier                  |
| `terminal_profile.h`      | capability probe, width-model detection                     |
| `style.h`                 | colors, styles, borders, layout primitives                  |
| `text.h`                  | column-limit fitting (`tui_text_fit`/`emit`)                |
| `unicode.h`               | UTF-8, grapheme clusters, display widths                    |
| `dynamic_buffer.h`        | growable byte buffer                                        |
| `ansi_sequences.h`        | escape-sequence constants and formatters                    |
| `input_parser.h`          | raw bytes → messages (runtime-owned)                        |
| `components/textinput.h`  | text editor widget                                          |
| `components/statusline.h` | chrome row widget                                           |
| `components/list_popup.h` | completion popup widget                                     |
| `components/viewport.h`   | scrolling pane widget                                       |
