/* reconcile.h - the frame planner: (tracked state, frame) -> transitions
 *
 * The flush is paint_begin -> RECONCILE (commit pass, view(), probe) ->
 * PLAN (this header's tui_term_plan) -> EXECUTE (runtime.c serializes the
 * plan's steps) -> paint_end (the one delivery). The plan step is what
 * makes "reconcile decides, the paint obeys" literal: nothing after the
 * planner runs decides anything, and the planner itself emits nothing
 * and mutates nothing. It is a pure function of the tracked terminal
 * state (TuiTermState, runtime.h) and the frame the reconcile step
 * staged — so a test can drive it with stack structs, no runtime and no
 * terminal, and assert the transitions as data.
 *
 * Each TuiTermStep kind has a fixed, total byte translation in the
 * executor — no arithmetic lives there, only formatting. The ordering
 * rules the paint used to enforce by call-site discipline are properties
 * of the step list and are asserted by tests/test_reconcile.c:
 *   - mode steps precede TERM_CONTENT, so content lands on the right
 *     buffer with the right input modes;
 *   - a frame that ends hidden carries TERM_HIDE before its content and
 *     a frame that ends visible carries TERM_SHOW after its placement —
 *     never both in one plan (the hide/show pair a splitting transport
 *     turns into a visible strobe; see the Paint section of runtime.c);
 *   - an inline plan's TERM_CONTENT is immediately preceded by
 *     TERM_CR when it carries bytes: row 0's column-0 return is the
 *     plan's, never the content's (an empty frame anchors nothing —
 *     it has nothing to land, and the commit seam owns the screen).
 *
 * Internal to nacre (not installed): tests include this header via the
 * src/ include path. Like fit.h, these are building blocks, not API.
 */

#ifndef NACRE_RECONCILE_H
#define NACRE_RECONCILE_H

#include "nacre/component.h"
#include "nacre/runtime.h"

/* What the reconcile step decided this frame means. Filled by
 * runtime_reconcile() in runtime.c; consumed by tui_term_plan(). */
typedef struct RuntimeFrame
{
    TuiView view; /* the frame's declarations, copied from view() */

    /* The frame's rendered bytes, borrowed from the runtime's view
     * buffer (stable for the plan's lifetime — nothing appends between
     * reconcile and execute). */
    const char *content;
    size_t content_len;

    /* The geometry this frame is laid out against, snapshotted so the
     * planner does not read the runtime's live fields. */
    int term_width;
    int term_height;

    /* The capability probe starts with this frame: its query bytes go
     * out ahead of the content (the reply then arrives as input while
     * the frame is on screen). */
    int probe_query;
} RuntimeFrame;

/* One terminal transition. `a`/`b` are kind-specific integers (row
 * counts, a target mode, a 1-indexed position); every kind's meaning is
 * fixed and total — the executor formats, never decides. */
typedef enum
{
    TERM_PROBE_QUERY,  /* the capability query (tui_term_probe_query) */
    TERM_ALT,          /* a: 1 = enter alternate screen, 0 = exit */
    TERM_MOUSE,        /* a: target TuiMouseMode; undo the pushed one first */
    TERM_KBD,          /* a: target TuiKeyboardEnhancements (pop + push) */
    TERM_PASTE,        /* a: 1 = bracketed paste on, 0 = off */
    TERM_CLIP_EVENTS,  /* a: 1 = clipboard paste events on, 0 = off */
    TERM_HIDE,         /* DECTCEM off — only when the frame ends hidden */
    TERM_SHOW,         /* DECTCEM on — only after the frame's placement */
    TERM_UP,           /* a: rows up */
    TERM_CR,           /* column 0 of the current row */
    TERM_ED,           /* erase display from cursor down */
    TERM_WIPE_ROWS,    /* a: wipe a rows walking DOWN (CR+EL each, CUD
                          between), ending on the last of them */
    TERM_WIPE_STALE,   /* a: step down a rows wiping each (CUD+CR+EL),
                          then return up a rows — ends where it began */
    TERM_CONTENT,      /* the frame's bytes (frame.content) */
    TERM_TITLE,        /* the frame's window title (plan.title) */
    TERM_PLACE_INLINE, /* a: rows up (>=0), b: cols forward (>=0); always
                          CRs to column 0 first */
    TERM_PLACE_ABS,    /* a: row, b: col (1-indexed) — absolute placement */
} TuiTermStepKind;

typedef struct TuiTermStep
{
    TuiTermStepKind kind;
    int a;
    int b;
} TuiTermStep;

/* Upper bound on a plan's steps. Bounded by construction: the row walks
 * are single steps however many rows they cover, so the largest template
 * (probe + hide + keyboard + paste + reflow erase + content + stale
 * wipe + placement + show) is 12. A full plan is a planner bug, and the
 * planner asserts rather than truncating silently. */
#define TUI_TERM_PLAN_MAX 20

typedef struct TuiTermPlan
{
    TuiTermStep steps[TUI_TERM_PLAN_MAX];
    int step_count;

    /* The terminal state once this plan's bytes have delivered. The
     * executor applies it wholesale; planning never mutates the runtime.
     * A FULL TuiTermState, not a delta: the compiler then forces every
     * new tracked field through the planner. */
    TuiTermState post;

    /* Buffer ops on the reflow evidence, executed alongside post:
     * record = copy the frame's bytes into post.inline_last_frame (so a
     * later width change can erase them reflow-aware); forget = the
     * recorded rows are no longer on screen. */
    int record_frame;
    int forget_frame;

    /* TERM_TITLE's payload, borrowed from the frame's view. */
    const char *title;
} TuiTermPlan;

/* Plan this frame's transitions against the tracked state. Pure: reads
 * cur (including the recorded inline frame's bytes for the reflow walk)
 * and frame, writes only plan. No emission, no runtime mutation, no
 * allocation, no clock. */
void tui_term_plan(const TuiTermState *cur, const RuntimeFrame *frame,
                   TuiTermPlan *plan);

/* The physical extent of a recorded inline frame after the terminal
 * re-wrapped (reflowed) it to new_width: the cursor's physical row and
 * the frame's total physical rows, clamped to the screen. Reads the
 * frame's bytes as the terminal would have wrapped them (cells per
 * logical line, wide clusters included). Returns the physical row the
 * recorded cursor sits on; *phys_total receives the frame's total
 * physical rows. Exposed for tests; the planner is the only caller. */
int tui_inline_reflow_extent(const char *bytes, size_t len, int new_width,
                             int cursor_row, int cursor_col, int screen_rows,
                             int *phys_total);

#endif /* NACRE_RECONCILE_H */
