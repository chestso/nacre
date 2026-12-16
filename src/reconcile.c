/* reconcile.c - the frame planner (see reconcile.h)
 *
 * This file is the pure half of the flush: tui_term_plan() turns the
 * tracked terminal state plus one reconciled frame into an ordered list
 * of transitions plus the state the terminal will have afterwards. The
 * translation is a faithful transcription of the emission logic the
 * paint used to run inline (mode diffs, the inline row arithmetic, the
 * reflow walk, the cursor-visibility edges) — the bytes the executor
 * produces are the bytes the paint produced. Deliberate behavior
 * changes are NOT made here; each gets its own commit and its own
 * regression note: the inline branch does not answer the alt-screen or
 * mouse declarations (faithful to the old paint), and the alt branch
 * does not clear in_inline_mode — the state consolidation makes those
 * fixable in one line later, with the plan's tests already in place
 * to pin them.
 */

#include "reconcile.h"

#include <nacre/unicode.h>

#include <assert.h>
#include <string.h>

/* Append a step. Bounded by construction (see TUI_TERM_PLAN_MAX); a full
 * plan is a planner bug and asserts rather than truncating. */
static void plan_push(TuiTermPlan *plan, TuiTermStepKind kind, int a, int b)
{
    assert(plan->step_count < TUI_TERM_PLAN_MAX);
    if (plan->step_count >= TUI_TERM_PLAN_MAX)
        return;
    plan->steps[plan->step_count].kind = kind;
    plan->steps[plan->step_count].a = a;
    plan->steps[plan->step_count].b = b;
    plan->step_count++;
}

/* Visual rows this frame's content spans: newline count plus the first
 * line; empty content spans nothing. Same count the old paint took. */
static int content_line_count(const char *data, size_t len)
{
    if (!data || len == 0)
        return 0;
    int lines = 0;
    for (size_t i = 0; i < len; i++)
        if (data[i] == '\n')
            lines++;
    return lines + 1;
}

int tui_inline_reflow_extent(const char *bytes, size_t len, int new_width,
                             int cursor_row, int cursor_col, int screen_rows,
                             int *phys_total)
{
    int w = new_width > 1 ? new_width : 80;

    /* Walk the frame's logical lines (one visual row per stored line):
     * sum each line's reflowed physical rows, and the physical row the
     * cursor sits on (lines above it, plus its sub-row once its own
     * line re-wraps). */
    int phys_before_cursor = 0, phys_total_ = 0;
    int rownum = 0;
    size_t start = 0;
    for (size_t i = 0; i <= len; i++) {
        if (i == len || bytes[i] == '\n') {
            int cells = (int)tui_utf8_display_width_ansi(bytes + start,
                                                         i - start);
            int rows = cells <= 0 ? 1 : (cells + w - 1) / w;
            if (rownum < cursor_row)
                phys_before_cursor += rows;
            phys_total_ += rows;
            rownum++;
            start = i + 1;
        }
    }

    int phys_cursor = phys_before_cursor +
                      (cursor_col > 1 ? (cursor_col - 1) / w : 0);
    if (phys_cursor > phys_total_ - 1)
        phys_cursor = phys_total_ - 1;

    /* Same screen clamp as the non-reflow path: a frame taller than the
     * terminal has already lost its top rows to scrollback, so neither
     * the cursor-up nor the row-by-row erase may address rows that are
     * no longer there. */
    if (screen_rows > 0) {
        if (phys_cursor > screen_rows - 1)
            phys_cursor = screen_rows - 1;
        if (phys_total_ > screen_rows)
            phys_total_ = screen_rows;
    }

    if (phys_total)
        *phys_total = phys_total_;
    return phys_cursor;
}

/* --- The two screen-buffer branches --------------------------------- */

/* Inline mode: the PRIMARY buffer (an inline frame while the terminal
 * is in the alt buffer exits it — render_mode owns the screen). No
 * mouse; the keyboard protocol is independent of the screen buffer, so
 * it is answered here (an inline app is exactly the shape that wants
 * Shift+Enter and an unambiguous Esc). */
static void plan_inline(const TuiTermState *cur, const RuntimeFrame *frame,
                        TuiTermPlan *plan)
{
    TuiTermState *post = &plan->post;
    const TuiView *v = &frame->view;

    /* An inline frame owns the primary buffer. The exit is a buffer
     * swap, so the frame's end-state visibility byte is forced, and
     * post's visibility is unknown in the new buffer when the frame
     * ends hidden (the swap semantics of plan_alt, mirrored). */
    int swapped = 0;
    if (cur->in_alt_screen) {
        plan_push(plan, TERM_ALT, 0, 0);
        post->in_alt_screen = 0;
        swapped = 1;
    }

    post->in_inline_mode = 1;

    if (v->kbd_enhancements != cur->cur_kbd_enhancements) {
        plan_push(plan, TERM_KBD, (int)v->kbd_enhancements, 0);
        post->cur_kbd_enhancements = v->kbd_enhancements;
    }
    if (v->bracketed_paste != cur->cur_bracketed_paste) {
        plan_push(plan, TERM_PASTE, v->bracketed_paste ? 1 : 0, 0);
        post->cur_bracketed_paste = v->bracketed_paste;
    }
    if (v->clipboard_events != cur->cur_clipboard_events) {
        plan_push(plan, TERM_CLIP_EVENTS, v->clipboard_events ? 1 : 0, 0);
        post->cur_clipboard_events = v->clipboard_events;
    }

    int prev_lines = cur->inline_lines_rendered;
    int prev_cursor_row = cur->inline_cursor_row;

    /* A terminal WIDTH change since the last inline paint reflowed the
     * old frame's drawn lines (kitty/portty rewrap; xterm does not), so
     * its physical extent no longer matches the recorded row count.
     * Erase it reflow-aware first and treat it as fully consumed —
     * otherwise the cursor-up lands inside the reflowed frame and its
     * top rows are stranded (the duplicated status line). The old
     * frame's extent comes from its recorded bytes, not the stale row
     * count; the erase ends on the frame's top row — the anchor CR
     * before the content owns column 0. */
    int reflow = frame->term_width != cur->inline_last_width &&
                 cur->inline_last_frame != NULL &&
                 dynamic_buffer_len(cur->inline_last_frame) > 0;
    if (reflow) {
        prev_lines = 0;
        int phys_total = 0;
        int phys_cursor =
            tui_inline_reflow_extent(dynamic_buffer_data(cur->inline_last_frame),
                                     dynamic_buffer_len(cur->inline_last_frame),
                                     frame->term_width, cur->inline_cursor_row,
                                     cur->inline_last_cursor_col,
                                     frame->term_height, &phys_total);
        if (phys_total > 0) {
            if (phys_cursor > 0)
                plan_push(plan, TERM_UP, phys_cursor, 0);
            plan_push(plan, TERM_WIPE_ROWS, phys_total, 0);
            if (phys_total > 1)
                plan_push(plan, TERM_UP, phys_total - 1, 0);
        }
    } else {
        /* Move cursor up to where the previous frame's content started.
         *
         * Clamped to the screen: when the terminal got SHORTER than the
         * frame we painted, the terminal already pushed the frame's top
         * rows into scrollback, and moving up by more rows than the
         * screen has would clamp at the top — the next paint would
         * then start mid-frame and leave its stale tail behind (the
         * walking prompt / duplicated rows symptom). The rows that
         * scrolled away stay away; that is the loss every inline TUI
         * takes when the window is shrunk below its height, and it is
         * documented rather than fixed. What we can do is erase from
         * the new frame top down, so the remains of the old frame
         * below us cannot survive. */
        int frame_top_lost = 0;
        if (prev_cursor_row > 0) {
            int up = prev_cursor_row;
            if (frame->term_height > 0 && up > frame->term_height - 1) {
                up = frame->term_height - 1;
                frame_top_lost = 1;
            }
            plan_push(plan, TERM_UP, up, 0);
        }
        if (frame_top_lost ||
            (frame->term_height > 0 && prev_lines > frame->term_height)) {
            plan_push(plan, TERM_CR, 0, 0);
            plan_push(plan, TERM_ED, 0, 0);
            prev_lines = 0;
        }
    }

    /* Row 0's column-0 return is the RUNTIME's. The geometry above ends
     * on the frame's top row at an UNKNOWN column — the previous
     * frame's cursor column, or wherever a cold start or a buffer swap
     * left the caret — so the plan anchors to column 0 itself, the
     * instant before the first content byte lands. A frame with no
     * content bytes anchors nothing: an empty frame is the "nothing to
     * say" case (the commit seam owns the screen), a stray byte on its
     * baseline row would be geometry for nothing, and a visible
     * cursor's placement owns its own column return. Inline content
     * begins at column 0 and never opens its own row; a view that
     * still emits a leading \r is an idempotent leftover, not a
     * contract. */
    if (frame->content_len > 0)
        plan_push(plan, TERM_CR, 0, 0);
    plan_push(plan, TERM_CONTENT, 0, 0);

    /* The window title follows the content, as in the alt branch: a
     * title is mode-independent, and an inline app that sets one gets
     * it instead of silent loss. */
    if (v->window_title) {
        plan->title = v->window_title;
        plan_push(plan, TERM_TITLE, 0, 0);
    }

    int line_count = content_line_count(frame->content, frame->content_len);
    post->inline_lines_rendered = line_count;

    /* Erase stale lines below the new content if the previous frame had
     * more rows. Cursor-down (never "\r\n") between the wipes: a line
     * feed at the screen bottom scrolls, and the return trip would
     * then be measured against a shifted screen. */
    if (prev_lines > line_count)
        plan_push(plan, TERM_WIPE_STALE, prev_lines - line_count, 0);

    if (v->cursor.visible) {
        /* Relative placement: up from the last content row, then a
         * carriage return and forward to the cursor's column. */
        int cursor_row_in_content = v->cursor.row - 1;
        int last_row = line_count - 1;
        int up = last_row - cursor_row_in_content;
        plan_push(plan, TERM_PLACE_INLINE, up > 0 ? up : 0,
                  v->cursor.col > 1 ? v->cursor.col - 1 : 0);
        post->inline_cursor_row = cursor_row_in_content;
        if ((swapped ? -1 : cur->cur_cursor_visible) != 1)
            plan_push(plan, TERM_SHOW, 0, 0);
        post->cur_cursor_visible = 1;
    } else {
        /* Cursor hidden — stays at end of last line. After a swap the
         * NEW buffer's visibility is unknown: post stays -1 until a
         * later frame establishes it. */
        post->inline_cursor_row = line_count - 1;
        post->cur_cursor_visible = swapped ? -1 : 0;
    }

    /* Remember this frame's bytes and the width they were painted at,
     * so a later terminal-width change can erase it reflow-aware. */
    plan->record_frame = 1;
    post->inline_last_width = frame->term_width;
    post->inline_last_cursor_col = v->cursor.visible ? v->cursor.col : 0;
}

/* Alt-screen mode. Mode toggles precede content so the content lands on
 * the right screen buffer / sees the right mouse mode. A buffer swap
 * restores a cursor visibility the runtime never set: the frame's
 * end-state visibility byte is then forced (post carries -1 until the
 * next one establishes it). */
static void plan_alt(const TuiTermState *cur, const RuntimeFrame *frame,
                     TuiTermPlan *plan)
{
    TuiTermState *post = &plan->post;
    const TuiView *v = &frame->view;

    /* Leaving inline mode: the recorded inline frame is no longer on
     * screen, so a later width change must not try to erase it. */
    plan->forget_frame = 1;
    post->inline_last_width = 0;

    /* Enter the alternate buffer unconditionally: the ALT branch owns
     * it (render_mode is the one declaration that decides the screen).
     * A buffer swap restores a cursor visibility the runtime never set,
     * so the frame's end-state visibility byte is forced (post carries
     * -1 until the next frame establishes it). */
    int swapped = 0;
    if (!cur->in_alt_screen) {
        plan_push(plan, TERM_ALT, 1, 0);
        post->in_alt_screen = 1;
        swapped = 1;
    }
    /* The frame's own mode flag: every frame recomputes it, so a
     * mid-life switch leaves the runtime on the right teardown path. */
    post->in_inline_mode = 0;
    if (v->mouse_mode != cur->cur_mouse_mode) {
        plan_push(plan, TERM_MOUSE, (int)v->mouse_mode, 0);
        post->cur_mouse_mode = v->mouse_mode;
    }
    if (v->kbd_enhancements != cur->cur_kbd_enhancements) {
        plan_push(plan, TERM_KBD, (int)v->kbd_enhancements, 0);
        post->cur_kbd_enhancements = v->kbd_enhancements;
    }
    if (v->bracketed_paste != cur->cur_bracketed_paste) {
        plan_push(plan, TERM_PASTE, v->bracketed_paste ? 1 : 0, 0);
        post->cur_bracketed_paste = v->bracketed_paste;
    }
    if (v->clipboard_events != cur->cur_clipboard_events) {
        plan_push(plan, TERM_CLIP_EVENTS, v->clipboard_events ? 1 : 0, 0);
        post->cur_clipboard_events = v->clipboard_events;
    }

    plan_push(plan, TERM_CONTENT, 0, 0);

    if (v->window_title) {
        plan->title = v->window_title;
        plan_push(plan, TERM_TITLE, 0, 0);
    }

    if (v->cursor.visible) {
        plan_push(plan, TERM_PLACE_ABS, v->cursor.row, v->cursor.col);
        /* A frame that ends visible shows only after its placement.
         * After a buffer swap the terminal's visibility is unknown
         * (-1), so the byte is forced even when the previous frame
         * already ended visible. */
        if ((swapped ? -1 : cur->cur_cursor_visible) != 1)
            plan_push(plan, TERM_SHOW, 0, 0);
        post->cur_cursor_visible = 1;
    } else {
        /* A frame that ends hidden hid before its content moved the
         * caret (the pre-content edge in tui_term_plan). When a swap
         * happened in between, the NEW buffer's visibility is unknown:
         * post stays -1 until a later frame establishes it. */
        post->cur_cursor_visible = swapped ? -1 : 0;
    }
}

void tui_term_plan(const TuiTermState *cur, const RuntimeFrame *frame,
                   TuiTermPlan *plan)
{
    memset(plan, 0, sizeof(*plan));

    /* Start from the terminal as tracked; each branch overrides what
     * its frame owns. post is a FULL state on purpose: every field the
     * frame does not answer keeps its tracked value, and the compiler
     * forces new tracked fields through here. */
    plan->post = *cur;

    const TuiView *v = &frame->view;
    int ends_hidden = !v->cursor.visible;

    /* The capability query precedes everything this frame emits, so a
     * reply arrives as the next input while the frame is on screen. */
    if (frame->probe_query)
        plan_push(plan, TERM_PROBE_QUERY, 0, 0);

    /* A frame that ENDS hidden hides now, before its content moves the
     * caret; a frame that ends visible emits no visibility byte up
     * front (its SHOW, if any, follows its cursor placement). No frame
     * ever carries a hide/show PAIR — the shape a splitting transport
     * tears apart. */
    if (ends_hidden && cur->cur_cursor_visible != 0)
        plan_push(plan, TERM_HIDE, 0, 0);

    if (v->render_mode == TUI_RENDER_INLINE)
        plan_inline(cur, frame, plan);
    else
        plan_alt(cur, frame, plan);
}
