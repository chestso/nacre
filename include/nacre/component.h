/* component.h - Component interface for nacre TUI library
 *
 * Components follow the Elm Architecture pattern:
 * - init: Create initial model state
 * - update: Handle messages and update state
 * - view: Render current state to output buffer
 * - free: Cleanup resources
 */

#ifndef NACRE_COMPONENT_H
#define NACRE_COMPONENT_H

#include "cmd.h"
#include "dynamic_buffer.h"
#include "msg.h"

/* Mark an API as deprecated. Emits a compiler warning on use under
 * GCC/Clang; expands to nothing under other compilers. The argument
 * is a short message naming the recommended replacement. */
#if defined(__GNUC__) || defined(__clang__)
#define NACRE_DEPRECATED(msg) __attribute__((deprecated(msg)))
#else
#define NACRE_DEPRECATED(msg)
#endif

/* Forward declaration for model base type */
typedef struct TuiModel TuiModel;

/* Base model structure - all component models should "inherit" from this */
struct TuiModel
{
    int type; /* Component type identifier */
};

/* Cursor position carried on TuiView.
 *
 * Bubbletea v2 alignment: components no longer emit cursor-positioning
 * sequences inside view(); they declare cursor placement on the
 * TuiView returned by view(). Set visible=0 to keep the cursor hidden. */
typedef struct TuiCursor
{
    int row;     /* 1-indexed terminal row */
    int col;     /* 1-indexed terminal column */
    int visible; /* 0 = hidden, 1 = place at row,col */
} TuiCursor;

static inline TuiCursor tui_cursor_hidden(void)
{
    TuiCursor c = { 0, 0, 0 };
    return c;
}

static inline TuiCursor tui_cursor_at(int row, int col)
{
    TuiCursor c = { row, col, 1 };
    return c;
}

/* Mouse tracking modes — declared each frame on TuiView. */
typedef enum
{
    TUI_MOUSE_MODE_NONE = 0,
    TUI_MOUSE_MODE_CELL_MOTION, /* SGR mouse, button events + cell motion */
    TUI_MOUSE_MODE_ALL_MOTION,  /* SGR mouse, all motion regardless of button */
} TuiMouseMode;

/* Keyboard-enhancement bitmask — declared each frame on TuiView.
 *
 * These are the Kitty protocol's progressive-enhancement bits, pushed
 * onto the terminal's own stack (see ansi_format_kbd_push): the
 * terminal's answer to `CSI ? u` says what it actually set. The bits
 * are cumulative in effect — a declaration that names a higher tier
 * asks for the lower one too (report-all-keys implies disambiguation,
 * and associated text is undefined without report-all-keys). */
typedef enum
{
    TUI_KBD_NONE = 0,
    /* Flag 1: disambiguate escape codes. Esc, alt+key, ctrl+key and
     * ctrl+alt+key arrive as CSI u sequences instead of the legacy
     * bytes that collide with control codes. Enter, Tab and Backspace
     * keep their legacy bytes (the spec's shell-recovery exception), so
     * Shift+Enter is still indistinguishable from Enter at this tier. */
    TUI_KBD_KITTY = 1 << 0,
    /* Flag 8: report all keys as escape codes — text keys included,
     * which is what makes Shift+Enter (CSI 13;2u) tellable from Enter.
     * A plain key's text is then NOT sent as text, so a capital arrives
     * as its unshifted key code plus SHIFT unless flag 16 is set too. */
    TUI_KBD_KITTY_ALL_KEYS = 1 << 1,
    /* Flag 16: report associated text — the produced text rides the key
     * event (CSI 97;2;65u for shift+a), so capitals and IME text arrive
     * as themselves. Undefined without ALL_KEYS, and dropped there (the
     * runtime pushes no 16 for a declaration that names only it). */
    TUI_KBD_KITTY_TEXT = 1 << 2,
} TuiKeyboardEnhancements;

/* Render mode — declares how the runtime should paint each frame, and
 * WHICH SCREEN BUFFER the frame owns. This is the one declaration that
 * decides the buffer; there is no separate alt-screen flag.
 *
 * TUI_RENDER_ALT_SCREEN: full-screen, alternate buffer (the classic
 *   TUI mode — the runtime enters \033[?1049h when the terminal is in
 *   the primary buffer, repaints from 1,1 each frame).
 * TUI_RENDER_INLINE: inline in the primary buffer — no alt screen; the
 *   runtime exits the alternate buffer if the terminal is in one, then
 *   cursor-up + erase + repaint each frame (like Python's pyrepl). */
typedef enum
{
    TUI_RENDER_ALT_SCREEN = 0, /* default: full-screen, alt buffer */
    TUI_RENDER_INLINE,         /* inline in primary buffer */
} TuiRenderMode;

/* Per-frame view: rendered content plus terminal-mode declarations.
 *
 * Bubbletea v2 alignment: components return a TuiView from their
 * view() slot. The runtime diffs each frame's TuiView against tracked
 * terminal state and emits only the bytes needed to reach the requested
 * state. Terminal-mode imperative commands (TUI_CMD_ENTER_ALT_SCREEN,
 * TUI_CMD_SET_WINDOW_TITLE, etc.) are gone — declare what you want
 * here instead. */
typedef struct TuiView
{
    /* Rendered content. The component writes bytes to this buffer; the
     * runtime owns its lifetime and clears it before each view() call.
     *
     * Inline frames: the runtime anchors row 0 — the plan emits the CR
     * that returns to column 0 wherever its geometry left the cursor.
     * Inline content therefore begins at column 0 and must not open
     * with its own CR (a leading CR is an idempotent leftover, not a
     * contract); interior row starts are the content's ("\r\n" between
     * rows — the runtime counts frame rows by '\n'). */
    DynamicBuffer *layer;

    /* Terminal-mode declarations. */
    TuiRenderMode render_mode;                /* screen buffer + how each frame is painted (default: ALT_SCREEN) */
    TuiMouseMode mouse_mode;                  /* mouse tracking */
    TuiKeyboardEnhancements kbd_enhancements; /* keyboard protocol */
    int bracketed_paste;                      /* 1 = enable bracketed paste */
    int clipboard_events;                     /* 1 = enable OSC 5522 paste events */

    /* Window title. NULL = leave alone. */
    const char *window_title;

    /* Ask the runtime to probe terminal capabilities once (graphics
     * protocol, cell size) — see terminal_profile.h. Declaring it on
     * any frame's view enables the probe; the runtime emits the query
     * once, ahead of that frame's content, and reports the verdict
     * through TuiRuntimeConfig::on_term_reply. Components that gate
     * layout on capability (an image block's row reservation) must
     * declare it; everything else leaves it 0. */
    int probe_terminal;

    /* Cursor placement. visible=0 = hidden. */
    TuiCursor cursor;
} TuiView;

/* Initialise a TuiView with all modes off and the given content buffer. */
static inline TuiView tui_view_default(DynamicBuffer *layer)
{
    TuiView v = { 0 };
    v.layer = layer;
    return v;
}

/* Update result - returned by update function */
typedef struct
{
    TuiCmd *cmd; /* Command to execute (NULL for no command) */
} TuiUpdateResult;

/* Init result - returned by init function (Elm Architecture: init returns (Model, Cmd)) */
typedef struct
{
    TuiModel *model; /* Initialized model (NULL on failure) */
    TuiCmd *cmd;     /* Initial command to execute (NULL for no command) */
} TuiInitResult;

/* Component interface - virtual function table */
typedef struct TuiComponent
{
    /* Initialize and return model + optional initial command */
    TuiInitResult (*init)(void *config);

    /* Update model with message, return optional command */
    TuiUpdateResult (*update)(TuiModel *model, TuiMsg msg);

    /* Render model state. Component writes content bytes to `out` and
     * returns a TuiView whose layer is `out`, populated with the
     * terminal-mode declarations the component wants for this frame
     * (alt-screen, mouse mode, cursor, window title, etc.). */
    TuiView (*view)(const TuiModel *model, DynamicBuffer *out);

    /* Free model and associated resources */
    void (*free)(TuiModel *model);
} TuiComponent;

/* Helper macro to define component type ID */
#define TUI_COMPONENT_TYPE_BASE 100

/* Helper to create an update result with no command */
static inline TuiUpdateResult tui_update_result_none(void)
{
    TuiUpdateResult result = { .cmd = NULL };
    return result;
}

/* Helper to create an update result with a command */
static inline TuiUpdateResult tui_update_result(TuiCmd *cmd)
{
    TuiUpdateResult result = { .cmd = cmd };
    return result;
}

/* Helper to create an init result with model and command */
static inline TuiInitResult tui_init_result(TuiModel *model, TuiCmd *cmd)
{
    TuiInitResult result = { .model = model, .cmd = cmd };
    return result;
}

/* Helper to create an init result with no initial command */
static inline TuiInitResult tui_init_result_none(TuiModel *model)
{
    TuiInitResult result = { .model = model, .cmd = NULL };
    return result;
}

#endif /* NACRE_COMPONENT_H */
