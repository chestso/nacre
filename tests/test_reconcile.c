/* test_reconcile.c - the frame planner as data
 *
 * tui_term_plan() is a pure function of (tracked state, frame): these
 * tests drive it with stack structs — no runtime, no terminal, no
 * component — and assert the transitions and the post-state directly.
 * The properties that used to live only in the paint's call-order
 * discipline are asserted here:
 *   - no plan carries both TERM_HIDE and TERM_SHOW (the ConPTY strobe);
 *   - mode steps precede TERM_CONTENT;
 *   - TERM_HIDE precedes content, TERM_SHOW follows placement;
 *   - an inline plan's TERM_CONTENT is immediately preceded by TERM_CR
 *     when it carries bytes (row 0's column-0 return is the plan's,
 *     never the content's; an empty frame anchors nothing);
 *   - steady declarations emit nothing at all.
 *
 * The byte translation itself is guarded by the runtime's flush tests
 * (one delivery per paint, byte shapes) and the tmux e2e suite.
 */

#include "reconcile.h"

#include <nacre/dynamic_buffer.h>

#include <assert.h>
#include <stdio.h>
#include <string.h>

/* --- helpers ------------------------------------------------------- */

static int steps_with_kind(const TuiTermPlan *plan, TuiTermStepKind kind)
{
    int n = 0;
    for (int i = 0; i < plan->step_count; i++)
        if (plan->steps[i].kind == kind)
            n++;
    return n;
}

/* Index of the first step of `kind`, or -1. */
static int find_step(const TuiTermPlan *plan, TuiTermStepKind kind)
{
    for (int i = 0; i < plan->step_count; i++)
        if (plan->steps[i].kind == kind)
            return i;
    return -1;
}

static int step_a(const TuiTermPlan *plan, int idx)
{
    return plan->steps[idx].a;
}

/* A view with the given render mode and cursor; everything else off. */
static TuiView view_basic(DynamicBuffer *layer, TuiRenderMode mode,
                          int cur_row, int cur_col, int visible)
{
    TuiView v = tui_view_default(layer);
    v.render_mode = mode;
    v.cursor = visible ? tui_cursor_at(cur_row, cur_col)
                       : tui_cursor_hidden();
    return v;
}

/* Plan a frame and assert the universal invariants. Returns the plan
 * through `out`. */
static void plan_check(const TuiTermState *cur, const RuntimeFrame *frame,
                       TuiTermPlan *out)
{
    tui_term_plan(cur, frame, out);

    /* No plan carries both visibility edges — the hide/show pair a
     * splitting transport tears into a strobe. */
    assert(!(steps_with_kind(out, TERM_HIDE) &&
             steps_with_kind(out, TERM_SHOW)));

    /* Mode steps precede content; HIDE precedes content; SHOW follows
     * its placement; the title follows content. */
    int content = find_step(out, TERM_CONTENT);
    assert(content >= 0);
    for (int i = 0; i < out->step_count; i++) {
        TuiTermStepKind k = out->steps[i].kind;
        if (k == TERM_ALT || k == TERM_MOUSE || k == TERM_KBD ||
            k == TERM_PASTE || k == TERM_CLIP_EVENTS || k == TERM_HIDE ||
            k == TERM_PROBE_QUERY)
            assert(i < content);
        if (k == TERM_SHOW) {
            int place = find_step(out, TERM_PLACE_INLINE);
            if (place < 0)
                place = find_step(out, TERM_PLACE_ABS);
            assert(place >= 0 && i > place);
        }
        if (k == TERM_TITLE)
            assert(i > content);
    }

    /* The inline anchor: row 0's column-0 return is a runtime step,
     * never the content's bytes. A frame with no content anchors
     * nothing — an empty frame has nothing to land, and the commit
     * seam owns the screen; alt frames position rows inside their
     * content or absolutely after it. */
    if (frame->view.render_mode == TUI_RENDER_INLINE &&
        frame->content_len > 0)
        assert(content > 0 && out->steps[content - 1].kind == TERM_CR);
}

/* --- cursor visibility edges ---------------------------------------- */

/* Steady visible: no visibility byte at all, post says visible. */
static void test_visibility_steady_inline(void)
{
    DynamicBuffer *layer = dynamic_buffer_create(64);
    dynamic_buffer_append_str(layer, "hi\r\n");

    TuiTermState cur = { 0 };
    cur.cur_cursor_visible = 1;

    RuntimeFrame f = { 0 };
    f.view = view_basic(layer, TUI_RENDER_INLINE, 1, 3, 1);
    f.content = dynamic_buffer_data(layer);
    f.content_len = dynamic_buffer_len(layer);
    f.term_width = 80;
    f.term_height = 24;

    TuiTermPlan plan;
    plan_check(&cur, &f, &plan);
    assert(steps_with_kind(&plan, TERM_HIDE) == 0);
    assert(steps_with_kind(&plan, TERM_SHOW) == 0);
    assert(plan.post.cur_cursor_visible == 1);

    dynamic_buffer_destroy(layer);
}

/* Steady hidden: also nothing. */
static void test_visibility_steady_hidden(void)
{
    DynamicBuffer *layer = dynamic_buffer_create(64);
    dynamic_buffer_append_str(layer, "hi\r\n");

    TuiTermState cur = { 0 };
    cur.cur_cursor_visible = 0;

    RuntimeFrame f = { 0 };
    f.view = view_basic(layer, TUI_RENDER_INLINE, 0, 0, 0);
    f.content = dynamic_buffer_data(layer);
    f.content_len = dynamic_buffer_len(layer);
    f.term_width = 80;
    f.term_height = 24;

    TuiTermPlan plan;
    plan_check(&cur, &f, &plan);
    assert(steps_with_kind(&plan, TERM_HIDE) == 0);
    assert(steps_with_kind(&plan, TERM_SHOW) == 0);
    assert(plan.post.cur_cursor_visible == 0);

    dynamic_buffer_destroy(layer);
}

/* A frame that ends hidden hides BEFORE the content moves the caret. */
static void test_visibility_hide_before_content(void)
{
    DynamicBuffer *layer = dynamic_buffer_create(64);
    dynamic_buffer_append_str(layer, "hi\r\n");

    TuiTermState cur = { 0 };
    cur.cur_cursor_visible = 1;

    RuntimeFrame f = { 0 };
    f.view = view_basic(layer, TUI_RENDER_INLINE, 0, 0, 0);
    f.content = dynamic_buffer_data(layer);
    f.content_len = dynamic_buffer_len(layer);
    f.term_width = 80;
    f.term_height = 24;

    TuiTermPlan plan;
    plan_check(&cur, &f, &plan);
    assert(steps_with_kind(&plan, TERM_HIDE) == 1);
    assert(find_step(&plan, TERM_HIDE) < find_step(&plan, TERM_CONTENT));
    assert(steps_with_kind(&plan, TERM_SHOW) == 0);
    assert(plan.post.cur_cursor_visible == 0);

    dynamic_buffer_destroy(layer);
}

/* A frame that ends visible shows AFTER its placement (never before
 * content, where the caret is still moving). */
static void test_visibility_show_after_place(void)
{
    DynamicBuffer *layer = dynamic_buffer_create(64);
    dynamic_buffer_append_str(layer, "one\r\ntwo\r\n");

    TuiTermState cur = { 0 };
    cur.cur_cursor_visible = 0;

    RuntimeFrame f = { 0 };
    f.view = view_basic(layer, TUI_RENDER_INLINE, 2, 2, 1);
    f.content = dynamic_buffer_data(layer);
    f.content_len = dynamic_buffer_len(layer);
    f.term_width = 80;
    f.term_height = 24;

    TuiTermPlan plan;
    plan_check(&cur, &f, &plan);
    assert(steps_with_kind(&plan, TERM_SHOW) == 1);
    assert(find_step(&plan, TERM_SHOW) > find_step(&plan, TERM_PLACE_INLINE));
    assert(plan.post.cur_cursor_visible == 1);

    dynamic_buffer_destroy(layer);
}

/* --- mode diffs ------------------------------------------------------ */

/* Steady alt declarations: no transition steps at all. */
static void test_mode_steady_alt(void)
{
    DynamicBuffer *layer = dynamic_buffer_create(64);
    dynamic_buffer_append_str(layer, "x");

    TuiTermState cur = { 0 };
    cur.in_alt_screen = 1;
    cur.in_inline_mode = 1; /* stale from an earlier inline frame */
    cur.cur_mouse_mode = TUI_MOUSE_MODE_CELL_MOTION;
    cur.cur_kbd_enhancements = TUI_KBD_KITTY;
    cur.cur_bracketed_paste = 1;
    cur.cur_cursor_visible = 1;

    TuiView v = view_basic(layer, TUI_RENDER_ALT_SCREEN, 1, 1, 1);
    v.mouse_mode = TUI_MOUSE_MODE_CELL_MOTION;
    v.kbd_enhancements = TUI_KBD_KITTY;
    v.bracketed_paste = 1;

    RuntimeFrame f = { 0 };
    f.view = v;
    f.content = dynamic_buffer_data(layer);
    f.content_len = dynamic_buffer_len(layer);
    f.term_width = 80;
    f.term_height = 24;

    TuiTermPlan plan;
    plan_check(&cur, &f, &plan);
    assert(steps_with_kind(&plan, TERM_ALT) == 0);
    assert(steps_with_kind(&plan, TERM_MOUSE) == 0);
    assert(steps_with_kind(&plan, TERM_KBD) == 0);
    assert(steps_with_kind(&plan, TERM_PASTE) == 0);
    assert(plan.post.in_alt_screen == 1);
    assert(plan.post.cur_mouse_mode == TUI_MOUSE_MODE_CELL_MOTION);
    /* the mode flag is recomputed by every frame, never inherited */
    assert(plan.post.in_inline_mode == 0);

    dynamic_buffer_destroy(layer);
}

/* Entering the alt screen: the swap precedes content, and it forces
 * the frame's end-state visibility byte even though the previous frame
 * already ended visible (a swap restores a visibility nacre never set).
 * A frame that ends hidden across a swap leaves post at -1: the new
 * buffer's visibility is unknown until the next frame. */
static void test_alt_swap_forces_visibility(void)
{
    DynamicBuffer *layer = dynamic_buffer_create(64);
    dynamic_buffer_append_str(layer, "x");

    TuiTermState cur = { 0 };
    cur.cur_cursor_visible = 1;

    TuiView v = view_basic(layer, TUI_RENDER_ALT_SCREEN, 1, 1, 1);

    RuntimeFrame f = { 0 };
    f.view = v;
    f.content = dynamic_buffer_data(layer);
    f.content_len = dynamic_buffer_len(layer);
    f.term_width = 80;
    f.term_height = 24;

    TuiTermPlan plan;
    plan_check(&cur, &f, &plan);
    assert(steps_with_kind(&plan, TERM_ALT) == 1);
    assert(plan.steps[find_step(&plan, TERM_ALT)].a == 1);
    assert(find_step(&plan, TERM_ALT) < find_step(&plan, TERM_CONTENT));
    /* swap + ends visible: the SHOW is forced */
    assert(steps_with_kind(&plan, TERM_SHOW) == 1);
    assert(plan.post.cur_cursor_visible == 1);
    assert(plan.post.in_alt_screen == 1);

    /* Same swap, frame ends hidden: the HIDE went out before the swap,
     * and post stays -1 (unknown in the new buffer). */
    TuiTermState cur2 = cur;
    RuntimeFrame f2 = f;
    f2.view = view_basic(layer, TUI_RENDER_ALT_SCREEN, 0, 0, 0);

    TuiTermPlan plan2;
    plan_check(&cur2, &f2, &plan2);
    assert(steps_with_kind(&plan2, TERM_HIDE) == 1);
    assert(steps_with_kind(&plan2, TERM_SHOW) == 0);
    assert(plan2.post.cur_cursor_visible == -1);

    dynamic_buffer_destroy(layer);
}

/* An inline frame while the terminal is in the alt buffer EXITS it:
 * render_mode owns the screen, and the exit is a buffer swap with the
 * swap's visibility semantics (end-visible forces the SHOW). */
static void test_inline_exits_alt(void)
{
    DynamicBuffer *layer = dynamic_buffer_create(64);
    dynamic_buffer_append_str(layer, "x");

    TuiTermState cur = { 0 };
    cur.in_alt_screen = 1;
    cur.cur_cursor_visible = 1;

    RuntimeFrame f = { 0 };
    f.view = view_basic(layer, TUI_RENDER_INLINE, 1, 1, 1);
    f.content = dynamic_buffer_data(layer);
    f.content_len = dynamic_buffer_len(layer);
    f.term_width = 80;
    f.term_height = 24;

    TuiTermPlan plan;
    plan_check(&cur, &f, &plan);
    assert(steps_with_kind(&plan, TERM_ALT) == 1);
    assert(plan.steps[find_step(&plan, TERM_ALT)].a == 0);
    assert(find_step(&plan, TERM_ALT) < find_step(&plan, TERM_CONTENT));
    assert(plan.post.in_alt_screen == 0);
    assert(plan.post.in_inline_mode == 1);
    /* the swap forces the end-state byte even though the previous
     * frame already ended visible */
    assert(steps_with_kind(&plan, TERM_SHOW) == 1);

    dynamic_buffer_destroy(layer);
}

/* Keyboard diff: one TERM_KBD carrying the declared mask; the executor
 * pops whatever was pushed (it reads the still-unapplied state). */
static void test_kbd_diff_inline(void)
{
    DynamicBuffer *layer = dynamic_buffer_create(64);
    dynamic_buffer_append_str(layer, "> ");

    TuiTermState cur = { 0 };
    cur.cur_kbd_enhancements = TUI_KBD_NONE;

    TuiView v = view_basic(layer, TUI_RENDER_INLINE, 1, 3, 1);
    v.kbd_enhancements = TUI_KBD_KITTY_ALL_KEYS | TUI_KBD_KITTY_TEXT;
    v.bracketed_paste = 1;

    RuntimeFrame f = { 0 };
    f.view = v;
    f.content = dynamic_buffer_data(layer);
    f.content_len = dynamic_buffer_len(layer);
    f.term_width = 80;
    f.term_height = 24;

    TuiTermPlan plan;
    plan_check(&cur, &f, &plan);
    assert(steps_with_kind(&plan, TERM_KBD) == 1);
    assert(plan.steps[find_step(&plan, TERM_KBD)].a ==
           (int)(TUI_KBD_KITTY_ALL_KEYS | TUI_KBD_KITTY_TEXT));
    assert(find_step(&plan, TERM_KBD) < find_step(&plan, TERM_CONTENT));
    assert(steps_with_kind(&plan, TERM_PASTE) == 1);
    assert(plan.post.cur_kbd_enhancements ==
           (TUI_KBD_KITTY_ALL_KEYS | TUI_KBD_KITTY_TEXT));
    assert(plan.post.cur_bracketed_paste == 1);

    dynamic_buffer_destroy(layer);
}

/* Clipboard paste events: the same mode-diff shape as bracketed paste,
 * in both screen-buffer plans: the on step precedes content; a steady
 * declaration emits nothing; turning it off plans the off step. */
static void test_clip_events_diff(void)
{
    DynamicBuffer *layer = dynamic_buffer_create(64);
    dynamic_buffer_append_str(layer, "x\r\n");

    static const TuiRenderMode modes[] = { TUI_RENDER_INLINE,
                                           TUI_RENDER_ALT_SCREEN };
    for (size_t m = 0; m < sizeof(modes) / sizeof(modes[0]); m++) {
        TuiTermState cur = { 0 };
        cur.cur_cursor_visible = 1;

        RuntimeFrame f = { 0 };
        f.view = view_basic(layer, modes[m], 1, 1, 1);
        f.view.clipboard_events = 1;
        f.content = dynamic_buffer_data(layer);
        f.content_len = dynamic_buffer_len(layer);
        f.term_width = 80;
        f.term_height = 24;

        TuiTermPlan plan;
        plan_check(&cur, &f, &plan);
        assert(steps_with_kind(&plan, TERM_CLIP_EVENTS) == 1);
        int idx = find_step(&plan, TERM_CLIP_EVENTS);
        assert(step_a(&plan, idx) == 1);
        assert(idx < find_step(&plan, TERM_CONTENT));
        assert(plan.post.cur_clipboard_events == 1);

        /* Steady: no transition. */
        TuiTermState on = cur;
        on.cur_clipboard_events = 1;
        plan_check(&on, &f, &plan);
        assert(steps_with_kind(&plan, TERM_CLIP_EVENTS) == 0);
        assert(plan.post.cur_clipboard_events == 1);

        /* Turning it off plans the off step. */
        f.view.clipboard_events = 0;
        plan_check(&on, &f, &plan);
        assert(steps_with_kind(&plan, TERM_CLIP_EVENTS) == 1);
        idx = find_step(&plan, TERM_CLIP_EVENTS);
        assert(step_a(&plan, idx) == 0);
        assert(idx < find_step(&plan, TERM_CONTENT));
        assert(plan.post.cur_clipboard_events == 0);
    }

    dynamic_buffer_destroy(layer);
}

/* --- inline geometry ------------------------------------------------- */

/* Shrinking frame: the surplus rows are wiped below the new content
 * (TERM_WIPE_STALE), and post records the new extent. */
static void test_inline_shrink_wipes_stale(void)
{
    DynamicBuffer *layer = dynamic_buffer_create(64);
    dynamic_buffer_append_str(layer, "a\r\nb\r\nc");

    TuiTermState cur = { 0 };
    cur.inline_lines_rendered = 10;
    cur.inline_cursor_row = 0;
    cur.cur_cursor_visible = 1;

    RuntimeFrame f = { 0 };
    f.view = view_basic(layer, TUI_RENDER_INLINE, 2, 1, 1);
    f.content = dynamic_buffer_data(layer);
    f.content_len = dynamic_buffer_len(layer);
    f.term_width = 80;
    f.term_height = 24;

    TuiTermPlan plan;
    plan_check(&cur, &f, &plan);
    assert(steps_with_kind(&plan, TERM_WIPE_STALE) == 1);
    assert(step_a(&plan, find_step(&plan, TERM_WIPE_STALE)) == 7);
    /* no cursor-up: the previous frame's cursor was on row 0 */
    assert(steps_with_kind(&plan, TERM_UP) == 0);
    assert(plan.post.inline_lines_rendered == 3);
    assert(plan.post.inline_cursor_row == 1);

    dynamic_buffer_destroy(layer);
}

/* Screen clamp: the previous frame's cursor sat below the new screen
 * top, so the cursor-up clamps and the erase starts from the clamped
 * row down (TERM_CR + TERM_ED), and the stale wipe is skipped. */
static void test_inline_screen_clamp(void)
{
    DynamicBuffer *layer = dynamic_buffer_create(64);
    dynamic_buffer_append_str(layer, "one\r\ntwo");

    TuiTermState cur = { 0 };
    cur.inline_lines_rendered = 30;
    cur.inline_cursor_row = 30;
    cur.cur_cursor_visible = 1;

    RuntimeFrame f = { 0 };
    f.view = view_basic(layer, TUI_RENDER_INLINE, 1, 1, 1);
    f.content = dynamic_buffer_data(layer);
    f.content_len = dynamic_buffer_len(layer);
    f.term_width = 80;
    f.term_height = 24;

    TuiTermPlan plan;
    plan_check(&cur, &f, &plan);
    assert(steps_with_kind(&plan, TERM_UP) == 1);
    assert(step_a(&plan, find_step(&plan, TERM_UP)) == 23);
    /* Two CRs: the clamp path's own (it positions the ED's row erase at
     * column 0) and the anchor before the content — idempotent there,
     * column 0 twice leaves nothing to observe. */
    assert(steps_with_kind(&plan, TERM_CR) == 2);
    assert(steps_with_kind(&plan, TERM_ED) == 1);
    assert(find_step(&plan, TERM_CR) < find_step(&plan, TERM_ED));
    assert(find_step(&plan, TERM_ED) < find_step(&plan, TERM_CONTENT));
    /* prev_lines was zeroed by the clamp path: no stale wipe */
    assert(steps_with_kind(&plan, TERM_WIPE_STALE) == 0);

    dynamic_buffer_destroy(layer);
}

/* A width change with a recorded frame: the reflow walk decides the
 * erase. "abc" painted at width 10 re-wraps to 2 physical rows at
 * width 2; with the cursor on logical row 0 the plan is
 * WIPE_ROWS(2), UP(1), then the anchor CR before the content —
 * WIPE_ROWS already ends at column 0, so the reflow path's own CR
 * is folded into the anchor. */
static void test_inline_reflow_erase(void)
{
    DynamicBuffer *frame_bytes = dynamic_buffer_create(16);
    dynamic_buffer_append_str(frame_bytes, "abc");
    DynamicBuffer *layer = dynamic_buffer_create(64);
    dynamic_buffer_append_str(layer, "x");

    TuiTermState cur = { 0 };
    cur.inline_last_frame = frame_bytes;
    cur.inline_last_width = 10;
    cur.inline_cursor_row = 0;
    cur.inline_last_cursor_col = 1;
    cur.cur_cursor_visible = 1;

    RuntimeFrame f = { 0 };
    f.view = view_basic(layer, TUI_RENDER_INLINE, 1, 1, 1);
    f.content = dynamic_buffer_data(layer);
    f.content_len = dynamic_buffer_len(layer);
    f.term_width = 2; /* the change */
    f.term_height = 24;

    TuiTermPlan plan;
    plan_check(&cur, &f, &plan);
    assert(steps_with_kind(&plan, TERM_WIPE_ROWS) == 1);
    assert(step_a(&plan, find_step(&plan, TERM_WIPE_ROWS)) == 2);
    assert(steps_with_kind(&plan, TERM_UP) == 1);
    assert(step_a(&plan, find_step(&plan, TERM_UP)) == 1);
    assert(find_step(&plan, TERM_WIPE_ROWS) < find_step(&plan, TERM_UP));
    assert(find_step(&plan, TERM_UP) < find_step(&plan, TERM_CR));
    /* the one CR is the anchor (the reflow path's own is folded in) */
    assert(steps_with_kind(&plan, TERM_CR) == 1);
    assert(steps_with_kind(&plan, TERM_WIPE_STALE) == 0);
    assert(plan.record_frame == 1);
    assert(plan.post.inline_last_width == 2);

    dynamic_buffer_destroy(frame_bytes);
    dynamic_buffer_destroy(layer);
}

/* Same width: no reflow erase, the plain cursor-up path runs. */
static void test_inline_no_reflow_same_width(void)
{
    DynamicBuffer *frame_bytes = dynamic_buffer_create(16);
    dynamic_buffer_append_str(frame_bytes, "abc");
    DynamicBuffer *layer = dynamic_buffer_create(64);
    dynamic_buffer_append_str(layer, "x");

    TuiTermState cur = { 0 };
    cur.inline_last_frame = frame_bytes;
    cur.inline_last_width = 80;
    cur.inline_cursor_row = 1;
    cur.cur_cursor_visible = 1;

    RuntimeFrame f = { 0 };
    f.view = view_basic(layer, TUI_RENDER_INLINE, 1, 1, 1);
    f.content = dynamic_buffer_data(layer);
    f.content_len = dynamic_buffer_len(layer);
    f.term_width = 80;
    f.term_height = 24;

    TuiTermPlan plan;
    plan_check(&cur, &f, &plan);
    assert(steps_with_kind(&plan, TERM_WIPE_ROWS) == 0);
    assert(steps_with_kind(&plan, TERM_UP) == 1);
    assert(step_a(&plan, find_step(&plan, TERM_UP)) == 1);

    dynamic_buffer_destroy(frame_bytes);
    dynamic_buffer_destroy(layer);
}

/* The reflow extent helper: cells per logical line at the new width,
 * wide clusters included, clamped to the screen. */
static void test_reflow_extent(void)
{
    int total = -1;

    /* one logical line, 3 cells, new width 2 -> 2 physical rows */
    assert(tui_inline_reflow_extent("abc", 3, 2, 0, 1, 24, &total) == 0);
    assert(total == 2);

    /* cursor on the second logical row of two */
    assert(tui_inline_reflow_extent("ab\ncd", 5, 2, 1, 1, 24, &total) == 1);
    assert(total == 2);

    /* a wide cluster ("⚡" = 2 cells) spans a row by itself at width 2 */
    assert(tui_inline_reflow_extent("\xe2\x9a\xa1", 3, 2, 0, 1, 24,
                                    &total) == 0);
    assert(total == 1);

    /* a logical row's cursor column carries into its sub-row */
    assert(tui_inline_reflow_extent("abcdef", 6, 2, 0, 5, 24, &total) == 2);
    assert(total == 3);

    /* the screen clamp: 3 physical rows, cursor on the last, 2-row screen */
    assert(tui_inline_reflow_extent("ab\ncd\nef", 8, 2, 2, 1, 2, &total) == 1);
    assert(total == 2);
}

/* --- the inline templates, as data ----------------------------------- */

/* The steady template: a same-extent repaint of a 3-row frame is
 * exactly the cursor-up, the anchor CR, the content, and the cursor
 * placement — the shape every normal inline frame takes. The golden
 * the executor's byte translation has to keep faithful. */
static void test_inline_steady_template(void)
{
    DynamicBuffer *layer = dynamic_buffer_create(64);
    dynamic_buffer_append_str(layer, "one\r\ntwo\r\nthree");

    TuiTermState cur = { 0 };
    cur.inline_lines_rendered = 3;
    cur.inline_cursor_row = 2;
    cur.cur_cursor_visible = 1;

    RuntimeFrame f = { 0 };
    f.view = view_basic(layer, TUI_RENDER_INLINE, 1, 1, 1);
    f.content = dynamic_buffer_data(layer);
    f.content_len = dynamic_buffer_len(layer);
    f.term_width = 80;
    f.term_height = 24;

    TuiTermPlan plan;
    plan_check(&cur, &f, &plan);
    assert(plan.step_count == 4);
    assert(plan.steps[0].kind == TERM_UP && plan.steps[0].a == 2);
    assert(plan.steps[1].kind == TERM_CR);
    assert(plan.steps[2].kind == TERM_CONTENT);
    assert(plan.steps[3].kind == TERM_PLACE_INLINE);
    assert(plan.steps[3].a == 2 && plan.steps[3].b == 0);
    assert(steps_with_kind(&plan, TERM_SHOW) == 0);

    dynamic_buffer_destroy(layer);
}

/* The cold frame: no inline extent yet (the tracked state a fresh
 * runtime carries — visibility 1, nothing drawn), so there is no
 * cursor-up and no stale wipe: the anchor CR, the content, the
 * placement. This is the frame where the component's own leading \r
 * was most load-bearing — the startup cursor column is unknown. */
static void test_inline_cold_frame_template(void)
{
    DynamicBuffer *layer = dynamic_buffer_create(64);
    dynamic_buffer_append_str(layer, "hi");

    TuiTermState cur = { 0 };
    cur.cur_cursor_visible = 1;

    RuntimeFrame f = { 0 };
    f.view = view_basic(layer, TUI_RENDER_INLINE, 1, 3, 1);
    f.content = dynamic_buffer_data(layer);
    f.content_len = dynamic_buffer_len(layer);
    f.term_width = 80;
    f.term_height = 24;

    TuiTermPlan plan;
    plan_check(&cur, &f, &plan);
    assert(plan.step_count == 3);
    assert(plan.steps[0].kind == TERM_CR);
    assert(plan.steps[1].kind == TERM_CONTENT);
    assert(plan.steps[2].kind == TERM_PLACE_INLINE);
    assert(plan.steps[2].b == 2); /* forward to column 3 */
    assert(steps_with_kind(&plan, TERM_UP) == 0);
    assert(steps_with_kind(&plan, TERM_SHOW) == 0);

    dynamic_buffer_destroy(layer);
}

/* --- placement, title, probe ------------------------------------------ */

/* Inline placement arithmetic: up from the last content row to the
 * cursor's row, then CR + forward to its column. */
static void test_inline_placement(void)
{
    DynamicBuffer *layer = dynamic_buffer_create(64);
    dynamic_buffer_append_str(layer, "one\r\ntwo\r\nthree");

    TuiTermState cur = { 0 };
    cur.inline_lines_rendered = 3;
    cur.inline_cursor_row = 2;
    cur.cur_cursor_visible = 1;

    RuntimeFrame f = { 0 };
    f.view = view_basic(layer, TUI_RENDER_INLINE, 1, 5, 1);
    f.content = dynamic_buffer_data(layer);
    f.content_len = dynamic_buffer_len(layer);
    f.term_width = 80;
    f.term_height = 24;

    TuiTermPlan plan;
    plan_check(&cur, &f, &plan);
    int place = find_step(&plan, TERM_PLACE_INLINE);
    assert(place >= 0);
    assert(plan.steps[place].a == 2); /* up 2 from the last row */
    assert(plan.steps[place].b == 4); /* forward to column 5 */
    assert(plan.post.inline_cursor_row == 0);
    assert(plan.post.inline_last_cursor_col == 5);
    assert(plan.record_frame == 1);

    dynamic_buffer_destroy(layer);
}

/* Alt placement is absolute. */
static void test_alt_placement_abs(void)
{
    DynamicBuffer *layer = dynamic_buffer_create(64);
    dynamic_buffer_append_str(layer, "x");

    TuiTermState cur = { 0 };
    cur.in_alt_screen = 1;
    cur.cur_cursor_visible = 1;

    RuntimeFrame f = { 0 };
    f.view = view_basic(layer, TUI_RENDER_ALT_SCREEN, 12, 34, 1);
    f.content = dynamic_buffer_data(layer);
    f.content_len = dynamic_buffer_len(layer);
    f.term_width = 80;
    f.term_height = 24;

    TuiTermPlan plan;
    plan_check(&cur, &f, &plan);
    int place = find_step(&plan, TERM_PLACE_ABS);
    assert(place >= 0);
    assert(plan.steps[place].a == 12 && plan.steps[place].b == 34);
    assert(find_step(&plan, TERM_PLACE_ABS) == plan.step_count - 1);

    dynamic_buffer_destroy(layer);
}

/* The title follows the content; its payload rides the plan. */
static void test_alt_title_after_content(void)
{
    DynamicBuffer *layer = dynamic_buffer_create(64);
    dynamic_buffer_append_str(layer, "x");

    TuiTermState cur = { 0 };
    cur.in_alt_screen = 1;
    cur.cur_cursor_visible = 1;

    TuiView v = view_basic(layer, TUI_RENDER_ALT_SCREEN, 1, 1, 1);
    v.window_title = "nacre test";

    RuntimeFrame f = { 0 };
    f.view = v;
    f.content = dynamic_buffer_data(layer);
    f.content_len = dynamic_buffer_len(layer);
    f.term_width = 80;
    f.term_height = 24;

    TuiTermPlan plan;
    plan_check(&cur, &f, &plan);
    int title = find_step(&plan, TERM_TITLE);
    assert(title > find_step(&plan, TERM_CONTENT));
    assert(strcmp(plan.title, "nacre test") == 0);

    dynamic_buffer_destroy(layer);
}

/* Same for an inline frame: the title is mode-independent. */
static void test_inline_title_after_content(void)
{
    DynamicBuffer *layer = dynamic_buffer_create(64);
    dynamic_buffer_append_str(layer, "x");

    TuiTermState cur = { 0 };
    cur.cur_cursor_visible = 1;

    TuiView v = view_basic(layer, TUI_RENDER_INLINE, 1, 1, 1);
    v.window_title = "inline title";

    RuntimeFrame f = { 0 };
    f.view = v;
    f.content = dynamic_buffer_data(layer);
    f.content_len = dynamic_buffer_len(layer);
    f.term_width = 80;
    f.term_height = 24;

    TuiTermPlan plan;
    plan_check(&cur, &f, &plan);
    int title = find_step(&plan, TERM_TITLE);
    assert(title > find_step(&plan, TERM_CONTENT));
    assert(find_step(&plan, TERM_CONTENT) < title);
    assert(strcmp(plan.title, "inline title") == 0);

    dynamic_buffer_destroy(layer);
}

/* The probe query precedes everything, including the visibility edge. */
static void test_probe_query_first(void)
{
    DynamicBuffer *layer = dynamic_buffer_create(64);
    dynamic_buffer_append_str(layer, "x");

    TuiTermState cur = { 0 };
    cur.cur_cursor_visible = 1;

    RuntimeFrame f = { 0 };
    f.view = view_basic(layer, TUI_RENDER_INLINE, 1, 1, 1);
    f.content = dynamic_buffer_data(layer);
    f.content_len = dynamic_buffer_len(layer);
    f.term_width = 80;
    f.term_height = 24;
    f.probe_query = 1;

    TuiTermPlan plan;
    plan_check(&cur, &f, &plan);
    assert(plan.steps[0].kind == TERM_PROBE_QUERY);

    dynamic_buffer_destroy(layer);
}

/* --- post-state totality ---------------------------------------------- */

/* post keeps every field the frame does not answer; the planner writes
 * a FULL state, never a delta. Poison the tracked state and check the
 * unowned fields survive into post. */
static void test_post_is_total(void)
{
    DynamicBuffer *layer = dynamic_buffer_create(64);
    dynamic_buffer_append_str(layer, "x");

    TuiTermState cur;
    memset(&cur, 0xAA, sizeof(cur));
    /* only the fields the walk needs are sane */
    cur.cur_cursor_visible = 1;
    cur.inline_last_frame = NULL;
    cur.inline_last_width = 0;
    cur.inline_lines_rendered = 0;
    cur.inline_cursor_row = 0;
    cur.in_alt_screen = 0;
    cur.cur_mouse_mode = TUI_MOUSE_MODE_NONE;
    cur.cur_kbd_enhancements = TUI_KBD_NONE;
    cur.cur_bracketed_paste = 0;
    cur.cur_clipboard_events = 0;
    cur.inline_partial_open = 0x51;
    cur.inline_partial_cols = 0x52;

    RuntimeFrame f = { 0 };
    f.view = view_basic(layer, TUI_RENDER_INLINE, 1, 1, 1);
    f.view.kbd_enhancements = TUI_KBD_NONE;
    f.content = dynamic_buffer_data(layer);
    f.content_len = dynamic_buffer_len(layer);
    f.term_width = 80;
    f.term_height = 24;

    TuiTermPlan plan;
    plan_check(&cur, &f, &plan);
    /* unowned by the frame: carried through untouched */
    assert(plan.post.inline_partial_open == 0x51);
    assert(plan.post.inline_partial_cols == 0x52);
    /* owned by the frame: recomputed */
    assert(plan.post.in_inline_mode == 1);
    assert(plan.post.inline_lines_rendered == 1);

    dynamic_buffer_destroy(layer);
}

/* The largest template (probe + keyboard + paste + reflow + stale wipe
 * + placement + show) fits the fixed plan array. */
static void test_plan_capacity(void)
{
    DynamicBuffer *frame_bytes = dynamic_buffer_create(64);
    dynamic_buffer_append_str(frame_bytes, "abcdef");
    DynamicBuffer *layer = dynamic_buffer_create(64);
    dynamic_buffer_append_str(layer, "x");

    TuiTermState cur = { 0 };
    cur.inline_last_frame = frame_bytes;
    cur.inline_last_width = 80;
    cur.inline_cursor_row = 5;
    cur.inline_lines_rendered = 10;
    cur.cur_cursor_visible = 0;
    cur.cur_kbd_enhancements = TUI_KBD_NONE;
    cur.cur_bracketed_paste = 0;

    TuiView v = view_basic(layer, TUI_RENDER_INLINE, 1, 2, 1);
    v.kbd_enhancements = TUI_KBD_KITTY;
    v.bracketed_paste = 1;

    RuntimeFrame f = { 0 };
    f.view = v;
    f.content = dynamic_buffer_data(layer);
    f.content_len = dynamic_buffer_len(layer);
    f.term_width = 2; /* reflow */
    f.term_height = 24;
    f.probe_query = 1;

    TuiTermPlan plan;
    plan_check(&cur, &f, &plan);
    assert(plan.step_count > 0);
    assert(plan.step_count < TUI_TERM_PLAN_MAX);

    dynamic_buffer_destroy(frame_bytes);
    dynamic_buffer_destroy(layer);
}

/* Empty content: no lines, the cursor row is -1 (the paint's own
 * convention for "nothing drawn yet") — and no anchor: a frame with
 * nothing to land emits nothing of its own (the commit seam owns the
 * screen in this state). */
static void test_inline_empty_content(void)
{
    DynamicBuffer *layer = dynamic_buffer_create(64);

    TuiTermState cur = { 0 };
    cur.cur_cursor_visible = 0;

    RuntimeFrame f = { 0 };
    f.view = view_basic(layer, TUI_RENDER_INLINE, 0, 0, 0);
    f.content = dynamic_buffer_data(layer);
    f.content_len = dynamic_buffer_len(layer);
    f.term_width = 80;
    f.term_height = 24;

    TuiTermPlan plan;
    plan_check(&cur, &f, &plan);
    assert(plan.post.inline_lines_rendered == 0);
    assert(plan.post.inline_cursor_row == -1);
    assert(plan.record_frame == 1);
    assert(steps_with_kind(&plan, TERM_CR) == 0);

    dynamic_buffer_destroy(layer);
}

int main(void)
{
    test_visibility_steady_inline();
    test_visibility_steady_hidden();
    test_visibility_hide_before_content();
    test_visibility_show_after_place();
    test_mode_steady_alt();
    test_alt_swap_forces_visibility();
    test_inline_exits_alt();
    test_kbd_diff_inline();
    test_clip_events_diff();
    test_inline_shrink_wipes_stale();
    test_inline_screen_clamp();
    test_inline_reflow_erase();
    test_inline_no_reflow_same_width();
    test_reflow_extent();
    test_inline_steady_template();
    test_inline_cold_frame_template();
    test_inline_placement();
    test_alt_placement_abs();
    test_alt_title_after_content();
    test_inline_title_after_content();
    test_probe_query_first();
    test_post_is_total();
    test_plan_capacity();
    test_inline_empty_content();
    printf("test_reconcile: all %d cases passed\n", 24);
    return 0;
}
