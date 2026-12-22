/* list_popup.h - Popup list selector component for nacre
 *
 * A scrollable, keyboard-navigable popup list designed for tab completion
 * in inline REPLs. Renders below the textinput with a rounded border,
 * highlighted selection, and optional title.
 *
 * The component is purely presentational — the parent component handles
 * key routing and calls the navigation/show/hide functions. The popup
 * does not process TuiMsg or emit TuiCmd on its own.
 */

#ifndef NACRE_LIST_POPUP_H
#define NACRE_LIST_POPUP_H

#include "../component.h"
#include "../dynamic_buffer.h"
#include "../style.h"

#include <stddef.h>

/* Component type ID */
#define TUI_LIST_POPUP_TYPE_ID (TUI_COMPONENT_TYPE_BASE + 2)

/* Popup model */
typedef struct TuiListPopup
{
    TuiModel base;

    /* Items (owned) */
    char **items; /* Array of owned strings */
    int item_count;
    int capacity;

    /* Optional per-item metadata (owned), parallel to items: metas[i]
     * is displayed right-aligned in a second column for item i, or
     * NULL when that item has none. The whole array is NULL when no
     * item has metadata (the common case) — callers that set metadata
     * via tui_list_popup_set_items_meta() keep both arrays in step.
     * The meta column is anchored to the row's right edge: the ITEM
     * text truncates first, the meta never does (so a long id can
     * never push a capability badge off-screen). */
    char **metas;

    /* Selection + scrolling */
    int selected;      /* Highlighted index, 0-based; -1 = none */
    int scroll_offset; /* First visible item index */

    /* Layout */
    int width;       /* Total popup width (border inclusive), 0 = auto;
                        capped to terminal_width when wider */
    int max_visible; /* Max visible rows before scrolling (0 = auto) */
    int terminal_width;
    int terminal_height;

    /* State */
    int visible;
    int word_start; /* Byte offset in parent textinput */

    /* Title (owned, may be NULL) */
    char *title;

    /* Filter query (owned, may be NULL). NULL/empty = no filtering.
     * When set, the popup shows only matching items (filter-as-view:
     * the item array is untouched; rendering, selection, and scrolling
     * run over the filtered view). Space/tab-separated tokens with AND
     * semantics; matching is case-insensitive substring, scan-only
     * (zero allocations per keystroke). */
    char *filter;

    /* Optional note rows (owned, may be NULL): the line shown INSTEAD of
     * the list when nothing is to be listed, and a one-line hint shown
     * under the last row. Neither is selectable. */
    char *empty_text;
    char *footer;

    /* Colors (all default to NONE = inherit terminal defaults).
     * Set via tui_list_popup_set_colors(). */
    TuiColor border_color;
    TuiColor title_color;
    TuiColor selected_bg;
    TuiColor selected_fg;
    TuiColor selected_marker_color;
    TuiColor item_color;

    /* Metadata column foreground (set via
     * tui_list_popup_set_meta_color). NONE = inherit the row's item /
     * selected foreground, so an unset meta renders exactly as the
     * item text does. */
    TuiColor meta_color;

    /* Draw the SELECTED row in reverse video (SGR 7) instead of on
     * selected_bg — the highlight a terminal that cannot show the
     * caller's chosen background still has. Set via
     * tui_list_popup_set_selected_reverse; 0 by default, so a caller
     * that never asks for it paints exactly as before. */
    int selected_reverse;
} TuiListPopup;

/* Create a new popup. Returns NULL on failure. */
TuiListPopup *tui_list_popup_create(void);

/* Free popup and all owned memory. NULL-safe. */
void tui_list_popup_free(TuiListPopup *popup);

/* Set items from a NULL-terminated string array. Copies the strings;
 * caller retains ownership of the source array. Passing NULL/0 clears.
 * Clears any metadata set by a previous call. */
void tui_list_popup_set_items(TuiListPopup *popup,
                              const char *const *texts, int count);

/* Set items with a parallel metadata column. `metas[i]` is shown
 * right-aligned for item i; a NULL or empty entry means that item has
 * none. `metas` may itself be NULL (identical to set_items). The meta
 * strings are copied. The item text truncates first when the popup is
 * narrower than a row needs — the meta never does. */
void tui_list_popup_set_items_meta(TuiListPopup *popup,
                                   const char *const *texts,
                                   const char *const *metas, int count);

/* Clear all items and reset selection. */
void tui_list_popup_clear(TuiListPopup *popup);

/* Show popup. word_start is the byte offset in the parent textinput
 * where the completion word begins. Resets selection to first item. */
void tui_list_popup_show(TuiListPopup *popup, int word_start);

/* Hide popup. Does not clear items. */
void tui_list_popup_hide(TuiListPopup *popup);

/* Returns 1 if popup is visible. */
int tui_list_popup_is_visible(const TuiListPopup *popup);

/* Navigation. Returns 1 if selection changed, 0 otherwise.
 * Down/Up wrap around. Page moves by max_visible rows. */
int tui_list_popup_move_down(TuiListPopup *popup);
int tui_list_popup_move_up(TuiListPopup *popup);
int tui_list_popup_move_page_down(TuiListPopup *popup);
int tui_list_popup_move_page_up(TuiListPopup *popup);
int tui_list_popup_move_top(TuiListPopup *popup);
int tui_list_popup_move_bottom(TuiListPopup *popup);

/* Query the currently selected item. Returns NULL if no selection. */
const char *tui_list_popup_selected_text(const TuiListPopup *popup);
int tui_list_popup_selected_index(const TuiListPopup *popup);

/* Get the word_start set by show(). Returns -1 if never shown. */
int tui_list_popup_word_start(const TuiListPopup *popup);

/* Configuration */
void tui_list_popup_set_size(TuiListPopup *popup, int width, int max_visible);
void tui_list_popup_set_terminal_size(TuiListPopup *popup, int w, int h);
void tui_list_popup_set_title(TuiListPopup *popup, const char *title);
void tui_list_popup_set_filter(TuiListPopup *popup, const char *query);

/* The empty state. With text set, a visible popup that has nothing to
 * list (no items, or none passing the filter) draws its title and this
 * one muted row instead of drawing nothing, so a completion that found
 * no match can say so. The row is not selectable: selected_index() stays
 * -1 and the move_* calls do nothing. NULL (the default) keeps the old
 * behaviour: an empty popup renders no bytes. */
void tui_list_popup_set_empty_text(TuiListPopup *popup, const char *text);

/* A one-line hint under the list ("enter pick  esc close"), drawn in
 * the same muted role, clipped to the popup width, never selectable. It
 * is shown whenever the popup draws rows. NULL clears it. */
void tui_list_popup_set_footer(TuiListPopup *popup, const char *text);

/* Select the item at `index` of the FILTERED view and scroll it into
 * view. show() and set_filter() snap the selection to the top; this is
 * how a caller opens a popup on the current value instead. Returns 1 on
 * success, 0 (selection unchanged) when index is out of range. */
int tui_list_popup_set_selected(TuiListPopup *popup, int index);

/* Filtered-view queries. With no filter set (or an empty one) the
 * filtered view IS the full list, so these are always safe to call.
 * tui_list_popup_filtered_text returns a borrowed pointer into the
 * popup's owned items — valid until the next non-const call. */
int tui_list_popup_filtered_count(const TuiListPopup *popup);
const char *tui_list_popup_filtered_text(const TuiListPopup *popup, int index);

/* Set colors for popup elements. Pass TUI_COLOR_NONE for any element
 * to use terminal defaults. All arguments are copied (no allocation). */
void tui_list_popup_set_colors(TuiListPopup *popup, TuiColor border_color,
                               TuiColor title_color, TuiColor selected_bg,
                               TuiColor selected_fg,
                               TuiColor selected_marker_color,
                               TuiColor item_color);

/* Set the metadata column's foreground. TUI_COLOR_NONE (the default)
 * inherits the row's item/selected foreground. Separate from
 * set_colors so callers that never set metadata never touch it. */
void tui_list_popup_set_meta_color(TuiListPopup *popup, TuiColor meta_color);

/* Draw the selected row in REVERSE VIDEO (SGR 7) rather than on
 * selected_bg. For a terminal whose color tier cannot show the caller's
 * chosen background — and, more generally, for the ANSI-idiomatic
 * highlight, which needs no color at all. Off by default. */
void tui_list_popup_set_selected_reverse(TuiListPopup *popup, int on);

/* Render popup to output buffer. Produces no output if not visible. */
void tui_list_popup_view(const TuiListPopup *popup, DynamicBuffer *out);

/* Component interface for generic use */
const TuiComponent *tui_list_popup_component(void);

#endif /* NACRE_LIST_POPUP_H */
