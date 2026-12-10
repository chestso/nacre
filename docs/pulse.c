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
 * mode the one a test harness uses. */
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
    /* -1: arm no probe deadline. The harness feeds the answer (here:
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
