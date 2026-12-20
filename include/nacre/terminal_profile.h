/* terminal_profile.h - terminal capability profile (async probe)
 *
 * Some layout decisions cannot be made without asking the terminal:
 * an image's row reservation depends on the graphics protocol and the
 * cell size, so a transcript block holding an image can only be
 * committed once the profile is known. Asking is inherently
 * asynchronous — the answer arrives on stdin whenever the terminal
 * feels like it — so this is a probe (a query out, a reply in), never a
 * blocking read at startup.
 *
 * Lifecycle, concretely:
 *
 *   1. An app declares `probe_terminal = 1` on its TuiView (see
 *      component.h) before its first flush.
 *   2. The runtime emits the query sequences once, ahead of that
 *      frame's content, and claims the input parser's reply slot.
 *   3. Replies are decoded as they arrive. When the profile is
 *      complete, on_term_reply (TuiRuntimeConfig) fires and the
 *      runtime stops claiming replies.
 *   4. If no complete profile arrives within
 *      TUI_TERM_PROBE_TIMEOUT_MS of wall clock (the deadline caps the
 *      event loop's wait), the profile resolves conservatively — no
 *      graphics — and on_term_reply fires anyway. Reaching a verdict
 *      is guaranteed: exactly one on_term_reply per probe.
 *
 * The profile is only ever read through tui_runtime_terminal_profile(),
 * which never returns NULL. Before resolution it reports resolved = 0
 * and no capabilities, so consumers that ignore the gate degrade to
 * text rather than mis-laying-out.
 *
 * FIELD PROVENANCE — what `resolved` gates. The profile has two kinds
 * of field, and only one kind waits for the verdict:
 *
 *   - ENV-DERIVED (iterm2_images, sixel, truecolor): set when the
 *     probe STARTS (tui_term_profile_apply_env), so they are readable
 *     before `resolved`. A consumer whose capability is env-visible
 *     needs no gate.
 *   - QUERY-DERIVED (kitty_graphics, kitty_placeholders, cell_w_px,
 *     cell_h_px, kbd_protocol, kbd_flags, clipboard_events, sync_output):
 *     meaningful only once
 *     `resolved` is set — before that the terminal has not answered,
 *     which is not the same as "no".
 *
 * A field whose value came from the environment is a hint, not a
 * verdict: COLORTERM is the de-facto standard for 24-bit color and a
 * terminal that sets it wrongly is the conservative direction to be
 * wrong in (a color pulse becomes a blink), never a broken frame.
 *
 * Windows note: ConPTY translates or drops these queries, so the probe
 * there resolves conservatively on timeout. That is the correct
 * degradation — the profile is an optimization, not a requirement.
 */

#ifndef NACRE_TERMINAL_PROFILE_H
#define NACRE_TERMINAL_PROFILE_H

#include <stddef.h>

#include "unicode.h"

/* The runtime (runtime.h) defines this; forward-declared so this header
 * stands alone (stream.h includes it, and stream.h is included by
 * runtime.h). */
struct TuiRuntime;

/* Bounded wait for a complete profile, measured from probe emission on
 * the runtime's monotonic clock. 250 ms is well under a frame's worth
 * of user-perceptible delay and comfortably longer than a local
 * terminal's reply latency. */
#define TUI_TERM_PROBE_TIMEOUT_MS 250

typedef struct TuiTerminalProfile
{
    int resolved; /* 0 until resolved (reply or timeout)          */

    /* Graphics tiers. At most one is normally set; a terminal that
     * answers both DA1-4 and the kitty query is reported as both (the
     * consumer picks its preferred tier). */
    int sixel;              /* DA1 attribute 4 (§8;4c)               */
    int kitty_graphics;     /* kitty graphics query acknowledged      */
    int kitty_placeholders; /* version >= 0.28 (XTVERSION)       */
    int iterm2_images;      /* TERM_PROGRAM / LC_TERMINAL env        */

    /* 24-bit color advertised by the environment (COLORTERM, or a
     * TERM naming a direct-color variant). Env-derived: readable from
     * probe start, before `resolved` — see the field-provenance note
     * above. 0 means "no hint of truecolor", which is the signal to
     * degrade (a blink instead of a brightness pulse), never a claim
     * that the terminal has only 16 colors. */
    int truecolor;

    /* Cell geometry in pixels, 0 when unknown (`CSI 16 t` reply).
     *
     * The unit is DEVICE pixels — the convention a graphics terminal
     * follows: kitty, foot, wezterm and portty answer in device pixels
     * and draw image pixels 1:1, so a canvas sized from this report
     * lands sharp on a scaled display. The one report in other units
     * is iTerm2's OSC 1337;ReportCellSize: the cell in points plus a
     * device-px-per-point scale factor, the oracle when the terminal
     * is real iTerm2. Consume these figures for pixel RESOLUTION
     * decisions only — never for layout, which belongs in cells. */
    int cell_w_px, cell_h_px;

    /* Kitty keyboard protocol support: set when the terminal answered
     * the flags query (`CSI ? u` → `CSI ? <flags> u`). The PRESENCE of
     * an answer is the verdict, not its value — a terminal that speaks
     * the protocol answers even when it currently has no flags set
     * (`?0u`). A terminal that does not ignores the query, so silence
     * here means "keep the legacy encodings". */
    int kbd_protocol;
    int kbd_flags; /* the flags the terminal reported as SET */

    /* Clipboard paste events (OSC 5522): set when the DECRQM answer
     * `CSI ? 5522 ; Ps $ y` reported Ps 1 (set) or 2 (reset). 0 for
     * Ps 0, Ps 4, or no answer. Query-derived: meaningful only once
     * `resolved`. */
    int clipboard_events;

    /* Synchronized output (DECSET 2026): set when the DECRQM answer
     * `CSI ? 2026 ; Ps $ y` reported Ps 1 (set) or 2 (reset). 0 for
     * Ps 0, Ps 4, or no answer. Query-derived. The runtime brackets a
     * paint when this is set OR the environment names a terminal known
     * to support the mode (tui_sync_output_detect), so the first frame,
     * which goes out before any answer, is bracketed too. */
    int sync_output;
} TuiTerminalProfile;

/* The runtime's profile. Never NULL. `resolved` tells whether a probe
 * has reached its verdict. */
const TuiTerminalProfile *tui_runtime_terminal_profile(struct TuiRuntime *rt);

/* Probe query bytes (see step 2 above): kitty graphics query, kitty
 * keyboard flags, clipboard-events and synchronized-output DECRQMs, DA1,
 * cell size, XTVERSION —
 * in the order kitty
 * documents (support query first, then DA1, so a terminal without
 * graphics answers DA1 alone). Exposed for tests and for consumers
 * embedding the runtime elsewhere. `buf` must hold
 * TUI_TERM_PROBE_QUERY_MAX bytes; returns the length. */
#define TUI_TERM_PROBE_QUERY_MAX 128
size_t tui_term_probe_query(char *buf, size_t cap);

/* Feed one captured reply payload (as returned by
 * tui_input_parser_next_reply) into the decoder. Returns 1 when the
 * payload was recognized, 0 when ignored. Exposed for tests. */
int tui_term_profile_feed(TuiTerminalProfile *p, const char *payload,
                          size_t len);

/* Environment-derived hints (TERM_PROGRAM=iTerm.app, LC_TERMINAL /
 * TERM_PROGRAM for others, COLORTERM / TERM for the color depth). Not
 * queries; applied once at probe start, and readable before `resolved`
 * (see the field-provenance note in the header). Exposed for tests
 * (which pass the values instead of touching the environment). */
void tui_term_profile_env(TuiTerminalProfile *p, const char *term_program,
                          const char *lc_terminal, const char *colorterm,
                          const char *term);

/* ---- Cell-width model (see unicode.h) -------------------------------
 *
 * Width is a terminal property, but unlike the query-derived fields it
 * is needed BEFORE the first frame: it decides where every column lands
 * and therefore the geometry of committed scrollback. It is resolved
 * from the startup environment, never from the async probe (whose
 * replies arrive later, may be dropped by ConPTY, and answer for the
 * wrong authority inside tmux).
 *
 * Grammar over the values (all case-insensitive):
 *
 *   1. TMUX set, or TERM begins "tmux" / "screen"  -> GRID
 *      The innermost multiplexer owns the grid; inherited KITTY_* or
 *      PORTTY_* markers must not leak through it.
 *   2. TERM begins "portty"                          -> the portty
 *      contract: PORTTY_WIDTH when it declares one ("uts51" | "grid" |
 *      "wcwidth"), else UTS51. The declaration beats the identity, so
 *      an engine change needs one constant.
 *   3. TERM begins "xterm-kitty"                     -> KITTY
 *      Kitty resolves a presentation selector against the codepoint it
 *      follows: VS15 narrows a two-cell Emoji base, VS16 widens a
 *      one-cell Emoji base. This is kitty's extension of UTS #51, not
 *      the standard's text-presentation-sequence list.
 *   4. TERM begins "xterm"                           -> GRID
 *      xterm itself, and the terminals that share its aliases (iTerm2,
 *      wezterm, VTE, ghostty): a selector picks a glyph, not a cell.
 *   5. TERM names no terminal we know                -> the markers:
 *      PORTTY_WIDTH when it declares one, else PORTTY -> UTS51, else
 *      KITTY_WINDOW_ID -> KITTY, else GRID.
 *
 * Why TERM decides before the markers: TERM is written by the terminal
 * that owns the grid, so it names the INNERMOST terminal, while the
 * identity markers describe the terminal that SPAWNED this shell —
 * which is an outer terminal whenever a nested terminal was started
 * from it. An xterm launched inside portty inherits PORTTY=1 and
 * PORTTY_WIDTH=uts51; measuring that xterm's grid with portty's rule
 * makes a VS15 cluster one cell narrow, the terminal draws it two
 * cells wide, and the status row comes out longer than the row the
 * terminal lays out — it wraps. The cost of the rule is the terminal
 * that overrides its own TERM (kitty with TERM=xterm-256color measures
 * with the grid rule): a cell off, not a wrapped row, and
 * TuiRuntimeConfig's explicit width_model is the escape hatch.
 *
 * TERM_PROGRAM is deliberately not consulted. Portty sets it to
 * "ghostty" for third-party keyboard-protocol allowlists; treating that
 * as a width signal would misclassify both portty and real ghostty.
 *
 * A terminal reached without its environment (notably kitty over ssh
 * without the ssh kitten) falls back to GRID; TuiRuntimeConfig's
 * explicit width_model is the escape hatch. */
TuiWidthModel tui_width_model_detect(const char *term, const char *tmux,
                                     const char *kitty_window_id,
                                     const char *portty,
                                     const char *portty_width);

/* tui_width_model_detect() over the process environment. */
TuiWidthModel tui_width_model_detect_env(void);

/* ---- Synchronized output (DECSET 2026) -------------------------------
 *
 * Does the environment name a terminal that implements synchronized
 * output? A hint for the frames that leave before the probe's DECRQM
 * answer arrives, and for an app that never probes. TERM prefixes:
 * xterm-kitty, xterm-ghostty, portty, coffer, foot, alacritty, contour;
 * TERM_PROGRAM: WezTerm, iTerm.app, ghostty. Anything else (including a
 * multiplexer, whose TERM names itself) is 0 and waits for the probe.
 * A wrong yes costs nothing: a terminal ignores a private mode it does
 * not know. */
int tui_sync_output_detect(const char *term, const char *term_program);

/* tui_sync_output_detect() over the process environment. */
int tui_sync_output_detect_env(void);

#endif /* NACRE_TERMINAL_PROFILE_H */