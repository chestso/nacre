/* test_unicode.c - codepoint / grapheme-cluster width tests.
 *
 * Widths come from the generated src/unicode_tables.h (UCD 18.0.0).
 * These assertions pin the boundaries that matter to the renderer:
 * UAX #11 Narrow vs Wide, emoji presentation via VS16, and the
 * cluster unit that keeps a base, its combining marks, and its
 * modifiers from being measured or wrapped apart.
 */

#include <assert.h>
#include <stdio.h>
#include <string.h>

#include <nacre/unicode.h>

static int tests_run = 0;
static int tests_passed = 0;

#define RUN_TEST(fn)                 \
    do {                             \
        tests_run++;                 \
        fn();                        \
        tests_passed++;              \
        printf("  PASS: %s\n", #fn); \
    } while (0)

/* ------------------------------------------------------------------ */

static void test_ascii_and_controls(void)
{
    assert(tui_codepoint_width('A') == 1);
    assert(tui_codepoint_width(' ') == 1);
    assert(tui_codepoint_width('~') == 1);
    assert(tui_codepoint_width(0x00) == 0);
    assert(tui_codepoint_width(0x1F) == 0);
    assert(tui_codepoint_width(0x7F) == 0); /* DEL */
    assert(tui_codepoint_width(0x9B) == 0); /* C1 */
    assert(tui_codepoint_width(0xAD) == 0); /* soft hyphen */
    assert(tui_codepoint_width(0xA0) == 1); /* NBSP is one cell */
}

static void test_symbol_width(void)
{
    /* Miscellaneous Symbols and Dingbats is NOT wide wholesale: only
     * the Emoji_Presentation members are. The rest of the block is
     * East Asian Neutral or Ambiguous, one cell bare. */
    assert(tui_codepoint_width(0x2713) == 1); /* CHECK MARK */
    assert(tui_codepoint_width(0x2714) == 1); /* HEAVY CHECK MARK */
    assert(tui_codepoint_width(0x2717) == 1); /* BALLOT X */
    assert(tui_codepoint_width(0x2605) == 1); /* BLACK STAR (ambiguous) */
    assert(tui_codepoint_width(0x2611) == 1); /* BALLOT BOX WITH CHECK */
    assert(tui_codepoint_width(0x270F) == 1); /* PENCIL */

    assert(tui_codepoint_width(0x2693) == 2); /* ANCHOR */
    assert(tui_codepoint_width(0x2705) == 2); /* WHITE HEAVY CHECK MARK */
    assert(tui_codepoint_width(0x274C) == 2); /* CROSS MARK */
    assert(tui_codepoint_width(0x2728) == 2); /* SPARKLES */
    assert(tui_codepoint_width(0x231A) == 2); /* WATCH */
}

static void test_cjk_width(void)
{
    assert(tui_codepoint_width(0x3042) == 2); /* hiragana A */
    assert(tui_codepoint_width(0x4E2D) == 2); /* CJK middle */
    assert(tui_codepoint_width(0x1100) == 2); /* Hangul Jamo */
    assert(tui_codepoint_width(0xFF01) == 2); /* fullwidth */
}

static void test_zero_width(void)
{
    assert(tui_codepoint_width(0x0301) == 0);  /* combining acute */
    assert(tui_codepoint_width(0xFE0F) == 0);  /* VS16 */
    assert(tui_codepoint_width(0xFE0E) == 0);  /* VS15 */
    assert(tui_codepoint_width(0x200D) == 0);  /* ZWJ */
    assert(tui_codepoint_width(0x200C) == 0);  /* ZWNJ */
    assert(tui_codepoint_width(0x200B) == 0);  /* ZWSP */
    assert(tui_codepoint_width(0x2060) == 0);  /* WORD JOINER */
    assert(tui_codepoint_width(0xFEFF) == 0);  /* BOM */
    assert(tui_codepoint_width(0x1F3FB) == 0); /* emoji modifier */
}

static void test_cluster_width_grid(void)
{
    const TuiWidthModel m = TUI_WIDTH_MODEL_GRID;

    /* Single codepoint: falls through to codepoint width. */
    assert(tui_cluster_width_model((const uint32_t[]){ 0x2713 }, 1, m) == 1);
    assert(tui_cluster_width_model((const uint32_t[]){ 0x2693 }, 1, m) == 2);
    assert(tui_cluster_width_model(NULL, 0, m) == 0);

    /* VS16 forces emoji presentation even on a Narrow base. */
    assert(tui_cluster_width_model((const uint32_t[]){ 0x270F, 0xFE0F }, 2, m) == 2);
    assert(tui_cluster_width_model((const uint32_t[]){ 0x2764, 0xFE0F }, 2, m) == 2);

    /* GRID: a variation selector picks a glyph, not a cell count. VS15
     * never narrows a wide base — xterm and Windows Terminal draw ⚡︎
     * in two cells even though UTS #51 lists a text glyph. */
    assert(tui_cluster_width_model((const uint32_t[]){ 0x26A1 }, 1, m) == 2);
    assert(tui_cluster_width_model((const uint32_t[]){ 0x26A1, 0xFE0E }, 2, m) == 2);
    assert(tui_cluster_width_model((const uint32_t[]){ 0x2B50, 0xFE0E }, 2, m) == 2);
    assert(tui_cluster_width_model((const uint32_t[]){ 0x2764, 0xFE0E }, 2, m) == 1);
    assert(tui_cluster_width_model((const uint32_t[]){ 0x26A1, 0xFE0F, 0xFE0E }, 3, m) == 2);
    assert(tui_cluster_width_model((const uint32_t[]){ 0x26A1, 0xFE0E, 0xFE0F }, 3, m) == 2);
    assert(tui_cluster_width_model((const uint32_t[]){ 0x4E2D, 0xFE0E }, 2, m) == 2);
    assert(tui_cluster_width_model((const uint32_t[]){ 0x1F600, 0xFE0E }, 2, m) == 2);

    /* Regional indicator pair is one flag, two cells. */
    assert(tui_cluster_width_model((const uint32_t[]){ 0x1F1FA, 0x1F1F8 }, 2, m) == 2);

    /* Combining mark attaches without widening. */
    assert(tui_cluster_width_model((const uint32_t[]){ 'e', 0x0301 }, 2, m) == 1);

    /* Emoji modifier (skin tone) is zero-width: the emoji stays two. */
    assert(tui_cluster_width_model((const uint32_t[]){ 0x1F44D, 0x1F3FD }, 2, m) == 2);

    /* ZWJ sequence measures as its base. */
    assert(tui_cluster_width_model((const uint32_t[]){ 0x1F468, 0x200D, 0x1F4BB }, 3, m) == 2);
}

static void test_cluster_width_uts51(void)
{
    const TuiWidthModel m = TUI_WIDTH_MODEL_UTS51;

    /* VS15 requests the text presentation, so it takes one cell where
     * UTS #51 defines a text glyph — including a Wide base like ⚡
     * U+26A1, whose bare and VS16 forms are two cells. This is
     * portty/coffer's rule; kitty has its own, broader rule. */
    assert(tui_cluster_width_model((const uint32_t[]){ 0x26A1, 0xFE0E }, 2, m) == 1);
    assert(tui_cluster_width_model((const uint32_t[]){ 0x2B50, 0xFE0E }, 2, m) == 1);
    assert(tui_cluster_width_model((const uint32_t[]){ 0x2764, 0xFE0E }, 2, m) == 1);
    /* ... and the last selector still wins, either way round. */
    assert(tui_cluster_width_model((const uint32_t[]){ 0x26A1, 0xFE0F, 0xFE0E }, 3, m) == 1);
    assert(tui_cluster_width_model((const uint32_t[]){ 0x26A1, 0xFE0E, 0xFE0F }, 3, m) == 2);
    /* A base with no text sequence keeps its width: a CJK ideograph and
     * an SMP emoji have no one-cell glyph to ask for. */
    assert(tui_cluster_width_model((const uint32_t[]){ 0x4E2D, 0xFE0E }, 2, m) == 2);
    assert(tui_cluster_width_model((const uint32_t[]){ 0x1F600, 0xFE0E }, 2, m) == 2);
}

static void test_cluster_width_kitty(void)
{
    const TuiWidthModel m = TUI_WIDTH_MODEL_KITTY;

    /* VS15 narrows a two-cell Emoji base; VS16 widens a one-cell Emoji
     * base. The Emoji property is broader than the EVS list, so brain
     * and grinning-face narrow even though UTS #51 has no text glyph. */
    assert(tui_cluster_width_model((const uint32_t[]){ 0x26A1 }, 1, m) == 2);
    assert(tui_cluster_width_model((const uint32_t[]){ 0x26A1, 0xFE0E }, 2, m) == 1);
    assert(tui_cluster_width_model((const uint32_t[]){ 0x26A1, 0xFE0F }, 2, m) == 2);
    assert(tui_cluster_width_model((const uint32_t[]){ 0x1F9E0, 0xFE0E }, 2, m) == 1);
    assert(tui_cluster_width_model((const uint32_t[]){ 0x1F600, 0xFE0E }, 2, m) == 1);
    assert(tui_cluster_width_model((const uint32_t[]){ 0x1F600, 0xFE0F }, 2, m) == 2);

    /* Default-text Emoji_Modifier_Bases are two cells (they can take a
     * skin tone); other one-cell Emoji such as ❤ stay one. */
    assert(tui_cluster_width_model((const uint32_t[]){ 0x261D }, 1, m) == 2);
    assert(tui_cluster_width_model((const uint32_t[]){ 0x261D, 0xFE0E }, 2, m) == 1);
    assert(tui_cluster_width_model((const uint32_t[]){ 0x261D, 0xFE0F }, 2, m) == 2);
    assert(tui_cluster_width_model((const uint32_t[]){ 0x270C }, 1, m) == 2);
    assert(tui_cluster_width_model((const uint32_t[]){ 0x2764 }, 1, m) == 1);

    /* Non-Emoji bases keep their width: CJK, a pencil, a check mark. */
    assert(tui_cluster_width_model((const uint32_t[]){ 0x4E2D, 0xFE0E }, 2, m) == 2);
    assert(tui_cluster_width_model((const uint32_t[]){ 0x4E2D, 0xFE0F }, 2, m) == 2);
    assert(tui_cluster_width_model((const uint32_t[]){ 'a', 0xFE0F }, 2, m) == 1);
    assert(tui_cluster_width_model((const uint32_t[]){ 0x2726, 0xFE0F }, 2, m) == 1);
    assert(tui_cluster_width_model((const uint32_t[]){ 0x2764, 0xFE0E }, 2, m) == 1);
    assert(tui_cluster_width_model((const uint32_t[]){ 0x270F, 0xFE0F }, 2, m) == 2);

    /* Consecutive selectors: the first one wins. */
    assert(tui_cluster_width_model((const uint32_t[]){ 0x26A1, 0xFE0E, 0xFE0F }, 3, m) == 1);
    assert(tui_cluster_width_model((const uint32_t[]){ 0x26A1, 0xFE0F, 0xFE0E }, 3, m) == 2);

    /* The selector sees the immediately preceding codepoint, not the
     * cluster's base: a combining mark blocks it, while a skin-tone
     * modifier still carries it. */
    assert(tui_cluster_width_model((const uint32_t[]){ 0x26A1, 0x0301, 0xFE0E }, 3, m) == 2);
    assert(tui_cluster_width_model((const uint32_t[]){ 0x26A1, 0xFE0E, 0x0301 }, 3, m) == 1);
    assert(tui_cluster_width_model((const uint32_t[]){ 0x1F44D, 0x1F3FD, 0xFE0E }, 3, m) == 1);
    assert(tui_cluster_width_model((const uint32_t[]){ 0x1F44D, 0x1F3FD, 0xFE0F }, 3, m) == 2);
    assert(tui_cluster_width_model((const uint32_t[]){ 0x00A9, 0x1F3FD, 0xFE0F }, 3, m) == 2);
    assert(tui_cluster_width_model((const uint32_t[]){ 0x00A9, 0x1F3FD, 0xFE0E }, 3, m) == 1);

    /* A ZWJ tail is also an Emoji predecessor. */
    assert(tui_cluster_width_model(
               (const uint32_t[]){ 0x1F468, 0x200D, 0x1F469, 0x200D,
                                   0x1F467, 0x200D, 0x1F466, 0xFE0E },
               8, m) == 1);

    /* Flags are two cells, and a selector can halve them. */
    assert(tui_cluster_width_model((const uint32_t[]){ 0x1F1FA, 0x1F1F8 }, 2, m) == 2);
    assert(tui_cluster_width_model((const uint32_t[]){ 0x1F1FA, 0x1F1F8, 0xFE0E }, 3, m) == 1);
    assert(tui_cluster_width_model((const uint32_t[]){ 0x1F1FA, 0x1F1F8, 0xFE0F }, 3, m) == 2);

    /* Kitty's other codepoint-level width rules. */
    assert(tui_cluster_width_model((const uint32_t[]){ 0x0E01, 0x0E33 }, 2, m) == 2);
    assert(tui_cluster_width_model((const uint32_t[]){ 0x0E01, 0x0EB3 }, 2, m) == 2);
    assert(tui_cluster_width_model((const uint32_t[]){ 0x1F3FB }, 1, m) == 2);
    assert(tui_cluster_width_model((const uint32_t[]){ 0x1F3FB, 0xFE0E }, 2, m) == 1);
    assert(tui_cluster_width_model((const uint32_t[]){ 0x1F3FB, 0xFE0F }, 2, m) == 2);
}

static void test_cluster_width_wcwidth(void)
{
    const TuiWidthModel m = TUI_WIDTH_MODEL_WCWIDTH;

    /* Strict wcwidth: neither selector changes the base's width. */
    assert(tui_cluster_width_model((const uint32_t[]){ 0x270F, 0xFE0F }, 2, m) == 1);
    assert(tui_cluster_width_model((const uint32_t[]){ 0x2764, 0xFE0F }, 2, m) == 1);
    assert(tui_cluster_width_model((const uint32_t[]){ 0x26A1, 0xFE0E }, 2, m) == 2);
    assert(tui_cluster_width_model((const uint32_t[]){ 0x26A1, 0xFE0F }, 2, m) == 2);
}

static void test_width_model_ambient(void)
{
    /* Standalone callers start on the terminal-grid rule. */
    assert(tui_width_model() == TUI_WIDTH_MODEL_GRID);
    assert(tui_cluster_width((const uint32_t[]){ 0x26A1, 0xFE0E }, 2) == 2);

    assert(tui_width_model_set(TUI_WIDTH_MODEL_UTS51) == 1);
    assert(tui_width_model() == TUI_WIDTH_MODEL_UTS51);
    assert(tui_cluster_width((const uint32_t[]){ 0x26A1, 0xFE0E }, 2) == 1);
    assert(tui_utf8_display_width("a\xE2\x9A\xA1\xEF\xB8\x8E"
                                  "b") == 3); /* a + ⚡︎ + b */

    assert(tui_width_model_set(TUI_WIDTH_MODEL_KITTY) == 1);
    assert(tui_width_model() == TUI_WIDTH_MODEL_KITTY);
    assert(tui_cluster_width((const uint32_t[]){ 0x1F9E0, 0xFE0E }, 2) == 1);
    assert(tui_width_model_set(TUI_WIDTH_MODEL_UTS51) == 1);

    /* AUTO is a configuration value, never a measurement model. */
    assert(tui_width_model_set(TUI_WIDTH_MODEL_AUTO) == 0);
    assert(tui_width_model() == TUI_WIDTH_MODEL_UTS51);
    assert(tui_width_model_set((TuiWidthModel)99) == 0);

    assert(tui_width_model_set(TUI_WIDTH_MODEL_GRID) == 1);
    assert(tui_width_model() == TUI_WIDTH_MODEL_GRID);

    assert(strcmp(tui_width_model_name(TUI_WIDTH_MODEL_GRID), "grid") == 0);
    assert(strcmp(tui_width_model_name(TUI_WIDTH_MODEL_WCWIDTH), "wcwidth") == 0);
    assert(strcmp(tui_width_model_name(TUI_WIDTH_MODEL_UTS51), "uts51") == 0);
    assert(strcmp(tui_width_model_name(TUI_WIDTH_MODEL_KITTY), "kitty") == 0);
    assert(strcmp(tui_width_model_name(TUI_WIDTH_MODEL_AUTO), "auto") == 0);
    assert(strcmp(tui_width_model_name((TuiWidthModel)99), "unknown") == 0);
}

/* Pin the two selector difference sets so UCD regeneration cannot
 * silently change them: GRID always measures the base, UTS51 narrows
 * exactly the Wide text-presentation bases, and KITTY narrows every Wide
 * Emoji base (plus the five zero-width emoji modifiers, whose kitty base
 * width is two). */
static void test_width_model_difference_set(void)
{
    uint32_t uts_narrowed = 0;
    uint32_t kitty_narrowed = 0;
    uint32_t kitty_modifier_bases = 0;
    for (uint32_t cp = 0; cp <= 0x10FFFFu; cp++) {
        if (cp >= 0xD800u && cp <= 0xDFFFu)
            continue; /* surrogates are not scalar values */
        uint32_t cluster[2] = { cp, 0xFE0Eu };
        int base = tui_codepoint_width(cp);
        int grid = tui_cluster_width_model(cluster, 2, TUI_WIDTH_MODEL_GRID);
        int uts = tui_cluster_width_model(cluster, 2, TUI_WIDTH_MODEL_UTS51);
        int kitty = tui_cluster_width_model(cluster, 2, TUI_WIDTH_MODEL_KITTY);

        assert(grid == base);
        assert(uts == base || uts == 1);
        assert(kitty == base || kitty == 1);
        if (uts != grid) {
            assert(base == 2);
            assert(uts == 1);
            uts_narrowed++;
        }
        if (base == 2 && kitty == 1)
            kitty_narrowed++;
        if (base == 0 && kitty == 1)
            kitty_modifier_bases++;
    }
    /* UCD 18.0.0: 158 scalar values are Wide ∩ text-presentation. */
    assert(uts_narrowed == 158);
    /* ... and 1203 are Wide ∩ Emoji. */
    assert(kitty_narrowed == 1203);
    /* The five emoji modifiers are zero-width in nacre and two in kitty. */
    assert(kitty_modifier_bases == 5);
}

static void test_next_cluster_advance(void)
{
    /* "✏️x": the emoji + VS16 is one cluster (6 bytes, 2 cells), then
     * "x" (1 byte, 1 cell), then end. */
    const char *s = "\xE2\x9C\x8F\xEF\xB8\x8F"
                    "x";
    size_t len = strlen(s);
    size_t bytes = 0;
    size_t i = 0;

    assert(tui_next_cluster(s + i, len - i, &bytes) == 2);
    assert(bytes == 6);
    i += bytes;

    assert(tui_next_cluster(s + i, len - i, &bytes) == 1);
    assert(bytes == 1);
    i += bytes;

    assert(i == len);
    assert(tui_next_cluster(s + i, len - i, &bytes) == 0);
    assert(bytes == 0);

    /* A combining mark is carried with its base, never split. */
    s = "e\xCC\x81"
        "b";
    len = strlen(s);
    assert(tui_next_cluster(s, len, &bytes) == 1);
    assert(bytes == 3); /* 'e' + U+0301 */
}

/* The editing counterpart of tui_next_cluster: a backtracking edit
 * (backspace, cursor step, transpose) moves by whole clusters, so a base
 * is never separated from its marks. */
static void test_prev_cluster(void)
{
    const char *s = "e\xCC\x81x"; /* e + acute, x */
    size_t len = strlen(s);
    assert(tui_prev_cluster(s, len, 0) == 0);
    assert(tui_prev_cluster(s, len, 4) == 3); /* back over 'x' */
    assert(tui_prev_cluster(s, len, 3) == 0); /* back over e + acute */
    /* A position inside a cluster finds that cluster's start. */
    assert(tui_prev_cluster(s, len, 1) == 0);
    assert(tui_prev_cluster(s, len, 2) == 0);

    /* ZWJ sequence: one cluster, so one step from the end reaches 0. */
    const char *zwj = "\xF0\x9F\x91\xA8\xE2\x80\x8D\xF0\x9F\x92\xBB"; /* 👨‍💻 */
    size_t zlen = strlen(zwj);
    assert(tui_prev_cluster(zwj, zlen, zlen) == 0);

    /* Regional-indicator flag is two codepoints, one cluster. */
    const char *flag = "\xF0\x9F\x87\xBA\xF0\x9F\x87\xB8"; /* 🇺🇸 */
    assert(tui_prev_cluster(flag, strlen(flag), strlen(flag)) == 0);

    assert(tui_prev_cluster(NULL, 0, 0) == 0);
}

static void test_string_width(void)
{
    assert(tui_width_model_set(TUI_WIDTH_MODEL_GRID) == 1);

    assert(tui_utf8_display_width(NULL) == 0);
    assert(tui_utf8_display_width("") == 0);
    assert(tui_utf8_display_width("hello") == 5);
    assert(tui_utf8_display_width("\xE2\x9C\x93") == 1);                     /* ✓ */
    assert(tui_utf8_display_width("\xE2\x9C\x8F\xEF\xB8\x8F") == 2);         /* ✏️ */
    assert(tui_utf8_display_width("\xF0\x9F\x91\x8D\xF0\x9F\x8F\xBD") == 2); /* 👍🏽 */
    assert(tui_utf8_display_width("\xF0\x9F\x87\xBA\xF0\x9F\x87\xB8") == 2); /* 🇺🇸 */
    assert(tui_utf8_display_width("\xE4\xB8\xAD\xE6\x96\x87") == 4);         /* 中文 */
    assert(tui_utf8_display_width("e\xCC\x81") == 1);                        /* e + acute */
    assert(tui_utf8_display_width("a\xCC\x81"
                                  "b") == 2);

    /* The whole-run helper follows the model, like the cluster seam. */
    const char *bolt_text = "\xE2\x9A\xA1\xEF\xB8\x8E"; /* ⚡︎ */
    assert(tui_utf8_display_width_model(bolt_text, TUI_WIDTH_MODEL_GRID) == 2);
    assert(tui_utf8_display_width_model(bolt_text, TUI_WIDTH_MODEL_UTS51) == 1);
}

static void test_string_width_n(void)
{
    const char *s = "\xE2\x9A\xA1" /* ⚡ (2 cells) */
                    "ab";
    assert(tui_utf8_display_width_n(s, strlen(s)) == 4);
    assert(tui_utf8_display_width_n(s, 0) == 0);
    assert(tui_utf8_display_width_n(NULL, 3) == 0);
    /* A range that stops inside a cluster measures only whole clusters:
     * the truncated tail contributes nothing. */
    assert(tui_utf8_display_width_n(s, 1) == 0);
    assert(tui_utf8_display_width_n(s, 3) == 2);
    assert(tui_utf8_display_width_n(s, 4) == 3);
}

static void test_string_width_ansi(void)
{
    const char *sgr = "\x1b[31m"
                      "ab"
                      "\x1b[0m";
    assert(tui_utf8_display_width_ansi(sgr, strlen(sgr)) == 2);

    sgr = "\x1b[1;38;5;208m"
          "\xE4\xB8\xAD"
          "\x1b[0m";
    assert(tui_utf8_display_width_ansi(sgr, strlen(sgr)) == 2);

    assert(tui_utf8_display_width_ansi("", 0) == 0);

    /* ANSI skipping and the width model compose. */
    const char *bolt = "\x1b[31m"
                       "\xE2\x9A\xA1\xEF\xB8\x8E"
                       "\x1b[0m"; /* ⚡︎ */
    assert(tui_utf8_display_width_ansi(bolt, strlen(bolt)) == 2);
    assert(tui_utf8_display_width_ansi_model(bolt, strlen(bolt), TUI_WIDTH_MODEL_GRID) == 2);
    assert(tui_utf8_display_width_ansi_model(bolt, strlen(bolt), TUI_WIDTH_MODEL_UTS51) == 1);
}

/* The measuring walker uses the one escape grammar (ansi_scan.h), so a
 * sequence the transcript drops as framing is zero-width here too: an
 * OSC 8 hyperlink's URL is not text, and an APC/DCS payload (an image)
 * occupies no columns. The old CSI-only scanner counted those bytes as
 * visible, which put every column after the link one URL wide. */
static void test_string_width_ansi_sequences(void)
{
    /* OSC 8 hyperlink, BEL-terminated and ST-terminated. */
    const char *osc_bel = "\x1b]8;;http://example.com/\x07link\x1b]8;;\x07";
    assert(tui_utf8_display_width_ansi(osc_bel, strlen(osc_bel)) == 4);

    const char *osc_st = "\x1b]8;;http://example.com/\x1b\\link\x1b]8;;\x1b\\";
    assert(tui_utf8_display_width_ansi(osc_st, strlen(osc_st)) == 4);

    /* APC (kitty graphics) and DCS (sixel) are sequences, not text. */
    const char *apc = "\x1b_Ga=T,f=100;AAAA\x1b\\ab";
    assert(tui_utf8_display_width_ansi(apc, strlen(apc)) == 2);

    const char *dcs = "\x1bPq#0;2;0;0;0\x1b\\ab";
    assert(tui_utf8_display_width_ansi(dcs, strlen(dcs)) == 2);

    /* A two-byte escape is one sequence: ESC A consumes both bytes. */
    const char *two_byte = "\x1b"
                           "Aab";
    assert(tui_utf8_display_width_ansi(two_byte, strlen(two_byte)) == 2);

    /* A truncated sequence at the end contributes nothing. */
    assert(tui_utf8_display_width_ansi("ab\x1b[31", 6) == 2);
}

int main(void)
{
    printf("test_unicode: codepoint and cluster widths\n");
    assert(tui_width_model_set(TUI_WIDTH_MODEL_GRID) == 1);
    RUN_TEST(test_ascii_and_controls);
    RUN_TEST(test_symbol_width);
    RUN_TEST(test_cjk_width);
    RUN_TEST(test_zero_width);
    RUN_TEST(test_cluster_width_grid);
    RUN_TEST(test_cluster_width_uts51);
    RUN_TEST(test_cluster_width_kitty);
    RUN_TEST(test_cluster_width_wcwidth);
    RUN_TEST(test_width_model_ambient);
    RUN_TEST(test_width_model_difference_set);
    RUN_TEST(test_next_cluster_advance);
    RUN_TEST(test_prev_cluster);
    RUN_TEST(test_string_width);
    RUN_TEST(test_string_width_n);
    RUN_TEST(test_string_width_ansi);
    RUN_TEST(test_string_width_ansi_sequences);
    printf("test_unicode: %d/%d passed\n", tests_passed, tests_run);
    return tests_passed == tests_run ? 0 : 1;
}
