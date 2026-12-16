# Using nacre — the Elm Architecture in C, and where it bends

This is the on-ramp for someone who has never written a nacre app.
[ARCHITECTURE.md](../ARCHITECTURE.md) and
[CONTRIBUTING.md](../CONTRIBUTING.md) cover the internals; this document
covers how to build one and where the design bends. For the per-function
reference (every entry point, with small examples), see
[API.md](API.md).

Everything here is checked against nacre **0.16.0**. The mini app in §2 is
[`pulse.c`](pulse.c): it compiles with `-Wall -Wextra -Werror` against an
installed 0.16.0 and runs both ways (interactive in a terminal, and
`--demo` headless). The output quoted in §2.3 is a real run's.

---

## Contents

1. [The mental model](#1-the-mental-model)
2. [The mini app: `pulse`](#2-the-mini-app-pulse)
3. [Mechanics, visually](#3-mechanics-visually)
4. [Where nacre breaks with Elm](#4-where-nacre-breaks-with-elm)
5. [What nacre does better than its ancestors](#5-what-nacre-does-better-than-its-ancestors)
6. [Rules, gotchas, checklist](#6-rules-gotchas-checklist)
7. [Appendix: replacing the loop](#7-appendix-replacing-the-loop)

---

## 1. The mental model

### 1.1 The four slots

nacre is a runtime for one `TuiComponent` — a vtable of four functions:

```c
typedef struct TuiComponent
{
    TuiInitResult   (*init)  (void *config);
    TuiUpdateResult (*update)(TuiModel *model, TuiMsg msg);
    TuiView         (*view)  (const TuiModel *model, DynamicBuffer *out);
    void            (*free)  (TuiModel *model);
} TuiComponent;
```

| Elm                                           | nacre                          | notes                                                  |
| --------------------------------------------- | ------------------------------ | ------------------------------------------------------ |
| `init : Flags -> ( Model, Cmd Msg )`          | `TuiInitResult { model, cmd }` | same shape                                             |
| `update : Msg -> Model -> ( Model, Cmd Msg )` | `update(model, msg) → { cmd }` | the model is mutated in place — §4.1                   |
| `view : Model -> Html Msg`                    | `view(model, out) → TuiView`   | bytes + terminal-mode declarations                     |
| `subscriptions : Model -> Sub Msg`            | `fill_io_sources`              | a **pull** callback, re-asked before every wait — §3.5 |
| the runtime's effect managers                 | `execute_cmd`                  | runs **now**, inline — §4.2                            |
| the runtime's scheduler                       | the event loop + mailbox       | one round per turn — §3.4                              |

The Elm cycle survives intact:

```
                       ┌────────────────────────────────────┐
  config / app ───────►│ init          → (Model, Cmd)       │
                       └──────────────┬─────────────────────┘
                                      │
                        ┌─────────────▼──────────────┐
      Msg ─────────────►│ update  Model → Model, Cmd │
       ▲                └─────────────┬──────────────┘
       │                              │ Cmd
       │                              ▼
       │                    execute_cmd  ──► the effect happens
       │                              │
       │                              └──► a custom Cmd's TuiMsg
       │                                    goes back through update
       │
       │                       ┌──────────────────────┐
       └───────────────────────┤ the event loop       │
        one dispatch per turn  │ wait → dispatch →    │
                               │ flush (one paint)    │
                               └──────────────────────┘
```

Two invariants hold the design together, and most of what follows can be
derived from them:

- **A message is the only road to `update`.** The model changes nowhere
  else (`view` aside — §4.4 — and the loop callbacks aside — §4.5).
- **Every event a turn dispatches is painted before the loop waits
  again.** A turn that dispatched anything ends with one frame, and a
  frame reaches the terminal as one write (§3.2).

### 1.2 One object, three roles

A nacre app is usually a single allocation that is simultaneously the
model, the loop's context and the app:

```
             ┌───────────────────────────────────────────────┐
             │  App  {  TuiModel base;   ← MUST be first     │
             │          TuiRuntime *rt;  ← borrowed          │
             │          ... your state ...  }                │
             └───┬───────────────┬────────────────┬──────────┘
                 │               │                │
 component_config│    model      │   event_data   │
                 ▼               ▼                ▼
        tui_runtime_create   update/view      on_tick, on_io_ready,
        → init(config)       cast back        on_term_reply, …
```

`TuiModel` is an empty struct with one `int type`; putting it first makes
the cast back to `App *` legal, which is what every `update`/`view` does.
`event_data` is how the loop callbacks reach the same object.

### 1.3 The five verbs

| Verb                            | Where it runs           | What it does                                                                                                               |
| ------------------------------- | ----------------------- | -------------------------------------------------------------------------------------------------------------------------- |
| **return a `TuiCmd`**           | from `update` / `init`  | `execute_cmd` runs it **immediately**, in the same `send` — §4.2. A callback you supply makes it a _custom_ command (§1.4) |
| `tui_runtime_send(rt, msg)`     | loop thread             | `update(model, msg)` + its Cmd, **now**, synchronously                                                                     |
| `tui_runtime_post(rt, msg)`     | loop thread **only**    | appends to the mailbox; delivered by the **next turn**                                                                     |
| `tui_runtime_schedule(rt, cmd)` | loop thread             | appends a raw Cmd; the next round runs it **before** messages                                                              |
| `tui_runtime_flush(rt)`         | loop thread             | `view` → plan → emit → **one write**                                                                                       |
| `tui_runtime_drain(rt)`         | loop thread (embedding) | **one round** of the mailbox, once                                                                                         |

Which verb is legal where:

| Caller                                  | `send` | `post` | note                                                                                                   |
| --------------------------------------- | ------ | ------ | ------------------------------------------------------------------------------------------------------ |
| foreign thread                          | ✗      | ✗      | posting does not wake the loop; declare a wake source in `fill_io_sources` and post from `on_io_ready` |
| `update`                                | ✓      | ✓      | choice is _ordering_: `send` re-enters, `post` defers a turn                                           |
| `view`                                  | ✗      | ✓      | `view` runs inside an open paint, after the frame's meaning is decided                                 |
| `on_io_ready` / `on_tick` / `on_resize` | ✓      | ✓      | the turn's single flush paints either way                                                              |
| `on_term_reply`                         | —      | ✓      | must not commit from inside the callback; post                                                         |
| `tui_runtime_exec`                      | ✗      | ✗      | deprecated, and explicitly _not_ from inside `update`                                                  |

`send` from inside `update` is **legal**. It does re-enter `update`, so
reach for it only where you need an ordering that `post` cannot give you
(§3.4).

---

### 1.4 Custom messages and custom commands

Everything above is nacre's vocabulary. The two extension points are how
your own code gets into the cycle, and they are easy to mix up because
both are "custom".

**A custom message** is a `TuiMsg` whose type number you chose:

```c
enum { APP_COOKED = TUI_MSG_CUSTOM_BASE + 1 };   /* 1001, clear of 0..999 */

TuiRuntime *rt = /* ... */;
tui_runtime_post(rt, tui_msg_custom(APP_COOKED, payload));  /* payload: void * */
```

`tui_msg_custom` only stores the number and the pointer, so the payload
is entirely yours. It reaches your code through the ordinary path — the
`switch` in `update` — which makes it the way to turn "something
happened" into a model change that every other module can see:

```c
static TuiUpdateResult app_update(TuiModel *model, TuiMsg msg)
{
    App *a = (App *)model;
    switch ((int)msg.type)   /* the cast keeps -Wswitch quiet; see below */
    {
    case APP_COOKED:
        a->cooked++;
        free(msg.data.custom);   /* a custom payload is the app's to free */
        return tui_update_result_none();
    ...
    }
}
```

Three things to know:

- **Numbering.** Use `TUI_MSG_CUSTOM_BASE` (1000) or above; below that you
  collide with nacre's own types.
- **The cast.** `TuiMsg.type` is an enum that does not contain your
  members, and `-Werror=switch` rejects them, so the cast is load
  bearing.
- **Ownership.** `tui_msg_free()` frees the payloads nacre knows about
  (paste, stream, submit) and leaves `data.custom` alone. Whatever
  consumes the message frees it, or passes it on to the next consumer.
  nevermore's convention is that the funnel that records the event owns
  the bytes.

**A custom command** is a callback the runtime runs for you:

```c
typedef TuiMsg (*TuiCmdCallback)(void *data);

TuiCmd *tui_cmd_custom(TuiCmdCallback cb, void *data,
                       void (*free_data)(void *));
```

Return it from `update` (or from `init`) and the runtime does this, in
`execute_cmd`, after `update` has returned:

```
  update() returns a custom Cmd
        │
        ▼
  execute_cmd
        ├─ cb(data)                     ← your code runs here
        │     └─ returns TuiMsg
        ├─ tui_runtime_send(msg)        ← that message goes into update
        │     (skipped when the callback returns TUI_MSG_NONE)
        └─ tui_cmd_free(cmd)
              └─ free_data(data)        ← the command's own payload dies here
```

So a custom command is two things at once: an effect you asked for, and —
if its callback returns a message — **a second `update` call nested
inside the first** (§4.2). The mini app's `c` key shows both halves:

```c
static TuiMsg cook_callback(void *data)
{
    const char *word = data ? (const char *)data : "?";
    char *out = malloc(48);
    if (!out)
        return tui_msg_none();          /* no message: update never runs */
    snprintf(out, 48, "%s/%d", word, (int)strlen(word));
    return tui_msg_custom(APP_COOKED, out);
}

    case 'c':
        return tui_update_result(
            tui_cmd_custom(cook_callback, strdup("cook"), free));
```

Pressing `c` paints one frame, and `cooked=1` is already in it: the
callback ran, its message re-entered `update`, and the model changed
before the flush. The `data` string (`strdup("cook")`) lives until
`tui_cmd_free` calls `free_data`; the message's payload (`out`) lives
until `APP_COOKED`'s handler frees it. Two payloads, two owners.

A detail worth knowing: `tui_cmd_custom` always stamps the command's type
as exactly `TUI_CMD_CUSTOM_BASE`. Two custom commands therefore differ by
their callback; the type stays the same. (`execute_cmd` guards with `>=`,
so a hand-built command carrying a higher type and a `payload.custom`
still runs and still gets `free_data` called.)

**Which to reach for:**

| You have                                                     | Use                                                                         |
| ------------------------------------------------------------ | --------------------------------------------------------------------------- |
| something that happened, which the model must reflect        | a custom **message** through `post` or `send`                               |
| work `update` wants performed (open a file, start a request) | a custom **command**                                                        |
| work that should happen one round later                      | `tui_runtime_schedule(rt, tui_cmd_custom(...))`                             |
| an effect whose result should be a _future_ event            | a custom command whose callback `post`s its message instead of returning it |

That last row is the workaround for §4.2: a callback that returns its
message re-enters `update` immediately, while one that posts it waits for
the next round like any other mailbox delivery.

---

## 2. The mini app: `pulse`

The app fits in four rows and touches most of the API a real one uses.
In order, it demonstrates:

| Gesture         | Demonstrates                                                                                                            |
| --------------- | ----------------------------------------------------------------------------------------------------------------------- |
| startup         | `init` returning a `Cmd`; the Cmd runs _inside_ `create` (§4.3)                                                         |
| `p`             | `post`: async, one round per turn, two paints — and a post made _inside_ `update`                                       |
| `s`             | `send`: nested `update`, still one paint                                                                                |
| `c`             | a **custom command** whose callback's message re-enters `update`, and a **custom message** carrying heap payload (§1.4) |
| `space`         | the tick pair (`on_tick` + `get_tick_timeout_ms`), which feeds a self-pipe                                              |
| the pipe        | `fill_io_sources` (subscriptions) → `on_io_ready` → `post`                                                              |
| the first frame | `probe_terminal`, the capability probe, `on_term_reply`'s post-only rule                                                |
| `q`             | returning `tui_cmd_quit()`: the runtime performs it                                                                     |
| `--demo`        | the embedding mode: the app owns `drain`, `flush` and the probe                                                         |

### 2.1 Build and run

```sh
cc -std=c11 -Wall -Wextra -Werror -o pulse pulse.c \
   $(pkg-config --cflags --libs nacre)

./pulse            # interactive (needs a tty)
./pulse --demo     # headless walk-through, prints every frame + its bytes
```

That command works against either nacre build: a default `./configure`
produces an ASan+UBSan development build, and its installed `nacre.pc` carries
the sanitizer flags in `Libs` so the link resolves; a `--enable-release`
build installs a `.pc` with no sanitizer flags. Install nacre with
`--enable-release` if the app you are building is going to ship — a sanitized
library is a development build, and its reports are about nacre as much as
about your code.

### 2.2 The source

```c
/* pulse.c — the mini app from the nacre usage guide.
 *
 * Build:
 *   cc -std=c11 -Wall -Wextra -Werror -o pulse pulse.c \
 *      $(pkg-config --cflags --libs nacre)
 *
 * Run:            ./pulse             (needs a terminal)
 * Drive headless: ./pulse --demo      (no tty, no terminal mode)
 */
#define _POSIX_C_SOURCE 200809L

#include <nacre/tui.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

/* ---------------------------------------------------------------- */
/* 1. Messages the app defines                                       */
/* ---------------------------------------------------------------- */
enum
{
    APP_BOOTED = TUI_MSG_CUSTOM_BASE + 1, /* the init Cmd's result   */
    APP_POSTED,                           /* a posted message        */
    APP_SENT,                             /* a sent (nested) message */
    APP_IO,                               /* the pipe went readable  */
    APP_PROBE,                            /* the capability verdict  */
    APP_COOKED,                           /* a custom Cmd's result   */
};

/* ---------------------------------------------------------------- */
/* 2. The model — which is also the app and the loop's user_data     */
/*                                                                   */
/* TuiModel is the ONLY thing update() sees; base must come first.   */
/* TuiRuntimeConfig.event_data is the same pointer, so the callbacks */
/* reach the same object. One allocation, one owner.                 */
/* ---------------------------------------------------------------- */
typedef struct
{
    TuiModel base; /* must be first: update() casts back */

    TuiRuntime *rt; /* borrowed; set by main after create */

    /* The declared I/O source: a self-pipe. Nothing in this app is
     * threaded; the pipe stands in for "something outside happened". */
    int pipe_rd, pipe_wr;

    /* What the view shows. */
    int w, h;
    int ticks;              /* mutated by on_tick, painted by that turn's flush */
    int posts;              /* APP_POSTED deliveries                            */
    int sends;              /* APP_SENT dispatches (nested in update)           */
    int ios;                /* APP_IO deliveries                                */
    int probe_done;         /* the verdict's posted message                     */
    int booted;             /* the init Cmd's message                           */
    int cooked;             /* results from the custom Cmd below                */
    char verdict[48];       /* the payload the custom Cmd handed back        */
    int pulse_on;           /* does the tick feed the pipe?                     */
    long long next_tick_ms; /* ABSOLUTE time of the next tick           */
} App;

/* The tick ETA is relative, so the app needs its own clock to turn its
 * absolute deadline into "time left". */
static long long now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* ---------------------------------------------------------------- */
/* 2b. A custom command: the one place app code runs outside update   */
/*                                                                   */
/* tui_cmd_custom(callback, data, free_data) builds a TuiCmd the       */
/* runtime runs in execute_cmd, AFTER update returns. The callback     */
/* returns a TuiMsg, and the runtime feeds that message straight back  */
/* into update — so this is where update can be re-entered (§4.2 of    */
/* the guide). `data` is the command's own payload and `free_data`     */
/* releases it when the runtime frees the command.                     */
/* ---------------------------------------------------------------- */
static TuiMsg cook_callback(void *data)
{
    const char *word = data ? (const char *)data : "?";
    char *out = malloc(48);
    if (!out)
        return tui_msg_none(); /* no message: update never runs */
    /* The message owns `out` from here: tui_msg_free() does NOT touch a
     * custom payload, so whoever handles APP_COOKED frees it. */
    snprintf(out, 48, "%s/%d", word, (int)strlen(word));
    return tui_msg_custom(APP_COOKED, out);
}

/* ---------------------------------------------------------------- */
/* 3. init: (Model, Cmd)                                             */
/* ---------------------------------------------------------------- */
static TuiMsg booted_cmd(void *data)
{
    (void)data;
    return tui_msg_custom(APP_BOOTED, NULL);
}

static TuiInitResult app_init(void *config)
{
    App *a = (App *)config;
    if (!a)
        return tui_init_result_none(NULL);
    /* The init Cmd runs INSIDE tui_runtime_create, before any frame
     * (see the guide, "where nacre breaks with Elm"). */
    return tui_init_result((TuiModel *)a, tui_cmd_custom(booted_cmd, a, NULL));
}

static void app_free(TuiModel *model)
{
    App *a = (App *)model;
    if (a->pipe_rd >= 0)
        close(a->pipe_rd);
    if (a->pipe_wr >= 0)
        close(a->pipe_wr);
    free(a);
}

/* ---------------------------------------------------------------- */
/* 4. update: Msg -> (Model, Cmd)                                    */
/* ---------------------------------------------------------------- */
static TuiUpdateResult on_key(App *a, const TuiKeyMsg *k)
{
    if (k->key != TUI_KEY_NONE)
        return tui_update_result_none(); /* special keys: unused here */

    switch (k->rune) {
    case 'q':
        /* An EFFECT: the runtime performs it, and no "quit" flag ever
         * enters the model. */
        return tui_update_result(tui_cmd_quit());

    case 'p':
        /* ASYNC: delivered by the NEXT turn, so update() is never
         * re-entered. Two rounds, two paints. */
        tui_runtime_post(a->rt, tui_msg_custom(APP_POSTED, NULL));
        return tui_update_result_none();

    case 's':
        /* SYNCHRONOUS: the next update() runs while this one is still
         * on the stack. Legal from the loop thread; one paint. */
        tui_runtime_send(a->rt, tui_msg_custom(APP_SENT, NULL));
        return tui_update_result_none();

    case 'c':
        /* A CUSTOM COMMAND: update hands the runtime a callback. It runs
         * after update returns, and the message it returns re-enters
         * update (the nested send in execute_cmd). */
        return tui_update_result(
            tui_cmd_custom(cook_callback, strdup("cook"), free));

    case ' ':
        a->pulse_on = !a->pulse_on;
        a->next_tick_ms = now_ms() + 250; /* arm from the keystroke */
        return tui_update_result_none();

    default:
        return tui_update_result_none();
    }
}

static TuiUpdateResult app_update(TuiModel *model, TuiMsg msg)
{
    App *a = (App *)model;

    switch ((int)msg.type) /* the custom types are not enum members */
    {
    case TUI_MSG_WINDOW_SIZE:
        a->w = msg.data.size.width;
        a->h = msg.data.size.height;
        return tui_update_result_none();

    case TUI_MSG_KEY_PRESS:
        return on_key(a, &msg.data.key);

    case APP_BOOTED:
        a->booted++;
        return tui_update_result_none();

    case APP_POSTED:
        a->posts++;
        /* A message produced while handling a message is a FUTURE
         * event: this post is the next round's. */
        if (a->posts == 1)
            tui_runtime_post(a->rt, tui_msg_custom(APP_POSTED, NULL));
        return tui_update_result_none();

    case APP_SENT:
        a->sends++;
        return tui_update_result_none();

    case APP_IO:
        a->ios++;
        return tui_update_result_none();

    case APP_PROBE:
        a->probe_done++;
        return tui_update_result_none();

    case APP_COOKED:
        /* A CUSTOM MESSAGE: only the app can produce it, and only this
         * switch consumes it. The payload is the app's, so free it. */
        a->cooked++;
        if (msg.data.custom) {
            snprintf(a->verdict, sizeof a->verdict, "%s",
                     (const char *)msg.data.custom);
            free(msg.data.custom);
            msg.data.custom = NULL;
        }
        return tui_update_result_none();

    case TUI_MSG_EOF:
    case TUI_MSG_INTERRUPT:
        return tui_update_result(tui_cmd_quit());

    default:
        return tui_update_result_none();
    }
}

/* ---------------------------------------------------------------- */
/* 5. view: Model -> TuiView                                         */
/*                                                                   */
/* Writes CONTENT only: rows separated by "\r\n", no cursor moves,   */
/* no erase, no SGR. Placement and terminal modes are DECLARED on    */
/* the returned TuiView and reconciled by the runtime.               */
/* ---------------------------------------------------------------- */
static TuiView app_view(const TuiModel *model, DynamicBuffer *out)
{
    const App *a = (const App *)model;

    /* Each row ERASES ITSELF: the plan rewrites the frame in place and
     * wipes only the rows BELOW the new content, so a row that shrank
     * would leave its old tail behind. Every nacre component does this
     * (see statusline.c, textinput.c, list_popup.c). */
    dynamic_buffer_append_printf(out, " pulse   %dx%d", a->w, a->h);
    if (a->cooked)
        dynamic_buffer_append_printf(out, "  %s", a->verdict);
    dynamic_buffer_append_str(out, EL_TO_END);
    dynamic_buffer_append_str(out, "\r\n");
    dynamic_buffer_append_printf(out,
                                 " ticks=%d posts=%d sends=%d io=%d "
                                 "probe=%d booted=%d cooked=%d",
                                 a->ticks, a->posts, a->sends, a->ios,
                                 a->probe_done, a->booted, a->cooked);
    dynamic_buffer_append_str(out, EL_TO_END);
    dynamic_buffer_append_str(out, "\r\n");
    dynamic_buffer_append_printf(out, " [q]uit [p]ost [s]end [c]ook [space]%s",
                                 a->pulse_on ? " on" : " off");
    dynamic_buffer_append_str(out, EL_TO_END);
    dynamic_buffer_append_str(out, "\r\n > ");

    TuiView v = tui_view_default(out);
    v.render_mode = TUI_RENDER_INLINE; /* primary buffer, like a chat */
    v.probe_terminal = 1;              /* ask once, on the first frame */
    v.cursor = tui_cursor_at(4, 4);    /* 1-indexed: after the " > " */
    return v;
}

/* ---------------------------------------------------------------- */
/* 6. The event loop's four callbacks                                */
/* ---------------------------------------------------------------- */

/* SUBSCRIPTIONS, re-declared before every wait: "model, what do you
 * want now". Returning a shorter set is how you unsubscribe. */
static size_t app_fill(TuiIoSource *out, size_t cap, void *ud)
{
    App *a = ud;
    if (!out || cap == 0 || a->pipe_rd < 0)
        return 0;
    out[0].handle = a->pipe_rd;
    out[0].flags = TUI_IO_READ;
    out[0].kind = TUI_SRC_FD;
    return 1;
}

static void app_io_ready(intptr_t handle, unsigned ready, void *ud)
{
    App *a = ud;
    (void)ready;
    if (handle == a->pipe_rd) {
        char drain[32];
        (void)!read(a->pipe_rd, drain, sizeof drain);
    }
    /* A callback's state change travels as a message: post it, and the
     * loop's one flush paints the turn. send() is legal here too; a
     * producer callback is better off posting. */
    tui_runtime_post(a->rt, tui_msg_custom(APP_IO, NULL));
}

static void app_tick(void *ud)
{
    App *a = ud;
    a->ticks++; /* mutated directly: the loop paints what it dispatched */
    /* Re-arm the ABSOLUTE deadline. Setting next = now + 250 here and
     * returning a constant 250 from app_tick_ms would look the same in
     * a quiet loop, and would starve under a busy one: the loop
     * recomputes from `now` each turn, so anything that wakes it more
     * often than the period pushes the deadline out forever. */
    a->next_tick_ms = now_ms() + 250;
    if (a->pulse_on && a->pipe_wr >= 0) {
        char b = '.';
        (void)!write(a->pipe_wr, &b, 1); /* the "outside world" speaks */
    }
}

/* An ETA to the next tick: -1 = none, 0 = due now. This returns the time
 * LEFT on the deadline, never a fresh period (§3.6). */
static int app_tick_ms(void *ud)
{
    App *a = ud;
    if (!a->pulse_on)
        return -1;
    long long left = a->next_tick_ms - now_ms();
    return left > 0 ? (int)left : 0;
}

/* The verdict. Post from here: this fires inside flush's reconcile,
 * once the frame's meaning is already decided. */
static void app_term_reply(const TuiTerminalProfile *profile, void *ud)
{
    App *a = ud;
    (void)profile; /* read it via tui_runtime_terminal_profile() */
    tui_runtime_post(a->rt, tui_msg_custom(APP_PROBE, NULL));
}

/* ---------------------------------------------------------------- */
/* 7. The component vtable                                           */
/* ---------------------------------------------------------------- */
static TuiComponent k_app = {
    .init = app_init,
    .update = app_update,
    .view = app_view,
    .free = app_free,
};

/* ---------------------------------------------------------------- */
/* 8. Wiring: the same component, two loops                          */
/* ---------------------------------------------------------------- */
static App *app_new(void)
{
    App *a = calloc(1, sizeof *a);
    if (!a)
        return NULL;
    int fds[2];
    a->pipe_rd = a->pipe_wr = -1;
    if (pipe(fds) == 0) {
        a->pipe_rd = fds[0];
        a->pipe_wr = fds[1];
    }
    a->w = 80;
    a->h = 24;
    return a;
}

static TuiRuntime *app_runtime(App *a, FILE *out, int probe_timeout_ms)
{
    TuiRuntimeConfig cfg = { 0 };
    cfg.raw_mode = 1;
    cfg.output = out;
    cfg.probe_timeout_ms = probe_timeout_ms;
    cfg.fill_io_sources = app_fill;
    cfg.on_io_ready = app_io_ready;
    cfg.on_tick = app_tick;
    cfg.get_tick_timeout_ms = app_tick_ms;
    cfg.on_term_reply = app_term_reply;
    cfg.event_data = a; /* the callbacks' user_data */

    TuiRuntime *rt = tui_runtime_create(&k_app, a, &cfg);
    if (rt)
        a->rt = rt;
    return rt;
}

static int run_interactive(void)
{
    if (!isatty(0)) {
        fprintf(stderr, "pulse: needs a terminal (run --demo for a "
                        "headless walk-through)\n");
        return 1;
    }
    App *a = app_new();
    if (!a)
        return 1;
    TuiRuntime *rt = app_runtime(a, stdout, 0); /* 0 = default deadline */
    if (!rt) {
        app_free((TuiModel *)a);
        return 1;
    }
    int rc = tui_runtime_run(rt);
    tui_runtime_finish_inline(rt); /* leave the frame in scrollback */
    tui_runtime_free(rt);          /* frees the app via component->free */
    return rc == 0 ? 0 : 1;
}

/* Print the bytes a paint actually delivered, escapes spelled out:
 * this is the ONE write a flush makes. */
static void show_bytes(FILE *sink, long *from)
{
    fflush(sink);
    long end = ftell(sink);
    if (end <= *from)
        return;
    rewind(sink);
    fseek(sink, *from, SEEK_SET);
    printf("    bytes: ");
    for (long i = *from; i < end; i++) {
        int c = fgetc(sink);
        if (c == 0x1b)
            printf("\\e");
        else if (c == '\r')
            printf("\\r");
        else if (c == '\n')
            printf("\\n");
        else if (c >= 0x20 && c < 0x7f)
            putchar(c);
        else
            printf("\\x%02x", c);
    }
    printf("\n");
    *from = end;
    fseek(sink, end, SEEK_SET);
}

/* The frame as the terminal shows it: the row's own EL is a control
 * byte, so drop it here (show_bytes prints it spelled out). */
static void print_frame(const char *frame)
{
    for (const char *p = frame; *p; p++) {
        if (p[0] == 0x1b && p[1] == '[' && p[2] == 'K') {
            p += 2;
            continue;
        }
        putchar(*p);
    }
}

static void show(TuiRuntime *rt, FILE *sink, long *from, const char *what)
{
    tui_runtime_flush(rt);
    printf("--- %s\n", what);
    print_frame(tui_runtime_render(rt));
    printf("\n");
    show_bytes(sink, from);
}

/* The embedding mode: the app IS the loop. It owns drain, flush and
 * the probe, and every step stays explicit, which is what makes this
 * mode the one tests use. */
static int run_demo(void)
{
    FILE *sink = tmpfile(); /* a terminal that answers nothing */
    if (!sink)
        return 1;
    App *a = app_new();
    if (!a) {
        fclose(sink);
        return 1;
    }
    /* -1: arm no probe deadline. The test feeds the answer (here:
     * none) and settles the probe itself — never the clock. */
    TuiRuntime *rt = app_runtime(a, sink, -1);
    if (!rt) {
        app_free((TuiModel *)a);
        fclose(sink);
        return 1;
    }

    long seen = ftell(sink);
    tui_runtime_send(rt, tui_msg_window_size(60, 12));
    show(rt, sink, &seen, "first frame (send: window size, then flush)");

    /* The init Cmd already ran, inside tui_runtime_create. */
    tui_runtime_process_input(rt, (const unsigned char *)"p", 1);
    show(rt, sink, &seen,
         "key 'p' parsed: one message posted, one paint (posts still 0)");

    /* One round delivers what the queue held; the round's own post is
     * the next round's. This is the two-render-cycles property. */
    tui_runtime_drain(rt);
    show(rt, sink, &seen, "round 1: posts=1; the handler posted again");
    tui_runtime_drain(rt);
    show(rt, sink, &seen, "round 2: posts=2");

    /* The synchronous path: update() runs inside update(). */
    tui_runtime_process_input(rt, (const unsigned char *)"s", 1);
    show(rt, sink, &seen,
         "key 's': send() nested inside update, still one paint");

    /* A custom command. Its callback runs inside the send, and the
     * message it returns lands in update before the key is done — so
     * cooked is already 1 in THIS frame. */
    tui_runtime_process_input(rt, (const unsigned char *)"c", 1);
    show(rt, sink, &seen, "key 'c': the custom Cmd ran, and its message "
                          "re-entered update (cooked=1)");

    /* The probe: settle it, and the callback's post is the next turn's. */
    tui_runtime_probe_settle(rt);
    tui_runtime_drain(rt);
    show(rt, sink, &seen,
         "probe settled; its posted message delivered by the round");

    /* quit is an effect: update returns it, the runtime performs it. */
    tui_runtime_process_input(rt, (const unsigned char *)"q", 1);
    printf("--- key 'q': tui_cmd_quit() ran in execute_cmd; "
           "should_quit=%d\n",
           tui_runtime_should_quit(rt));

    tui_runtime_free(rt);
    fclose(sink);
    return 0;
}

int main(int argc, char **argv)
{
    if (argc > 1 && strcmp(argv[1], "--demo") == 0)
        return run_demo();
    return run_interactive();
}
```

### 2.3 The headless walk-through, verbatim

```
--- first frame (send: window size, then flush)
 pulse   60x12
 ticks=0 posts=0 sends=0 io=0 probe=0 booted=1 cooked=0
 [q]uit [p]ost [s]end [c]ook [space] off
 > 
    bytes: \e_Gi=31,s=1,v=1,a=q,t=d,f=24;AAAA\e\\e[?u\e[c\e[16t\e[>0q\r pulse   60x12\e[K\r\n ticks=0 posts=0 sends=0 io=0 probe=0 booted=1 cooked=0\e[K\r\n [q]uit [p]ost [s]end [c]ook [space] off\e[K\r\n > \r\e[3C\e[?25h
--- key 'p' parsed: one message posted, one paint (posts still 0)
 pulse   60x12
 ticks=0 posts=0 sends=0 io=0 probe=0 booted=1 cooked=0
 [q]uit [p]ost [s]end [c]ook [space] off
 > 
    bytes: \e[3A\r pulse   60x12\e[K\r\n ticks=0 posts=0 sends=0 io=0 probe=0 booted=1 cooked=0\e[K\r\n [q]uit [p]ost [s]end [c]ook [space] off\e[K\r\n > \r\e[3C
--- round 1: posts=1; the handler posted again
 pulse   60x12
 ticks=0 posts=1 sends=0 io=0 probe=0 booted=1 cooked=0
 [q]uit [p]ost [s]end [c]ook [space] off
 > 
    bytes: \e[3A\r pulse   60x12\e[K\r\n ticks=0 posts=1 sends=0 io=0 probe=0 booted=1 cooked=0\e[K\r\n [q]uit [p]ost [s]end [c]ook [space] off\e[K\r\n > \r\e[3C
--- round 2: posts=2
 pulse   60x12
 ticks=0 posts=2 sends=0 io=0 probe=0 booted=1 cooked=0
 [q]uit [p]ost [s]end [c]ook [space] off
 > 
    bytes: \e[3A\r pulse   60x12\e[K\r\n ticks=0 posts=2 sends=0 io=0 probe=0 booted=1 cooked=0\e[K\r\n [q]uit [p]ost [s]end [c]ook [space] off\e[K\r\n > \r\e[3C
--- key 's': send() nested inside update, still one paint
 pulse   60x12
 ticks=0 posts=2 sends=1 io=0 probe=0 booted=1 cooked=0
 [q]uit [p]ost [s]end [c]ook [space] off
 > 
    bytes: \e[3A\r pulse   60x12\e[K\r\n ticks=0 posts=2 sends=1 io=0 probe=0 booted=1 cooked=0\e[K\r\n [q]uit [p]ost [s]end [c]ook [space] off\e[K\r\n > \r\e[3C
--- key 'c': the custom Cmd ran, and its message re-entered update (cooked=1)
 pulse   60x12  cook/4
 ticks=0 posts=2 sends=1 io=0 probe=0 booted=1 cooked=1
 [q]uit [p]ost [s]end [c]ook [space] off
 > 
    bytes: \e[3A\r pulse   60x12  cook/4\e[K\r\n ticks=0 posts=2 sends=1 io=0 probe=0 booted=1 cooked=1\e[K\r\n [q]uit [p]ost [s]end [c]ook [space] off\e[K\r\n > \r\e[3C
--- probe settled; its posted message delivered by the round
 pulse   60x12  cook/4
 ticks=0 posts=2 sends=1 io=0 probe=1 booted=1 cooked=1
 [q]uit [p]ost [s]end [c]ook [space] off
 > 
    bytes: \e[3A\r pulse   60x12  cook/4\e[K\r\n ticks=0 posts=2 sends=1 io=0 probe=1 booted=1 cooked=1\e[K\r\n [q]uit [p]ost [s]end [c]ook [space] off\e[K\r\n > \r\e[3C
--- key 'q': tui_cmd_quit() ran in execute_cmd; should_quit=1
```

Read the first frame's `booted=1`: the `init` Cmd already ran, before a
single frame existed. Read `posts=0` on the `p` frame and `posts=1` on
round 1: the post is a _future_ event. Read `sends=1` on the `s` frame:
the send happened inside the same dispatch. Read `cooked=1` on the `c`
frame, with no drain in between: the custom command's callback and the
`update` it re-entered both ran inside that one `tui_runtime_process_input`.

---

## 3. Mechanics, visually

### 3.1 A turn

`tui_runtime_run` is one loop. Each iteration is a **turn**, and a turn
dispatches at most one batch, then paints it once:

```
 ┌──────────────── one turn ─────────────────────────────────┐
 │                                                           │
 │ wait_ms = min(tick ETA, esc deadline, probe deadline,     │
 │               0 if the mailbox is non-empty)              │
 │                                                           │
 │ poll(stdin, declared sources…)                            │
 │     │                                                     │
 │     ▼                                                     │
 │ dispatch, in this order:                                  │
 │   1  mailbox round     drain() → update() per queued msg  │
 │   2  stdin bytes       parser  → update() per message     │
 │   3  parked lone ESC   expiry  → update()                 │
 │   4  declared sources  on_io_ready(handle, bits)          │
 │   5  tick              on_tick()                          │
 │   6  probe verdict     on_term_reply(profile)             │
 │     │                                                     │
 │     ▼  anything dispatched?                               │
 │ flush()  ─►  view → plan → emit → ONE write   (one paint) │
 │                                                           │
 └───────────────────────────────────────────────────────────┘
```

Notes that fall out of the picture:

- When the mailbox is non-empty the wait is **0**, so a post takes one
  bare turn and is delivered at once.
- The mailbox round runs **first**, so a queued delivery lands before
  this turn's fresh I/O.
- An iteration that dispatched nothing paints nothing: no idle
  repainting, no "just in case" frame.
- The tick and probe deadlines are ETAs that get recomputed every turn,
  so they cannot drift into a cadence (§3.6).

### 3.2 A paint

```
 tui_runtime_flush(rt)
 │
 ├─ paint_begin                       ← a delivery transaction opens
 │
 ├─ RECONCILE  (decides the frame's meaning; no bytes out)
 │    • transcript commit pass
 │    • view(model, out)  → content bytes + TuiView declarations
 │    • capability probe: emit the query / advance the deadline
 │        (may fire on_term_reply → which may post)
 │
 ├─ tui_term_plan(term_state, frame)  ← PURE: transitions + post-state
 │    diffs render_mode, mouse, kbd, paste, cursor, inline geometry
 │
 ├─ EXECUTE   transitions → bytes, staged in out_stage
 │
 └─ DELIVER   ONE write                          ← the paint boundary
```

**One paint = one write.** This is about correctness before speed: under
ConPTY the presentation boundary _is_ the write boundary, so a paint that
writes twice publishes its intermediate cursor positions as frames of
their own (the "caret hop"). Everything a paint
emits — including nested paints opened by the transcript commit pass —
joins the enclosing paint.

The same fact is what makes "one dispatch ⇒ one paint" matter, and it is
why `post` adds a frame: a turn that dispatches twice paints twice, and
the terminal shows both.

### 3.3 The inline frame, byte by byte

`pulse` is an inline app (`TUI_RENDER_INLINE`): no alternate screen, the
frame is rewritten in place above the prompt. Here is the **real** first
paint, captured from the demo (`\e` = ESC, one write):

```
\e_Gi=31,s=1,v=1,a=q,t=d,f=24;AAAA\e\\e[?u\e[c\e[16t\e[>0q
\r pulse   60x12\e[K\r\n ticks=0 posts=0 sends=0 io=0 probe=0 booted=1\e[K
\r\n [q]uit [p]ost [s]end [space] off\e[K\r\n > \r\e[3C\e[?25h
```

(shown wrapped; the flush emits it as one string) and the second frame:

```
\e[3A\r pulse   60x12\e[K\r\n ticks=0 …\e[K\r\n [q]uit …\e[K\r\n > \r\e[3C
```

Decoded:

| Bytes                                                         | Who wrote it    | Why                                                                                                                                                                                  |
| ------------------------------------------------------------- | --------------- | ------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------ |
| `\e_Gi=31,…\e\` `\e[?u` `\e[?5522$p` `\e[c` `\e[16t` `\e[>0q` | the runtime     | the probe query set (kitty graphics, kitty kbd, clipboard-events DECRQM, DA1, cell size, XTVERSION), emitted once, ahead of the frame — because `view` declared `probe_terminal = 1` |
| `\r`                                                          | the runtime     | row 0's column-0 anchor; content never opens its own row                                                                                                                             |
| ` pulse   60x12`                                              | **your `view`** | content                                                                                                                                                                              |
| `\e[K`                                                        | **your `view`** | each row erases its own tail — see the warning below                                                                                                                                 |
| `\r\n`                                                        | **your `view`** | the row separator; the runtime counts rows by `\n`                                                                                                                                   |
| `\r` `\e[3C`                                                  | the runtime     | the declared cursor: CR, then forward to column 4                                                                                                                                    |
| `\e[?25h`                                                     | the runtime     | cursor visibility reconciled to the declaration                                                                                                                                      |
| `\e[3A` (later frames)                                        | the runtime     | up to the previous frame's first row: `inline_cursor_row`                                                                                                                            |

**The row-erase rule is the #1 first-app bug.** In the common case (no
width change, the frame's top row still on screen) the inline plan does
_not_ erase the rows it is about to overwrite: it moves up to the frame's
first row, returns to column 0, and writes the content over it. The only
wipe is `TERM_WIPE_STALE`, for rows **below** the new content. A row that
gets shorter therefore leaves its old tail on screen. Every nacre
component ends each painted row with `EL_TO_END` (`statusline.c`,
`textinput.c`, `list_popup.c`), and `pulse` does the same. Symptoms if
you forget: `[space] onf`, or a stale digit after a counter loses one.

```
 before:   [q]uit [p]ost [s]end [space] off
 after :   [q]uit [p]ost [s]end [space] onf     ← without EL
 correct:  [q]uit [p]ost [s]end [space] on      ← with \e[K per row
```

### 3.4 `send` vs `post`: the timelines

Both are legal from `update`; they differ in **when** the next `update`
runs, and therefore in **how many frames** the user sees.

```
 send() from inside update()      ──►  ONE turn, ONE paint
 ──────────────────────────────────────────────────────────────────
   turn N
     update(KEY 's')                        your message handler
       └─ tui_runtime_send(SENT)            the nested update runs NOW
            update(SENT) → returns
       returns
     flush() ───────────────────────────►   paint #1

 post() from inside update()     ──►  one turn PER round, one paint each
 ──────────────────────────────────────────────────────────────────
   turn N
     update(KEY 'p')
       └─ tui_runtime_post(POSTED)          queued; update returns first
     flush() ───────────────────────────►   paint #1   (posts=0)

   turn N+1        the wait was 0: the mailbox is a dispatch source
     tui_runtime_drain() → update(POSTED)
     flush() ───────────────────────────►   paint #2   (posts=1)

   turn N+2        only if that update posted again
     tui_runtime_drain() → update(POSTED)
     flush() ───────────────────────────►   paint #3   (posts=2)
```

Consequences:

- **`send`:** one paint, the intermediate model state skipped, and the
  outer `update` still on the stack. Use it where the order of the two
  effects is what matters — nevermore's _echo the line, then start the
  turn_.
- **`post`:** one extra paint per delivered round, and the intermediate
  state becomes visible. `pulse`'s `p` produces **three** frames in the
  real loop — the key's turn, round 1, round 2 (the demo above shows
  exactly those). Use it when an app produces an event while handling an
  event.
- **Both are legal.** Neither is the canonical choice: the mailbox is a
  scheduler whose contract reads _never re-entrant, one round per turn_,
  and `send` uses the stack, whose contract reads _now_.

This is also the "two render cycles" note from the mailbox work: Elm's own
runtime does `update → view` **per message**, so a `Msg` produced while
handling an event gets its own render pass. nacre now matches that. On a
POSIX terminal the two writes usually coalesce on screen; under ConPTY
they are two presented frames, because delivery _is_ presentation.

### 3.5 Subscriptions

Elm declares `subscriptions : Model -> Sub Msg`; the runtime diffs the
result and subscribes/unsubscribes its effect managers. nacre asks a pull
callback **before every wait** and diffs the _handles_ itself:

```
   ┌──────────────┐    fill_io_sources(out, cap, app)     ┌────────────┐
   │  your model  │ ─────────────────────────────────────►│  runtime   │
   │              │◄──── the zeroed TuiIoSource array ────│  reconcile │
   └──────────────┘                                       └─────┬──────┘
        ▲                                                       │
        │  on_io_ready(handle, ready_bits, app)                 ▼
        └──────────────────────────────────────────── poll(fds)
```

```c
static size_t app_fill(TuiIoSource *out, size_t cap, void *ud)
{
    App *a = ud;
    if (!out || cap == 0 || a->pipe_rd < 0)
        return 0;                      /* unsubscribe: return fewer */
    out[0].handle = a->pipe_rd;
    out[0].flags  = TUI_IO_READ;       /* TUI_IO_READ | TUI_IO_WRITE */
    out[0].kind   = TUI_SRC_FD;        /* FD | SOCKET | HANDLE (Win) */
    return 1;
}
```

There is no register/unregister lifecycle: the set you return _is_ the
subscription, and a shorter set unsubscribes. The consumer obligations
(`runtime.h`) are short and every one of them bites eventually:

- spurious wakeups are allowed — re-check state;
- **clear `TUI_IO_WRITE` when drained**, or the loop spins;
- do not declare the same handle twice (undefined; a Windows wait set
  refuses it);
- **EOF is readable** — a closed peer must be dispatched READ;
- the runtime resets nothing it did not create (a manual-reset event
  left signalled wakes the loop forever);
- the array is zeroed before the call, so set only what you mean;
- `TUI_IO_SOURCE_MAX` (32) is the whole budget — a job you fail to
  declare is never drained, so its child blocks on a full pipe. nevermore
  asserts this at compile time:
  `typedef char fits[(TUI_IO_SOURCE_MAX >= NM_PROC_MAX_JOBS + 3) ? 1 : -1];`

A thread outside the loop **does not** get its post seen by waiting: it
declares its own wake source (pipe, eventfd, auto-reset event) here and
posts from `on_io_ready`, on the loop thread.

### 3.6 The tick pair

A tick is a **pair** of callbacks. `get_tick_timeout_ms` answers "when is
my next timed event?", `on_tick` is the event itself:

```
   get_tick_timeout_ms(app)  ──►  ms to the next event: -1 none, 0 due now
   on_tick(app)              ──►  the event; re-arm your deadline here
```

The runtime asks the ETA at the top of every turn, adds it to the current
time to get an **absolute deadline**, waits at most that long, and tests
the same deadline after the wait:

```
 ┌──────────── one timer, two turns ───────────────────────────────┐
 │                                                                 │
 │ turn N      t=0     ask: left=250    deadline=250               │
 │                     wait(min(250, esc, probe, mailbox))         │
 │                     a key arrives at t=100 → wake, dispatch     │
 │                     tick due? 100 < 250 → no                    │
 │                                                                 │
 │ turn N+1    t=100   ask: left=150    deadline=250   ← unchanged │
 │                     wait 150, nothing arrives                   │
 │                     tick due? 250 ≥ 250 → on_tick()             │
 │                     on_tick re-arms: next = now + 250 = 500     │
 │                                                                 │
 └─────────────────────────────────────────────────────────────────┘
```

Two separate things are going on, and confusing them is the usual bug:

- **Inside a turn**, the deadline is fixed before the wait and tested
  afterwards, so a key or an fd arriving early neither fires the tick
  early nor moves it.
- **Across turns**, the deadline is recomputed from whatever ETA you
  returned. That is why the callback hands back the **time left** on your
  deadline, not a fixed period.

Returning a constant looks innocent and is correct only as long as the
loop actually sleeps. When something else wakes it more often than the
period, every turn restarts the count and the tick never fires. Measured
on an app whose `fill_io_sources` declares an always-readable fd:

```
   every turn returns 250               ticks fired in 2 s: 0
   every turn returns deadline - now    ticks fired in 2 s: 3
```

The fix belongs in the app, because only the app knows when its event is
due:

```c
static void app_tick(void *ud)          /* in update(), or in on_tick */
{
    App *a = ud;
    a->next_tick_ms = now_ms() + 250;   /* the ABSOLUTE time */
    ...
}

static int app_tick_ms(void *ud)        /* asked every turn */
{
    App *a = ud;
    if (!a->pulse_on)
        return -1;                      /* nothing armed: block */
    long long left = a->next_tick_ms - now_ms();
    return left > 0 ? (int)left : 0;    /* 0 = due now */
}
```

`pulse` stores `next_tick_ms` and returns the time left (see §2.2).
nevermore does the same for all six of its timers: each holds an absolute
due time and reports `nm_until_ms(due)`, `nm_chat_app_tick_ms` returns the
**minimum** over the table, and `nm_chat_app_tick` fires whatever is due.

Two edge cases the runtime pins down: `0` means _due now_ and is
dispatched in the same iteration (it is never replaced by a default
interval), and `-1` means nothing is armed, so the loop blocks. The loop
owns no cadence of its own: with no `get_tick_timeout_ms` installed,
`on_tick` is never due.

`on_tick` carries no message: it may mutate the model directly, and the
turn's flush paints the result (§4.5). Posting from it adds another turn.

### 3.7 The capability probe

Some layout cannot be decided without asking the terminal (graphics
protocol, cell size). The answer arrives whenever the terminal feels like
it, so the runtime sends a query and waits for the reply:

```
  view declares probe_terminal = 1
            │
            ▼
  flush: probe_maybe_start   → emit the query ahead of the frame,
                               claim the parser's reply slot,
                               arm the deadline (250 ms by default)
            │
   ┌────────┴─────────┐
   ▼                  ▼
 replies decode      deadline passes / loop exits / probe_settle() /
 (FIFO: kitty ack,   probe_ensure() from the transcript's IMAGE gate
  DA1, cell, XTVERSION)
   └────────┬─────────┘
            ▼
  profile.resolved = 1  →  on_term_reply(profile)   ← exactly once
            │
            └──► its handler posts a message:
                 it fires inside flush's reconcile, so the frame's
                 meaning is already decided.
```

`tui_runtime_terminal_profile(rt)` never returns NULL: before the verdict
`resolved == 0`, so an ungated consumer degrades to text instead of
mis-laying-out. Env-derived fields (`truecolor`, `iterm2_images`,
`sixel`) are readable **before** the verdict; query-derived ones
(`kitty_graphics`, `cell_w_px`, `kbd_protocol`, `clipboard_events`, …)
are not.

Hosts that know the answer is not coming call
`tui_runtime_probe_settle(rt)`; one that arms no deadline
(`probe_timeout_ms = -1`) **must**, because nothing else will.

### 3.8 Clipboard read (OSC 5522)

On a terminal that speaks the protocol (kitty, Ghostty, portty), the
terminal can hand you its clipboard instead of pasting text, and the
bytes cross SSH inside the terminal stream:

1. Declare `clipboard_events = 1` on the view once
   `profile->resolved && profile->clipboard_events` holds. The runtime
   enables `CSI ? 5522 h`, turns the parser's reassembler on, and
   disables the mode at teardown.
2. The user's terminal paste key arrives as one `TUI_MSG_CLIPBOARD`:
   `kind == TUI_CLIP_TYPES`, `data` is the space-separated MIME list,
   `pw` is the one-time password (and `primary` says `loc=primary`).
3. Pick a type and return `tui_cmd_clipboard_read(mime, pw, "Paste
   event", primary)` from `update`. The reply completes as a
   `TUI_MSG_CLIPBOARD` with `kind == TUI_CLIP_DATA` (`mime` + `data` +
   `len`), or `TUI_CLIP_ERROR` with `data` holding `EPERM`, `ENOSYS`,
   `EBUSY`, `EFBIG`, `EIO` or `ENODATA`.

`TuiRuntimeConfig.clipboard_max_bytes` bounds one transfer (0 = 16 MiB).
nacre does not own a timeout: the app decides when a wait is over and
what a MIME type means. Ctrl+V and `/paste`-style explicit reads are the
app's call, not the runtime's. On Windows, ConPTY may not pass 5522; the
probe then never sees an answer and the app never enables the mode.

---

## 4. Where nacre breaks with Elm

Faithful in the large, imperative in the small. Seven places, ordered by
how likely they are to bite you.

### 4.1 `update` mutates the model and returns only the Cmd

```c
TuiUpdateResult (*update)(TuiModel *model, TuiMsg msg);
```

Elm: `Msg -> Model -> ( Model, Cmd Msg )` — the new model is a **value**.
nacre: the model is an object you mutate in place, and only the Cmd comes
back.

_What you lose:_ no `Model == Model` check to skip a render; no history
of states (no time travel, no replay); no purity — `update` can reach
anything the model points at.

_How to live with it:_ keep the model small and flat per concern; treat
every pointer in it as owned by exactly one module; never allocate in
`update` without a matching `free` in `component->free`.

### 4.2 A returned `Cmd` runs **now**, and can re-enter `update`

```c
int tui_runtime_send(TuiRuntime *rt, TuiMsg msg)
{
    TuiUpdateResult r = rt->component->update(rt->model, msg);
    if (r.cmd)
        return execute_cmd(rt, r.cmd);   /* ← update() has returned */
    return rt->running;
}
```

and inside `execute_cmd`:

```c
TuiMsg result_msg = cmd->payload.custom.callback(cmd->payload.custom.data);
if (result_msg.type != TUI_MSG_NONE)
    tui_runtime_send(runtime, result_msg);   /* ← nested update() */
```

Elm **enqueues** a Cmd and its message comes back as a new dispatch. That
enqueue boundary is the reason Elm has no re-entrancy. nacre runs the
effect inline and feeds its message straight back.

_This is the one open inconsistency in the design:_ the mailbox was
changed to be async — `tui_runtime_drain` is one round, a post is the
next turn's — for exactly this reason. The `Cmd` path kept the old
behaviour. The same argument applies; the fix is one line (defer the
custom callback's message through the mailbox instead of `send`). The
mini app's `c` key demonstrates the current behaviour directly: the
callback's message reaches `update` before the key's own dispatch
returns, and `cooked=1` shows up in the same frame (§1.4).

_How to live with it:_ treat a custom Cmd's callback as a **producer**:
have it `tui_runtime_post` the message and let the mailbox own the round.
Or use `tui_runtime_schedule(rt, cmd)` when the effect should be one
round out.

The rest of `execute_cmd` is a small, closed vocabulary:

| Cmd                                            | Effect                                                                |
| ---------------------------------------------- | --------------------------------------------------------------------- |
| `TUI_CMD_QUIT`                                 | `running = 0` — the loop ends at the next turn                        |
| `TUI_CMD_NONE`                                 | nothing                                                               |
| `TUI_CMD_BATCH`                                | recurse; a child that returns 0 aborts and frees the rest unrun       |
| `TUI_CMD_CLIPBOARD_COPY`                       | `clipboard_handler` if installed, else OSC 52 as **its own paint**    |
| `TUI_CMD_CLIPBOARD_READ`                       | OSC 5522 read request (enables parser capture; its own paint)         |
| `TUI_CMD_CUSTOM_BASE+`                         | call the callback; its `TuiMsg` goes back through `update` (above)    |
| `LINE_SUBMIT` / `TAB_COMPLETE` + `cmd_handler` | delegate — **the handler owns the cmd**, the runtime does not free it |
| any other, no handler                          | falls through and is **silently freed**                               |

Ownership: the runtime always frees the Cmd, _except_ the `cmd_handler`
branch. That is the one trap in the API.

### 4.3 `init`'s Cmd runs before the first frame

`tui_runtime_create` calls `init`, then `execute_cmd(init_result.cmd)` —
before any `view`, before the probe has started, before the terminal has
been touched. Elm enqueues `init`'s Cmd and runs it after the first
render.

_Visible symptom, in the wild:_ nevermore cannot apply its chrome colours
at construction, because the colour tier comes from the probe's profile
and the probe does not exist yet. `chat_app_view` carries a per-frame
guard, `if (color_depth(app) != app->applied_depth) apply_chrome_colors(app);`,
whose only job is to apply them on the first frame whose tier changed.

_How to live with it:_ an `init` Cmd is fine for work that needs nothing
from the runtime. Anything that needs the terminal or the profile waits
for the first frame (or for `on_term_reply`).

### 4.4 `view` gets a `const` model and may not honour it

nacre's own components need a filled parent struct before they can paint
(`tui_statusline_view(&sl, out)` reads `sl->pieces`; the statusline is
_declared_ in `update`-time code and laid out at paint time). So
`chat_app_view` starts with

```c
NmChatApp *app = (NmChatApp *)model;   /* const cast, deliberate */
...
compose_status(app);                   /* fills the statusline model */
```

Elm's `view` is a pure function. A nacre `view` is a **paint pass** that
may write into the model on its way out.

_How to live with it:_ decide in `update`, lay out in `view`; never let a
`view`-time mutation be something `update` needed to know. If a value
must survive the frame, it belongs in the model and gets set by `update`.

### 4.5 Loop callbacks bypass `update`

Elm's subscriptions deliver `Msg`. nacre's callbacks receive control and
an `event_data` pointer:

```c
void (*TuiOnTick)(void *user_data);
void (*TuiOnIoReady)(intptr_t handle, unsigned ready, void *user_data);
void (*TuiOnResize)(int width, int height, void *user_data);
```

They may mutate the model directly, and the loop paints the result, which
is the second invariant from §1 doing its job. `pulse`'s `on_tick` works
this way (`a->ticks++`).

_The catch:_ a direct mutation bypasses `update`, so nothing else in the
system knows it happened: no message, no log, and a test that drives via
`send` will not see it. _Rule:_ post when the change is the model's
business (state another module must observe); mutate directly only for
presentation-frequency state the callback itself owns.

### 4.6 A Cmd can paint

`TUI_CMD_CLIPBOARD_COPY` opens its own paint and writes OSC 52
(`runtime.c`). It is the only effect that touches the terminal without a
`view` in the chain, and it is ordered with the enclosing paint (one
delivery). Harmless, but it means "only `view` writes" is _nearly_ true.

### 4.7 A subscription is a handle, with no value to diff

`Sub Msg` is a value Elm can compare and diff; nacre's are
`(handle, kind, flags)` triples re-declared each wait. There is no
`Msg`-producing abstraction: readiness arrives as a callback, and the app
decides what message (if any) to post. The spirit survives — _the model
decides what it wants, every turn_ — the type does not.

One consequence worth keeping: `fill_io_sources` is called on the **loop
thread**, between dispatches, so it may read the model without locking,
and everything it declares must be stable until the next call.

---

## 5. What nacre does better than its ancestors

Worth knowing, because it changes how you write an app. nacre descends
from Bubbletea v1's shape, and in three places it is more Elm than that.

1. **Terminal modes live in the view's declarations.** Bubbletea v1
   offered `tea.EnterAltScreen` and `tea.EnableMouseCellMotion` as
   _commands_. Here `render_mode`, `mouse_mode`, `kbd_enhancements`,
   `bracketed_paste`, `window_title` and `cursor` are `TuiView` fields
   that the runtime diffs against the terminal's tracked state, emitting
   only the transitions. A frame's meaning becomes a pure function of the
   model, which is what TEA wants, and it is what lets `probe_terminal`,
   keyboard tiers and cursor visibility work as declarations.

2. **One paint is one write.** The render path is
   `reconcile → plan → execute → deliver`, with the planner a pure
   function (`tui_term_plan`) and the delivery atomic. Everything else
   follows: the transcript's commit pass joins the enclosing paint, a
   turn paints once, and the number of writes is a testable invariant
   (`out_write_count`).

3. **The mailbox is a real scheduler.** `post` gives Elm's async
   message delivery in C, without a thread and without a self-pipe: the
   ready bit is a queue count, the wait caps to 0, one round runs per
   turn, and the mailbox never re-enters `update`. (A custom `Cmd`'s
   callback still can — that is the surviving exception, §4.2.) This is
   the part most C-TUI libraries get wrong by making every callback
   re-enter `update`.

---

## 6. Rules, gotchas, checklist

### The five rules

1. **Declare the terminal state; write only content bytes.** `view`
   produces rows and sets fields; terminal modes, cursor and probe are
   `TuiView` members.
2. **Every row erases itself** (`EL_TO_END` before the `\r\n`) — the plan
   only wipes rows _below_ the new content.
3. **No flush inside `update` or `view`.** The turn paints once. (A
   deliberate mid-effect paint is rare: nevermore does it once, to echo a
   submitted line before a slow send.)
4. **Messages are the only road to `update`.** `post` from anywhere on
   the loop thread; a foreign thread declares a wake source first.
5. **Nothing is freed twice.** The runtime frees Cmds (except through
   `cmd_handler`) and frees messages it drains; you free a message you
   `send` yourself; a custom message's `data` is yours.

### Gotchas worth knowing up front

| Symptom                                | Cause                                                                                                             |
| -------------------------------------- | ----------------------------------------------------------------------------------------------------------------- |
| Stray characters after a value shrinks | no `EL_TO_END` per row (§3.3)                                                                                     |
| Frame drifts down the screen           | a leading `\r` or a `\n` instead of `\r\n` in content                                                             |
| Two frames where you expected one      | a `post` where a `send` would do (§3.4)                                                                           |
| `update` never runs                    | posted from a foreign thread with no declared wake source                                                         |
| Loop at 100 % CPU                      | `TUI_IO_WRITE` still declared on a drained source                                                                 |
| Blank screen, no error                 | `raw_mode` with no tty — `tui_runtime_run` returns -1; check `isatty(0)` first                                    |
| Prompt duplicated / rows stranded      | terminal narrower than the recorded frame (reflow) or shorter than the frame (top lost) — a documented limitation |
| `probe` never resolves in a test       | `probe_timeout_ms < 0` and nobody called `tui_runtime_probe_settle`                                               |
| Output appears above the frame         | printing to stdout directly in inline mode; use `tui_runtime_finish_inline(rt)` first                             |
| Cmd handler's cmd leaks / double-frees | `cmd_handler` owns the cmd; the runtime does not free it                                                          |

### Testing a nacre app

The embedding mode is the test mode. The pattern (nevermore's test setup):

```c
TuiRuntimeConfig cfg = { .raw_mode = 0, .output = tmpfile(),
                         .probe_timeout_ms = -1 };  /* no clock-driven probe */
rt = tui_runtime_create(&component, app, &cfg);

tui_runtime_flush(rt);                       /* frame 0, like run() does     */
tui_runtime_send(rt, tui_msg_key(TUI_KEY_ENTER, 0, 0));   /* a key        */
tui_runtime_process_input(rt, (const unsigned char *)"hi", 2); /* raw bytes */
tui_runtime_probe_settle(rt);                /* the verdict the test feeds  */
tui_runtime_drain(rt);                       /* one mailbox round           */
tui_runtime_flush(rt);                       /* one paint                   */
const char *frame = tui_runtime_render(rt);  /* the view's bytes            */
```

Assert on the **declaration** (the model, the `TuiView`, the component's
own state) before asserting on bytes; bytes are nacre's contract, and
nacre tests those. When you must assert on bytes, assert on a frame; a
write count is nacre's own invariant.

---

## 7. Appendix: replacing the loop

`tui_runtime_run` is a convenience, and you can replace it. If you own
the event loop (an existing server, a test setup, a Lisp host), do what
§3.1's turn does:

```
  tui_runtime_start(rt)                    enter/leave terminal modes
  loop {
      wait on:  your fds, stdin,
                tui_runtime_input_timeout_ms(rt),   ← parked ESC, -1 = none
                your own timers
      tui_runtime_drain(rt)                ONE round, once per turn
      tui_runtime_process_input(rt, buf, n)
      tui_runtime_input_expire(rt)         when the ESC ETA hits 0
      tui_runtime_probe_check(rt)          every turn; it returns at once
                                           once the probe has a verdict)
      tui_runtime_flush(rt)                if anything dispatched
  }
  tui_runtime_probe_check(rt)              a verdict is guaranteed, once
  tui_runtime_stop(rt)
  tui_runtime_free(rt)                     frees the model via component->free
```

Three duties come with the job, and they are the same three the
high-level loop discharges: **drain once per turn** (a single round),
**settle the probe** (otherwise the transcript's IMAGE gate waits), and
**paint what you dispatched**.

The probe deserves one caveat: the high-level loop caps its wait by the
probe's own deadline (`runtime_probe_wait_ms` is internal), so a loop of
your own that can block indefinitely should arm `probe_timeout_ms = -1`
and call `tui_runtime_probe_settle(rt)` itself, the shape tests take, where
the host knows when no answer is coming.

`tui_runtime_exec` exists for this mode — performing a Cmd from outside
any `update`. It is deprecated for a reason: inside a message handler,
return the Cmd and let the runtime execute it, in order, with the turn
that produced it.
