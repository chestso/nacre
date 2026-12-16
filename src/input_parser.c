/* input_parser.c - Terminal input parsing for nacre TUI library */

#include <nacre/input_parser.h>
#include <nacre/unicode.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "clipboard_read.h"

/* Parser states */
typedef enum
{
    PARSER_STATE_GROUND,     /* Normal state, waiting for input */
    PARSER_STATE_ESCAPE,     /* Got ESC, waiting for next char */
    PARSER_STATE_CSI,        /* In CSI sequence (ESC [) */
    PARSER_STATE_CSI_MOUSE,  /* In SGR mouse sequence (ESC [ <) */
    PARSER_STATE_SS3,        /* In SS3 sequence (ESC O) */
    PARSER_STATE_UTF8,       /* In UTF-8 multi-byte sequence */
    PARSER_STATE_PASTE,      /* Inside bracketed paste, scanning for ESC[201~ */
    PARSER_STATE_OSC,        /* In OSC string (ESC ]), until BEL or ST */
    PARSER_STATE_STRING,     /* In DCS/APC/PM/SOS (ESC P _ ^ X), until ST */
    PARSER_STATE_STRING_ESC, /* ESC seen inside a string: ST or content */
} ParserState;

/* Bracketed-paste end marker: ESC [ 2 0 1 ~ */
static const unsigned char PASTE_END_MARKER[6] = { 0x1B, '[', '2', '0', '1',
                                                   '~' };

/* A 5522 DATA chunk is up to 4096 raw bytes (~5.5 KiB of base64), and a
 * terminal may chunk bigger than the spec asks; the capture buffer must
 * hold a whole packet. */
#define REPLY_MAX_BYTES  65536
#define REPLY_MAX_QUEUED 32

/* Input parser structure */
struct TuiInputParser
{
    ParserState state;
    /* Buffer for escape sequences. Sized for the longest CSI the parser
     * can use: a kitty key event carrying associated text — 16 params of
     * up to 7 digits each (`1114111`), plus the final byte. A longer
     * sequence is dropped whole rather than half-parsed (the state
     * machine consumes it, stores nothing past the cap, and the final
     * byte's parse sees a truncated param list). */
    unsigned char seq_buf[160];
    int seq_len;
    int utf8_remaining;      /* Remaining bytes in UTF-8 sequence */
    uint32_t utf8_codepoint; /* Accumulated UTF-8 codepoint */

    /* Bracketed-paste accumulator (heap, grows geometrically). */
    unsigned char *paste_buf;
    size_t paste_len;
    size_t paste_cap;
    int paste_match; /* How many bytes of PASTE_END_MARKER matched so far */

    /* Single-slot pending message — feed() can produce one immediate msg
     * plus one queued msg (used to emit PASTE then PASTE_END together). */
    int has_pending;
    TuiMsg pending;

    /* Terminal capability replies (CSI / OSC / DCS / APC captures).
     *
     * These are NOT key input: they are parked for the runtime, which
     * hands them to the probe decoder (terminal_profile.c). The bytes
     * are the sequence payload — '[params final' for CSI, the body for
     * a string sequence, introducer and terminator stripped. Claiming
     * is explicit (see the capture section below), so unsolicited
     * string traffic is dropped rather than queued. */
    unsigned char reply_buf[REPLY_MAX_BYTES];
    size_t reply_len;
    int reply_truncated;
    int reply_claimed; /* a probe is outstanding: queue captures */
    unsigned char *reply_queue[REPLY_MAX_QUEUED];
    size_t reply_qlen[REPLY_MAX_QUEUED];
    int reply_qread, reply_qcount;

    /* OSC 5522 clipboard reassembler (NULL until enabled). */
    TuiClipAsm *clipboard;
    int in_osc; /* the current string was opened by OSC, not DCS/APC/etc. */
};

/* Grow paste_buf to hold at least `needed` bytes. Returns 0 on success,
 * -1 on alloc failure. */
static int paste_buf_grow(TuiInputParser *p, size_t needed)
{
    if (p->paste_cap >= needed)
        return 0;
    size_t new_cap = p->paste_cap > 0 ? p->paste_cap : 256;
    while (new_cap < needed)
        new_cap *= 2;
    unsigned char *new_buf =
        (unsigned char *)realloc(p->paste_buf, new_cap);
    if (!new_buf)
        return -1;
    p->paste_buf = new_buf;
    p->paste_cap = new_cap;
    return 0;
}

/* Append n bytes to paste_buf. Silently drops on alloc failure. */
static void paste_buf_append(TuiInputParser *p, const unsigned char *data,
                             size_t n)
{
    /* Reserve room for an eventual trailing null on emit. */
    if (paste_buf_grow(p, p->paste_len + n + 1) < 0)
        return;
    memcpy(p->paste_buf + p->paste_len, data, n);
    p->paste_len += n;
}

/* ------------------------------------------------------------------ */
/* Terminal capability reply capture                                   */
/* ------------------------------------------------------------------ */

/* A terminal's answer to a capability query arrives on stdin as a CSI,
 * OSC, DCS or APC sequence. None of those is key input: the capture
 * below accumulates the sequence PAYLOAD (CSI introducer and final
 * char kept; string introducer and terminator stripped) and parks it on
 * a small ring, where the runtime picks it up and hands it to the
 * probe decoder (terminal_profile.c).
 *
 * The parser makes no judgement about which reply means what — it only
 * guarantees (a) such sequences are never dispatched to components as
 * key presses, and (b) the bytes survive for whoever is waiting on
 * them. All decoding lives in the probe (terminal_profile.c), because
 * that is where the query grammar lives.
 *
 * Claiming is explicit: only a runtime with an outstanding probe calls
 * tui_input_parser_claim_reply(), so unsolicited string traffic (a
 * terminal echoing OSC 52, an image passthrough, a hostile stream)
 * cannot make the ring grow without bound. Unclaimed captures are
 * dropped. */
static void reply_capture_begin(TuiInputParser *p)
{
    p->reply_len = 0;
    p->reply_truncated = 0;
}

static void reply_capture_byte(TuiInputParser *p, unsigned char c)
{
    if (p->reply_len >= REPLY_MAX_BYTES) {
        p->reply_truncated = 1;
        return;
    }
    p->reply_buf[p->reply_len++] = c;
}

/* Park `len` payload bytes for the runtime. Dropped when no probe has
 * claimed replies, or when the ring is full (one 256-byte read per loop
 * iteration with a drain after each cannot fill 32 slots, but never
 * grow without bound). The payload is copied; the capture buffer stays
 * put for reuse (memory-reuse principle). */
static void reply_queue_payload(TuiInputParser *p, const unsigned char *bytes,
                                size_t len)
{
    if (len == 0)
        return;
    if (!p->reply_claimed)
        return;
    if (p->reply_qcount >= REPLY_MAX_QUEUED) {
        p->reply_qread = 0;
        p->reply_qcount = 0;
    }
    unsigned char *copy = malloc(len + 1);
    if (!copy)
        return;
    memcpy(copy, bytes, len);
    copy[len] = '\0';
    int i = p->reply_qcount++;
    p->reply_queue[i] = copy;
    p->reply_qlen[i] = len;
}

/* Finish a string capture (OSC / DCS / APC): hand the payload over. */
static void reply_capture_finish(TuiInputParser *p)
{
    if (p->reply_len == 0)
        return;
    if (p->reply_truncated)
        return; /* a truncated reply is not decodable */
    reply_queue_payload(p, p->reply_buf, p->reply_len);
    p->reply_len = 0;
}

/* Finish an OSC string. An OSC 5522 payload goes to the clipboard
 * reassembler when it is enabled, never to the probe ring; anything
 * else keeps today's capture-and-park path. Returns 1 when the payload
 * produced a TUI_MSG_CLIPBOARD in *msg. */
static int osc_finish(TuiInputParser *p, TuiMsg *msg)
{
    p->in_osc = 0;
    if (p->clipboard && p->reply_len >= 5 &&
        memcmp(p->reply_buf, "5522;", 5) == 0) {
        TuiClipboardMsg ev;
        memset(&ev, 0, sizeof(ev));
        int got = p->reply_truncated
                      ? tui_clipasm_abort(p->clipboard, &ev)
                      : tui_clipasm_feed(p->clipboard,
                                         (const char *)p->reply_buf,
                                         p->reply_len, &ev);
        p->reply_len = 0;
        p->reply_truncated = 0;
        if (got) {
            *msg = tui_msg_clipboard(&ev);
            return 1;
        }
        return 0;
    }
    reply_capture_finish(p);
    return 0;
}

/* Enable routing of OSC 5522 clipboard replies to the reassembler.
 * Idempotent: a second call keeps the first assembler (and its cap). */
void tui_input_parser_enable_clipboard(TuiInputParser *p, size_t max_bytes)
{
    if (!p || p->clipboard)
        return;
    p->clipboard = tui_clipasm_new(max_bytes);
}

/* Mark that a probe is outstanding: subsequent captures are parked for
 * the runtime instead of dropped. Idempotent. */
void tui_input_parser_claim_reply(TuiInputParser *p)
{
    if (p)
        p->reply_claimed = 1;
}

/* Mark that no probe is outstanding: queued captures are dropped and
 * further captures ignored until claimed again. */
void tui_input_parser_release_reply(TuiInputParser *p)
{
    if (!p)
        return;
    p->reply_claimed = 0;
    while (p->reply_qread < p->reply_qcount)
        free(p->reply_queue[p->reply_qread++]);
    p->reply_qread = 0;
    p->reply_qcount = 0;
}

/* Pull one captured reply. Returns 1 and sets *text (owned by the
 * caller) and *len when one was queued. */
int tui_input_parser_next_reply(TuiInputParser *p, char **text, size_t *len)
{
    if (!p)
        return 0;
    if (p->reply_qread >= p->reply_qcount) {
        /* empty: reset both cursors so the next capture starts at 0 */
        p->reply_qread = 0;
        p->reply_qcount = 0;
        return 0;
    }
    int i = p->reply_qread++;
    if (text)
        *text = (char *)p->reply_queue[i];
    else
        free(p->reply_queue[i]);
    if (len)
        *len = p->reply_qlen[i];
    p->reply_queue[i] = NULL;
    return 1;
}

/* Create a new input parser */
TuiInputParser *tui_input_parser_create(void)
{
    TuiInputParser *parser = (TuiInputParser *)malloc(sizeof(TuiInputParser));
    if (!parser)
        return NULL;

    memset(parser, 0, sizeof(TuiInputParser));
    parser->state = PARSER_STATE_GROUND;
    return parser;
}

/* Free input parser */
void tui_input_parser_free(TuiInputParser *parser)
{
    if (parser) {
        tui_input_parser_release_reply(parser);
        tui_clipasm_free(parser->clipboard);
        free(parser->paste_buf);
        free(parser);
    }
}

int tui_input_parser_pending_escape(const TuiInputParser *parser)
{
    return parser && parser->state == PARSER_STATE_ESCAPE;
}

int tui_input_parser_flush_escape(TuiInputParser *parser, TuiMsg *msg)
{
    if (!msg)
        return 0;
    *msg = tui_msg_none();
    if (!tui_input_parser_pending_escape(parser))
        return 0;
    parser->state = PARSER_STATE_GROUND;
    parser->seq_len = 0;
    *msg = tui_msg_key(TUI_KEY_ESCAPE, 0, TUI_MOD_NONE);
    return 1;
}

/* Reset parser state */
void tui_input_parser_reset(TuiInputParser *parser)
{
    if (!parser)
        return;
    parser->state = PARSER_STATE_GROUND;
    parser->seq_len = 0;
    parser->utf8_remaining = 0;
    parser->utf8_codepoint = 0;
    parser->paste_len = 0;
    parser->paste_match = 0;
    parser->has_pending = 0;
    parser->reply_len = 0;
    parser->reply_truncated = 0;
    parser->in_osc = 0;
    if (parser->clipboard) {
        /* A reset abandons an open transfer; it is not a reply. */
        TuiClipboardMsg ev;
        memset(&ev, 0, sizeof(ev));
        if (tui_clipasm_abort(parser->clipboard, &ev)) {
            free(ev.id);
            free(ev.pw);
            free(ev.mime);
            free(ev.data);
        }
    }
    /* paste_buf retained for reuse across pastes. */
}

/* Is CP a FUNCTIONAL key codepoint rather than text? The kitty keyboard
 * protocol encodes the keys that have no Unicode character of their own
 * — F13 and up, the keypad, the media keys, the lock keys, and the
 * modifier keys THEMSELVES — in the Unicode Private Use Area
 * (57344-63743). None of them is text, so none of them is a rune: the
 * "report all keys as escape codes" flag reports a Shift press as
 * `CSI 57441;2u`, and a consumer that inserts the rune of every
 * printable key would type an invisible PUA codepoint each time the
 * user reached for a capital. Text that really is PUA still arrives as
 * text, in the event's text field: a pure text event is
 * `CSI 0;;<codepoint>u`, and a keypad digit (a PUA key code) carries
 * the digit it typed. */
static int is_functional_key_codepoint(int cp)
{
    return cp >= 0xE000 && cp <= 0xF8FF;
}

/* Parse CSI sequence and return appropriate key message. `parser` is
 * used only to record capability-probe replies (DA1, cell size); a
 * NULL parser (unit tests) simply skips the recording. */
static TuiMsg parse_csi_sequence(TuiInputParser *parser,
                                 const unsigned char *seq, int len)
{
    TuiMsg msg = tui_msg_none();
    int mods = TUI_MOD_NONE;

    if (len == 0)
        return msg;

    /* Parse decimal parameters separated by ';' or ':'.
     * - ';' is the standard CSI parameter separator.
     * - ':' is the sub-parameter separator (used by the Kitty keyboard
     *   protocol, e.g. CSI 65 ; 5 : 3 u for Ctrl+'A' release).
     * The two are NOT the same thing, which is why each param records
     * the separator that opened it: `CSI key;mod:event;text u` carries
     * an event type after a ':' and the associated text after a ';',
     * and a flat array cannot tell them apart (see the 'u' case).
     * A leading '?' (DEC private) is skipped: DA1 is `CSI ? 1 ; 2 ; 4 c`. */
    int params[16] = { 0 };
    char seps[16] = { 0 }; /* seps[i]: the separator that opened params[i] */
    int n_params = 0;
    const char *p = (const char *)seq;
    char final = seq[len - 1];
    char pending_sep = 0; /* the separator awaiting the next param */

    if (*p == '?')
        p++;

    while (n_params < 16) {
        int v = 0;
        int saw_digit = 0;
        while (*p >= '0' && *p <= '9') {
            v = v * 10 + (*p - '0');
            p++;
            saw_digit = 1;
        }
        if (saw_digit) {
            seps[n_params] = pending_sep;
            params[n_params++] = v;
        }
        if (*p == ';' || *p == ':') {
            if (!saw_digit && n_params < 16) {
                /* Empty slot (e.g. ";;3" — leave previous defaults at 0). */
                seps[n_params] = pending_sep;
                params[n_params++] = 0;
            }
            pending_sep = *p;
            p++;
        } else {
            break;
        }
    }

    int param1 = params[0];
    int param2 = params[1];

    /* param2 is the protocol's modifier BIT FIELD plus one — shift 1,
     * alt 2, ctrl 4, super 8, hyper 16, meta 32, caps_lock 64, num_lock
     * 128 — NOT an enumeration of the combinations that were easy to
     * write down. The difference bites: a lock modifier is reported for
     * EVERY key event once the report-all flag is on (that flag is what
     * makes Shift+Enter tellable from Enter), so a user with Num Lock
     * on sends `CSI 13;130u` for Shift+Enter — a value outside any
     * hand-written table, which read as NO modifiers and turned the
     * newline back into a submit (and Ctrl+Shift+key into a plain
     * letter). The locks are keyboard STATE, not modifiers: they are
     * masked off. Super, hyper and meta have one flag here
     * (TUI_MOD_META). */
    int bits = param2 > 0 ? param2 - 1 : 0;
    if (bits & 1)
        mods |= TUI_MOD_SHIFT;
    if (bits & 2)
        mods |= TUI_MOD_ALT;
    if (bits & 4)
        mods |= TUI_MOD_CTRL;
    if (bits & (8 | 16 | 32))
        mods |= TUI_MOD_META;

    /* SGR mouse sequences reach parse_sgr_mouse_sequence instead. `c`
     * (DA1, XTVERSION-class capability) and `t` (cell/character size)
     * are capability replies: not key input, and neither is the kitty
     * keyboard flags answer (`CSI ? <flags> u` — told apart from a key
     * event by its `?`; a key is `CSI <code> u`) nor the DECRQM answer
     * (`CSI ? 5522 ; Ps $ y`, final `y` with `$` before it and a
     * leading `?`). When a probe has claimed replies, park the raw
     * sequence (introducer + final, no ESC) for the decoder — including
     * any unrecognized `c`/`t` reply, so the profile is built from what
     * the terminal actually said. */
    int is_reply = (final == 'c' || final == 't' ||
                    (final == 'u' && seq[0] == '?') ||
                    (final == 'y' && seq[0] == '?'));
    if (is_reply) {
        if (parser && parser->reply_claimed) {
            char payload[64];
            int n = snprintf(payload, sizeof(payload), "[%s", (char *)seq);
            if (n > 0 && (size_t)n < sizeof(payload))
                reply_queue_payload(parser, (const unsigned char *)payload,
                                    (size_t)n);
        }
        return tui_msg_none();
    }

    /* Map final character to key */
    switch (final) {
    case 'A':
        return tui_msg_key(TUI_KEY_UP, 0, mods);
    case 'B':
        return tui_msg_key(TUI_KEY_DOWN, 0, mods);
    case 'C':
        return tui_msg_key(TUI_KEY_RIGHT, 0, mods);
    case 'D':
        return tui_msg_key(TUI_KEY_LEFT, 0, mods);
    case 'H':
        return tui_msg_key(TUI_KEY_HOME, 0, mods);
    case 'F':
        return tui_msg_key(TUI_KEY_END, 0, mods);
    case '~':
        /* Extended keys: ESC[1~ = Home, ESC[2~ = Insert, etc */
        switch (param1) {
        case 1:
            return tui_msg_key(TUI_KEY_HOME, 0, mods);
        case 2:
            return tui_msg_key(TUI_KEY_INSERT, 0, mods);
        case 3:
            return tui_msg_key(TUI_KEY_DELETE, 0, mods);
        case 4:
            return tui_msg_key(TUI_KEY_END, 0, mods);
        case 5:
            return tui_msg_key(TUI_KEY_PAGE_UP, 0, mods);
        case 6:
            return tui_msg_key(TUI_KEY_PAGE_DOWN, 0, mods);
        case 15:
            return tui_msg_key(TUI_KEY_F5, 0, mods);
        case 17:
            return tui_msg_key(TUI_KEY_F6, 0, mods);
        case 18:
            return tui_msg_key(TUI_KEY_F7, 0, mods);
        case 19:
            return tui_msg_key(TUI_KEY_F8, 0, mods);
        case 20:
            return tui_msg_key(TUI_KEY_F9, 0, mods);
        case 21:
            return tui_msg_key(TUI_KEY_F10, 0, mods);
        case 23:
            return tui_msg_key(TUI_KEY_F11, 0, mods);
        case 24:
            return tui_msg_key(TUI_KEY_F12, 0, mods);
        }
        break;
    case 'P':
        return tui_msg_key(TUI_KEY_F1, 0, mods);
    case 'Q':
        return tui_msg_key(TUI_KEY_F2, 0, mods);
    case 'R':
        return tui_msg_key(TUI_KEY_F3, 0, mods);
    case 'S':
        return tui_msg_key(TUI_KEY_F4, 0, mods);
    case 'Z':
        /* xterm legacy Shift+Tab: CSI Z */
        return tui_msg_key(TUI_KEY_TAB, 0, mods | TUI_MOD_SHIFT);
    case 'u':
    {
        /* CSI u — Kitty keyboard protocol.
         *   CSI codepoint ; modifiers : event-type ; text u
         * event-type: 1=press (default), 2=repeat, 3=release.
         * Repeat folds into PRESS to match Bubbletea v2's KeyMsg shape.
         * The event type is a SUB-PARAMETER (after ':'), which is why
         * the ';' and ':' separators are tracked apart: without that,
         * `CSI 97;2;3u` (text = 3) would read as a release. */
        TuiKeyAction action =
            (n_params > 2 && seps[2] == ':' && params[2] == 3)
                ? TUI_KEY_ACTION_RELEASE
                : TUI_KEY_ACTION_PRESS;

        /* Ctrl+C and Ctrl+D keep their verdicts here. The legacy path
         * reads them from the control BYTES (0x03 / 0x04), which flag 1
         * stops sending: without this, enabling the protocol would
         * silently turn "interrupt" and "end of input" into ordinary
         * ctrl+letter presses. A key's meaning must not depend on its
         * encoding. Alt is a real distinction under the protocol, so it
         * is excluded — alt+ctrl+c is not a quit. */
        if ((mods & TUI_MOD_CTRL) && !(mods & TUI_MOD_ALT)) {
            if (param1 == 'c' || param1 == 'C')
                return tui_msg_interrupt();
            if (param1 == 'd' || param1 == 'D')
                return tui_msg_eof();
        }

        /* Associated text (the "report associated text" flag): the field
         * opened by the first ';' past the modifier field — one
         * codepoint, or several ':'-separated ones when the key produced
         * a grapheme (a dead key plus its base, an IME result). A
         * control code is not text and ends the field. */
        char text[TUI_KEY_TEXT_MAX];
        int text_len = 0;
        uint32_t text_first = 0;
        for (int i = 2; i < n_params; i++) {
            if (seps[i] != ';')
                continue;
            for (int j = i; j < n_params; j++) {
                if (j > i && seps[j] != ':')
                    break;
                uint32_t cp = (uint32_t)params[j];
                if (cp < 0x20)
                    break;
                char enc[5];
                int n = tui_utf8_encode(cp, enc);
                if (text_len + n > TUI_KEY_TEXT_MAX)
                    break; /* a key event's text is a grapheme, not a
                            * paragraph: the buffer is bounded */
                memcpy(text + text_len, enc, (size_t)n);
                if (text_len == 0)
                    text_first = cp;
                text_len += n;
            }
            break;
        }

        int key_code = TUI_KEY_NONE;
        uint32_t rune = 0;
        if (param1 == 13)
            key_code = TUI_KEY_ENTER;
        else if (param1 == 9)
            key_code = TUI_KEY_TAB;
        else if (param1 == 27)
            key_code = TUI_KEY_ESCAPE;
        else if (param1 == 127)
            key_code = TUI_KEY_BACKSPACE;
        else if (is_functional_key_codepoint(param1) && text_len == 0)
            /* A FUNCTIONAL key that produced no text — the modifier
             * keys themselves, the lock keys, F13 and up — is not text,
             * and nacre has no code for it: dropping it is what keeps a
             * Shift press (reported by the report-all flag) out of the
             * input. A functional key that DID produce text keeps it: a
             * keypad digit with Num Lock on is a PUA key code whose
             * text is the digit, and the text field below is what it
             * typed. */
            break;
        else if (param1 >= 0x20)
            rune = (uint32_t)param1;
        else if (text_len == 0)
            break; /* Unrecognized — and no text to fall back on. */

        /* A text key's associated text is what the key produced, so it
         * outranks the key code — which is the UNSHIFTED key (97 for
         * shift+a, whose text is "A") — and its first codepoint is also
         * the rune, so a consumer that reads only `rune` still gets the
         * common single-codepoint case right. A special key keeps its
         * code: the spec excludes control codes from associated text,
         * so a text field there is not a character. */
        int is_text_key = (key_code == TUI_KEY_NONE && text_len > 0);
        if (is_text_key)
            rune = text_first;

        TuiMsg km = tui_msg_key(key_code, rune, mods);
        km.data.key.action = action;
        if (is_text_key) {
            memcpy(km.data.key.text, text, (size_t)text_len);
            km.data.key.text_len = text_len;
        }
        return km;
    }
    }

    return msg;
}

/* Parse SS3 sequence (ESC O) */
static TuiMsg parse_ss3_sequence(unsigned char c)
{
    switch (c) {
    case 'A':
        return tui_msg_key(TUI_KEY_UP, 0, TUI_MOD_NONE);
    case 'B':
        return tui_msg_key(TUI_KEY_DOWN, 0, TUI_MOD_NONE);
    case 'C':
        return tui_msg_key(TUI_KEY_RIGHT, 0, TUI_MOD_NONE);
    case 'D':
        return tui_msg_key(TUI_KEY_LEFT, 0, TUI_MOD_NONE);
    case 'H':
        return tui_msg_key(TUI_KEY_HOME, 0, TUI_MOD_NONE);
    case 'F':
        return tui_msg_key(TUI_KEY_END, 0, TUI_MOD_NONE);
    case 'P':
        return tui_msg_key(TUI_KEY_F1, 0, TUI_MOD_NONE);
    case 'Q':
        return tui_msg_key(TUI_KEY_F2, 0, TUI_MOD_NONE);
    case 'R':
        return tui_msg_key(TUI_KEY_F3, 0, TUI_MOD_NONE);
    case 'S':
        return tui_msg_key(TUI_KEY_F4, 0, TUI_MOD_NONE);
    default:
        return tui_msg_none();
    }
}

/* Parse SGR mouse sequence: <Cb;Cx;CyM or <Cb;Cx;Cym
 * Where Cb = button code, Cx = column, Cy = row
 * M = press, m = release
 */
static TuiMsg parse_sgr_mouse_sequence(const unsigned char *seq, int len)
{
    if (len < 5) /* Minimum: "0;1;1M" */
        return tui_msg_none();

    int button = 0, col = 0, row = 0;
    const char *p = (const char *)seq;
    char final = seq[len - 1];

    /* Parse button code */
    while (*p >= '0' && *p <= '9') {
        button = button * 10 + (*p - '0');
        p++;
    }
    if (*p != ';')
        return tui_msg_none();
    p++;

    /* Parse column */
    while (*p >= '0' && *p <= '9') {
        col = col * 10 + (*p - '0');
        p++;
    }
    if (*p != ';')
        return tui_msg_none();
    p++;

    /* Parse row */
    while (*p >= '0' && *p <= '9') {
        row = row * 10 + (*p - '0');
        p++;
    }

    /* Determine action from final character */
    TuiMouseAction action;
    if (final == 'M') {
        action = TUI_MOUSE_ACTION_PRESS;
    } else if (final == 'm') {
        action = TUI_MOUSE_ACTION_RELEASE;
    } else {
        return tui_msg_none();
    }

    /* Decode button code:
     *   bits 0-1: button (0=L, 1=M, 2=R, 3=release/no-button)
     *   bit  2 (4):  Shift
     *   bit  3 (8):  Meta/Alt
     *   bit  4 (16): Ctrl
     *   bit  5 (32): motion event flag
     *   bit  6 (64): wheel/extra block (bits 0-1 give wheel direction)
     */
    int mods = 0;
    if (button & 4)
        mods |= TUI_MOD_SHIFT;
    if (button & 8)
        mods |= TUI_MOD_META;
    if (button & 16)
        mods |= TUI_MOD_CTRL;

    int motion = (button & 32) != 0;
    int wheel = (button & 64) != 0;
    int btn_low = button & 3;

    TuiMouseButton mouse_button;
    if (wheel) {
        /* 64=up, 65=down, 66=left, 67=right */
        if (btn_low == 0)
            mouse_button = TUI_MOUSE_WHEEL_UP;
        else if (btn_low == 1)
            mouse_button = TUI_MOUSE_WHEEL_DOWN;
        else if (btn_low == 2)
            mouse_button = TUI_MOUSE_WHEEL_LEFT;
        else
            mouse_button = TUI_MOUSE_WHEEL_RIGHT;
    } else {
        if (btn_low == 0)
            mouse_button = TUI_MOUSE_LEFT;
        else if (btn_low == 1)
            mouse_button = TUI_MOUSE_MIDDLE;
        else if (btn_low == 2)
            mouse_button = TUI_MOUSE_RIGHT;
        else
            mouse_button = TUI_MOUSE_RELEASE;

        if (motion)
            action = TUI_MOUSE_ACTION_MOTION;
    }

    return tui_msg_mouse(mouse_button, action, col, row, mods);
}

/* Parse a single byte and return message if complete */
int tui_input_parser_feed(TuiInputParser *parser, unsigned char byte,
                          TuiMsg *msg)
{
    if (!parser || !msg)
        return 0;

    *msg = tui_msg_none();

    switch (parser->state) {
    case PARSER_STATE_GROUND:
        if (byte == 0x1B) {
            /* ESC - start escape sequence */
            parser->state = PARSER_STATE_ESCAPE;
            parser->seq_len = 0;
            return 0;
        } else if (byte < 0x20) {
            /* Control character */
            switch (byte) {
            case 0x00: /* Ctrl+Space (NUL) */
                *msg = tui_msg_key(TUI_KEY_NONE, ' ', TUI_MOD_CTRL);
                return 1;
            case 0x03: /* Ctrl+C (ETX) — interrupt */
                *msg = tui_msg_interrupt();
                return 1;
            case 0x04: /* Ctrl+D (EOT) — EOF */
                *msg = tui_msg_eof();
                return 1;
            case 0x0D: /* CR */
                *msg = tui_msg_key(TUI_KEY_ENTER, 0, TUI_MOD_NONE);
                return 1;
            case 0x09: /* Tab */
                *msg = tui_msg_key(TUI_KEY_TAB, 0, TUI_MOD_NONE);
                return 1;
            case 0x08: /* BS (Ctrl+H) */
                *msg = tui_msg_key(TUI_KEY_BACKSPACE, 0, TUI_MOD_NONE);
                return 1;
            case 0x1F: /* Ctrl+_ */
                *msg = tui_msg_key(TUI_KEY_NONE, '_', TUI_MOD_CTRL);
                return 1;
            default:
                /* Ctrl+letter */
                if (byte >= 1 && byte <= 26) {
                    *msg = tui_msg_key(TUI_KEY_NONE, 'a' + byte - 1, TUI_MOD_CTRL);
                    return 1;
                }
                return 0;
            }
        } else if (byte == 0x7F) {
            /* DEL - backspace on most terminals */
            *msg = tui_msg_key(TUI_KEY_BACKSPACE, 0, TUI_MOD_NONE);
            return 1;
        } else if ((byte & 0x80) == 0) {
            /* ASCII character */
            *msg = tui_msg_char(byte, TUI_MOD_NONE);
            return 1;
        } else if ((byte & 0xE0) == 0xC0) {
            /* UTF-8 2-byte sequence start */
            parser->state = PARSER_STATE_UTF8;
            parser->utf8_remaining = 1;
            parser->utf8_codepoint = byte & 0x1F;
            return 0;
        } else if ((byte & 0xF0) == 0xE0) {
            /* UTF-8 3-byte sequence start */
            parser->state = PARSER_STATE_UTF8;
            parser->utf8_remaining = 2;
            parser->utf8_codepoint = byte & 0x0F;
            return 0;
        } else if ((byte & 0xF8) == 0xF0) {
            /* UTF-8 4-byte sequence start */
            parser->state = PARSER_STATE_UTF8;
            parser->utf8_remaining = 3;
            parser->utf8_codepoint = byte & 0x07;
            return 0;
        }
        break;

    case PARSER_STATE_ESCAPE:
        if (byte == '[') {
            /* CSI sequence */
            parser->state = PARSER_STATE_CSI;
            parser->seq_len = 0;
            return 0;
        } else if (byte == 'O') {
            /* SS3 sequence */
            parser->state = PARSER_STATE_SS3;
            return 0;
        } else if (byte == ']') {
            /* OSC string — not key input; parked for a capability probe */
            reply_capture_begin(parser);
            parser->in_osc = 1;
            parser->state = PARSER_STATE_OSC;
            return 0;
        } else if (byte == 'P' || byte == '_' || byte == '^' || byte == 'X') {
            /* DCS / APC / PM / SOS string — same treatment. The
             * introducer is dropped; the payload starts with the next
             * byte (kitty's "G", XTVERSION's ">"). */
            reply_capture_begin(parser);
            parser->in_osc = 0;
            parser->state = PARSER_STATE_STRING;
            return 0;
        } else if (byte == 0x7F || byte == 0x08) {
            /* ESC DEL — Option+Backspace in iTerm2 ("Natural Text
             * Editing") and Terminal.app with Option-as-Meta. Without this
             * it reads as a bare ESC (clearing the mark) followed by a
             * plain DEL (one char deleted). Under the kitty protocol the
             * same chord arrives as `CSI 127;3u`, which already yields
             * BACKSPACE+ALT. */
            parser->state = PARSER_STATE_GROUND;
            *msg = tui_msg_key(TUI_KEY_BACKSPACE, 0, TUI_MOD_ALT);
            return 1;
        } else if (byte == '\\') {
            /* ESC \ is ST (String Terminator) with no string open — the
             * tail of a reply whose payload was dropped (unclaimed,
             * truncated) or a console that let the terminator through.
             * It is not Alt+'\\': an ST is never printable, and typing
             * one must never insert a backslash into the input line. */
            parser->state = PARSER_STATE_GROUND;
            return 0;
        } else {
            /* Alt+key or unknown sequence */
            parser->state = PARSER_STATE_GROUND;
            if (byte >= 0x20 && byte < 0x7F) {
                *msg = tui_msg_char(byte, TUI_MOD_ALT);
                return 1;
            }
            /* Treat bare ESC as escape key */
            *msg = tui_msg_key(TUI_KEY_ESCAPE, 0, TUI_MOD_NONE);
            return 1;
        }
        break;

    case PARSER_STATE_CSI:
        /* Check for SGR mouse sequence: ESC [ < ... */
        if (parser->seq_len == 0 && byte == '<') {
            parser->state = PARSER_STATE_CSI_MOUSE;
            parser->seq_len = 0;
            return 0;
        }
        if (parser->seq_len < (int)sizeof(parser->seq_buf) - 1) {
            parser->seq_buf[parser->seq_len++] = byte;
        }
        /* CSI sequences end with a byte in range 0x40-0x7E */
        if (byte >= 0x40 && byte <= 0x7E) {
            parser->seq_buf[parser->seq_len] = '\0';

            /* Bracketed-paste start: ESC [ 2 0 0 ~ */
            if (byte == '~' && parser->seq_len == 4 &&
                parser->seq_buf[0] == '2' && parser->seq_buf[1] == '0' &&
                parser->seq_buf[2] == '0') {
                *msg = tui_msg_paste_start();
                parser->state = PARSER_STATE_PASTE;
                parser->paste_len = 0;
                parser->paste_match = 0;
                return 1;
            }
            /* Stray paste-end (ESC [ 2 0 1 ~) outside PASTE state — ignore. */
            if (byte == '~' && parser->seq_len == 4 &&
                parser->seq_buf[0] == '2' && parser->seq_buf[1] == '0' &&
                parser->seq_buf[2] == '1') {
                parser->state = PARSER_STATE_GROUND;
                return 0;
            }

            *msg = parse_csi_sequence(parser, parser->seq_buf, parser->seq_len);
            parser->state = PARSER_STATE_GROUND;
            return msg->type != TUI_MSG_NONE;
        }
        return 0;

    case PARSER_STATE_CSI_MOUSE:
        if (parser->seq_len < (int)sizeof(parser->seq_buf) - 1) {
            parser->seq_buf[parser->seq_len++] = byte;
        }
        /* SGR mouse sequences end with 'M' (press) or 'm' (release) */
        if (byte == 'M' || byte == 'm') {
            parser->seq_buf[parser->seq_len] = '\0';
            *msg = parse_sgr_mouse_sequence(parser->seq_buf, parser->seq_len);
            parser->state = PARSER_STATE_GROUND;
            return msg->type != TUI_MSG_NONE;
        }
        return 0;

    case PARSER_STATE_SS3:
        *msg = parse_ss3_sequence(byte);
        parser->state = PARSER_STATE_GROUND;
        return msg->type != TUI_MSG_NONE;

    case PARSER_STATE_OSC:
        /* OSC payload until BEL or ST (ESC \). */
        if (byte == 0x07) {
            parser->state = PARSER_STATE_GROUND;
            return osc_finish(parser, msg);
        }
        if (byte == 0x1B) {
            parser->state = PARSER_STATE_STRING_ESC;
            return 0;
        }
        reply_capture_byte(parser, byte);
        return 0;

    case PARSER_STATE_STRING:
        /* DCS/APC/PM/SOS payload until ST. */
        if (byte == 0x1B) {
            parser->state = PARSER_STATE_STRING_ESC;
            return 0;
        }
        reply_capture_byte(parser, byte);
        return 0;

    case PARSER_STATE_STRING_ESC:
        /* ESC inside a string: ST ("\\") ends it; anything else is
         * content (an ESC byte and its follower belong to the payload).
         * Re-dispatching the follower through the string state keeps
         * that decision in one place. */
        if (byte == '\\') {
            parser->state = PARSER_STATE_GROUND;
            if (parser->in_osc)
                return osc_finish(parser, msg);
            reply_capture_finish(parser);
            return 0;
        }
        reply_capture_byte(parser, 0x1B);
        parser->state = PARSER_STATE_STRING;
        return tui_input_parser_feed(parser, byte, msg);

    case PARSER_STATE_UTF8:
        if ((byte & 0xC0) != 0x80) {
            /* Invalid UTF-8 continuation, reset */
            parser->state = PARSER_STATE_GROUND;
            return 0;
        }
        parser->utf8_codepoint = (parser->utf8_codepoint << 6) | (byte & 0x3F);
        parser->utf8_remaining--;
        if (parser->utf8_remaining == 0) {
            parser->state = PARSER_STATE_GROUND;
            *msg = tui_msg_char(parser->utf8_codepoint, TUI_MOD_NONE);
            return 1;
        }
        return 0;

    case PARSER_STATE_PASTE:
        /* Scan for the 6-byte PASTE_END_MARKER while accumulating data.
         * Bytes that match a prefix of the marker are held back; if the
         * match later breaks, the held bytes are flushed to paste_buf. */
        if (byte == PASTE_END_MARKER[parser->paste_match]) {
            parser->paste_match++;
            if (parser->paste_match == 6) {
                /* Marker complete — emit PASTE now, queue PASTE_END. */
                parser->state = PARSER_STATE_GROUND;
                parser->paste_match = 0;

                /* Ensure non-NULL buffer with room for null terminator. */
                if (paste_buf_grow(parser, parser->paste_len + 1) == 0 &&
                    parser->paste_buf) {
                    parser->paste_buf[parser->paste_len] = '\0';
                }

                *msg = tui_msg_paste((char *)parser->paste_buf,
                                     parser->paste_len);
                parser->paste_buf = NULL;
                parser->paste_cap = 0;
                parser->paste_len = 0;

                parser->pending = tui_msg_paste_end();
                parser->has_pending = 1;
                return 1;
            }
            return 0;
        } else {
            /* Mismatch — flush any partial-match bytes as paste data. */
            if (parser->paste_match > 0) {
                paste_buf_append(parser, PASTE_END_MARKER,
                                 (size_t)parser->paste_match);
                parser->paste_match = 0;
            }
            /* The current byte might itself start a new match. */
            if (byte == PASTE_END_MARKER[0]) {
                parser->paste_match = 1;
            } else {
                paste_buf_append(parser, &byte, 1);
            }
            return 0;
        }
    }

    return 0;
}

/* Parse input bytes and return messages */
int tui_input_parser_parse(TuiInputParser *parser, const unsigned char *input,
                           size_t input_len, TuiMsg *msgs, int max_msgs)
{
    if (!parser || !input || !msgs || max_msgs <= 0)
        return 0;

    int count = 0;

    /* Drain any pending msg from a previous call (e.g. PASTE_END left over
     * after PASTE filled the output array on the prior parse). */
    if (parser->has_pending && count < max_msgs) {
        msgs[count++] = parser->pending;
        parser->has_pending = 0;
    }

    for (size_t i = 0; i < input_len && count < max_msgs; i++) {
        TuiMsg msg;
        if (tui_input_parser_feed(parser, input[i], &msg)) {
            msgs[count++] = msg;
            /* feed() may have queued one follow-up (e.g. PASTE_END after
             * PASTE). Drain it now so caller sees both this batch. */
            if (parser->has_pending && count < max_msgs) {
                msgs[count++] = parser->pending;
                parser->has_pending = 0;
            }
        }
    }

    return count;
}
