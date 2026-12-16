/* msg.h - Message types for nacre TUI library
 *
 * Messages represent events in the Elm Architecture. The Update function
 * receives messages and produces new state plus optional commands.
 */

#ifndef NACRE_MSG_H
#define NACRE_MSG_H

#include <stdint.h>

/* Message type enumeration */
typedef enum
{
    TUI_MSG_NONE = 0,           /* No message / null message */
    TUI_MSG_KEY_PRESS,          /* Key press event */
    TUI_MSG_MOUSE,              /* Mouse event */
    TUI_MSG_WINDOW_SIZE,        /* Terminal window size changed */
    TUI_MSG_FOCUS,              /* Component gained focus */
    TUI_MSG_BLUR,               /* Component lost focus */
    TUI_MSG_LINE_SUBMIT,        /* Line submitted (Enter pressed in single-line mode) */
    TUI_MSG_EOF,                /* End of input (Ctrl+D) — a textinput deletes the
                                 * character under the cursor; quitting is the app's call */
    TUI_MSG_INTERRUPT,          /* Ctrl+C — interrupt current operation */
    TUI_MSG_PASTE_START,        /* Bracketed paste begins (no payload) */
    TUI_MSG_PASTE,              /* Bracketed paste payload */
    TUI_MSG_PASTE_END,          /* Bracketed paste ends (no payload) */
    TUI_MSG_STREAM_DELTA,       /* Streamed transcript delta (stream_id + text) */
    TUI_MSG_STREAM_TEXT,        /* Raw transcript entry, system stream (id < 0) */
    TUI_MSG_STREAM_IMAGE,       /* Whole image unit for a user stream (stream_id + text) */
    TUI_MSG_STREAM_END,         /* Stream finished (stream_id) */
    TUI_MSG_TRANSCRIPT_SUBMIT,  /* User line submitted (finalizes LIVE blocks) */
    TUI_MSG_TRANSCRIPT_CLEAR,   /* New chat (resets the transcript) */
    TUI_MSG_CLIPBOARD,          /* Terminal clipboard paste event / read reply */
    TUI_MSG_CUSTOM_BASE = 1000, /* Base for application-defined messages */
} TuiMsgType;

/* Modifier key flags */
typedef enum
{
    TUI_MOD_NONE = 0,
    TUI_MOD_CTRL = 1 << 0,
    TUI_MOD_ALT = 1 << 1,
    TUI_MOD_SHIFT = 1 << 2,
    TUI_MOD_META = 1 << 3,
} TuiKeyMod;

/* Key event action — press vs release.
 *
 * TUI_KEY_ACTION_PRESS is the default and what most apps want; release
 * events only arrive when the consumer enables the Kitty keyboard
 * protocol (set TuiView.kbd_enhancements = TUI_KBD_KITTY) and the
 * terminal supports it. Repeat events are folded into PRESS to match
 * Bubbletea v2's KeyMsg semantics. */
typedef enum
{
    TUI_KEY_ACTION_PRESS = 0,
    TUI_KEY_ACTION_RELEASE,
} TuiKeyAction;

/* Mouse button codes (SGR extended mode) */
typedef enum
{
    TUI_MOUSE_LEFT = 0,
    TUI_MOUSE_MIDDLE = 1,
    TUI_MOUSE_RIGHT = 2,
    TUI_MOUSE_RELEASE = 3, /* Button release (no specific button) */
    TUI_MOUSE_WHEEL_UP = 64,
    TUI_MOUSE_WHEEL_DOWN = 65,
    TUI_MOUSE_WHEEL_LEFT = 66,
    TUI_MOUSE_WHEEL_RIGHT = 67,
} TuiMouseButton;

/* Mouse action types */
typedef enum
{
    TUI_MOUSE_ACTION_PRESS,
    TUI_MOUSE_ACTION_RELEASE,
    TUI_MOUSE_ACTION_MOTION,
} TuiMouseAction;

/* Mouse message data */
typedef struct
{
    TuiMouseButton button;
    TuiMouseAction action;
    int col;  /* 1-indexed column */
    int row;  /* 1-indexed row */
    int mods; /* Modifier flags (TuiKeyMod) */
} TuiMouseMsg;

/* Special key codes (non-printable keys) */
typedef enum
{
    TUI_KEY_NONE = 0,
    TUI_KEY_ENTER = 1,
    TUI_KEY_TAB = 2,
    TUI_KEY_BACKSPACE = 3,
    TUI_KEY_DELETE = 4,
    TUI_KEY_INSERT = 5,
    TUI_KEY_HOME = 6,
    TUI_KEY_END = 7,
    TUI_KEY_PAGE_UP = 8,
    TUI_KEY_PAGE_DOWN = 9,
    TUI_KEY_UP = 10,
    TUI_KEY_DOWN = 11,
    TUI_KEY_LEFT = 12,
    TUI_KEY_RIGHT = 13,
    TUI_KEY_ESCAPE = 14,
    TUI_KEY_F1 = 15,
    TUI_KEY_F2 = 16,
    TUI_KEY_F3 = 17,
    TUI_KEY_F4 = 18,
    TUI_KEY_F5 = 19,
    TUI_KEY_F6 = 20,
    TUI_KEY_F7 = 21,
    TUI_KEY_F8 = 22,
    TUI_KEY_F9 = 23,
    TUI_KEY_F10 = 24,
    TUI_KEY_F11 = 25,
    TUI_KEY_F12 = 26,
} TuiKeyCode;

/* Key press message data.
 *
 * `rune` is the key's character. When the terminal reports the text a
 * key PRODUCED — the kitty protocol's "report associated text" flag —
 * that text is carried here too, because the key code alone is the
 * UNSHIFTED key (`CSI 97;2;65u` is shift+a, whose text is "A") and can
 * be more than one codepoint (a dead key plus its base, an IME result).
 * `text_len` is 0 when the terminal reported none: every legacy
 * encoding, and a protocol terminal that does not implement the flag —
 * then `rune` is all the app has.
 *
 * The buffer is inline and bounded on purpose: a key message is copied
 * by value on every event, so a heap payload would be one malloc per
 * keystroke, and a key event's text is a grapheme, not a paragraph. */
#define TUI_KEY_TEXT_MAX 32

typedef struct
{
    int key;             /* Special key code (TuiKeyCode) or 0 for regular char */
    uint32_t rune;       /* Unicode codepoint for regular characters */
    int mods;            /* Modifier flags (TuiKeyMod) */
    TuiKeyAction action; /* Press (default) vs release */

    char text[TUI_KEY_TEXT_MAX]; /* the text the key produced (see above) */
    int text_len;                /* bytes in `text`; 0 = not reported */
} TuiKeyMsg;

/* Window size message data */
typedef struct
{
    int width;
    int height;
} TuiWindowSizeMsg;

#include <stddef.h> /* size_t */

/* Bracketed-paste payload.
 *
 * Memory ownership: text is heap-allocated and owned by the message. The
 * runtime calls tui_msg_free() on each TuiMsg after dispatch, which frees
 * text. If a component needs the text beyond its own update() call, it
 * must copy the bytes. */
typedef struct
{
    char *text; /* UTF-8 paste payload (also null-terminated for convenience) */
    size_t len; /* Byte length, not counting trailing null */
} TuiPasteMsg;

/* How a byte stream's bytes are READ (TUI_MSG_STREAM_TEXT; see
 * tui_msg_stream_text in stream.h for what each reading does).
 *
 * The reading belongs to the PRODUCER of the bytes, not to the stream, so
 * it rides the message: the system stream is shared by everything the app
 * prints, and prose written by a tool panel and a child process's terminal
 * output are read differently. */
typedef enum
{
    TUI_STREAM_LINES = 0, /* a bare CR ends the row: prose, tool panels */
    TUI_STREAM_TERMINAL,  /* a bare CR is a carriage return: it replaces
                           * the open row, as a terminal would */
} TuiStreamReading;

/* Stream message payload (TUI_MSG_STREAM_DELTA / TUI_MSG_STREAM_TEXT).
 *
 * Memory ownership: stream text is heap-allocated and owned by the
 * message; tui_msg_free() frees it. Constructors copy, so the caller's
 * buffer may be transient (agent callbacks hand out borrowed bytes
 * that die before a posted message is dispatched). */
typedef struct
{
    int stream_id; /* user stream index, or -1 for the system stream */
    char *text;    /* owned; also null-terminated for convenience */
    size_t len;
    TuiStreamReading reading; /* TUI_MSG_STREAM_TEXT only; TUI_STREAM_LINES
                               * from every other constructor */
} TuiStreamMsg;

/* Transcript submit payload (TUI_MSG_TRANSCRIPT_SUBMIT). Owned like
 * TuiStreamMsg.text. */
typedef struct
{
    char *text; /* owned; also null-terminated for convenience */
    size_t len;
} TuiSubmitMsg;

/* Terminal clipboard event (OSC 5522; TUI_MSG_CLIPBOARD).
 *
 * A paste event (or an explicit read reply) completes as one message:
 * a TYPES list, one DATA chunk stream, or an ERROR status. Strings are
 * heap-allocated and owned by the message; tui_msg_free() frees them. */
typedef enum
{
    TUI_CLIP_TYPES = 1,
    TUI_CLIP_DATA,
    TUI_CLIP_ERROR,
} TuiClipboardKind;

typedef struct
{
    TuiClipboardKind kind;
    int primary; /* loc=primary was seen */
    char *id;    /* owned or NULL */
    char *pw;    /* owned or NULL: the paste event's one-time password */
    char *mime;  /* owned; DATA only, else NULL */
    char *data;  /* owned, NUL-terminated: DATA bytes | TYPES list (trailing
                  * \n removed) | ERROR status text */
    size_t len;  /* byte length of data, not counting the NUL */
} TuiClipboardMsg;

/* Main message structure (tagged union) */
typedef struct
{
    TuiMsgType type;
    union
    {
        TuiKeyMsg key;
        TuiMouseMsg mouse;
        TuiWindowSizeMsg size;
        TuiPasteMsg paste;
        TuiStreamMsg stream;  /* TUI_MSG_STREAM_DELTA / _TEXT / _IMAGE / _END */
        TuiSubmitMsg submit;  /* TUI_MSG_TRANSCRIPT_SUBMIT */
        TuiClipboardMsg clip; /* TUI_MSG_CLIPBOARD */
        void *custom;         /* For application-defined message data */
    } data;
} TuiMsg;

/* Message constructor functions */

/* Create a null/empty message */
TuiMsg tui_msg_none(void);

/* Create a key press message with special key code */
TuiMsg tui_msg_key(int key, uint32_t rune, int mods);

/* Create a key release message — same shape as tui_msg_key but with
 * action = TUI_KEY_ACTION_RELEASE. Only emitted by the parser when the
 * Kitty keyboard protocol is in use. */
TuiMsg tui_msg_key_release(int key, uint32_t rune, int mods);

/* Create a key press message for a regular character */
TuiMsg tui_msg_char(uint32_t rune, int mods);

/* Create a window size message */
TuiMsg tui_msg_window_size(int width, int height);

/* Create a focus message */
TuiMsg tui_msg_focus(void);

/* Create a blur message */
TuiMsg tui_msg_blur(void);

/* Create an interrupt message (Ctrl+C) */
TuiMsg tui_msg_interrupt(void);

/* Create an EOF message (Ctrl+D, EOT). The textinput's reading of it is
 * readline's delete-char: the character under the cursor goes, and the
 * component never decides to quit — what an end of input MEANS (a shell
 * exits, a MUD client never leaves a session) is the app's call. */
TuiMsg tui_msg_eof(void);

/* Create a custom message */
TuiMsg tui_msg_custom(int type, void *data);

/* Create a mouse message */
TuiMsg tui_msg_mouse(TuiMouseButton button, TuiMouseAction action, int col,
                     int row, int mods);

/* Create a paste-start message (no payload) */
TuiMsg tui_msg_paste_start(void);

/* Create a paste message. Takes ownership of `text`; tui_msg_free() will
 * free it. `text` must be heap-allocated (malloc/realloc). */
TuiMsg tui_msg_paste(char *text, size_t len);

/* Create a paste-end message (no payload) */
TuiMsg tui_msg_paste_end(void);

/* Create a clipboard event message. Takes ownership of every string in
 * `m` (id, pw, mime, data); tui_msg_free() frees them. */
TuiMsg tui_msg_clipboard(const TuiClipboardMsg *m);

/* Create a stream image message (whole image unit, copied). `text` is the
 * markdown-shaped image block text ("![alt](src)"), without trailing
 * newlines; it is inserted into the stream's raw buffer as an explicit
 * IMAGE unit. `stream_id` must be >= 0 (system stream rejected). */
TuiMsg tui_msg_stream_image(int stream_id, const char *text, size_t len);

/* Free any heap data owned by a TuiMsg (currently: paste/text
 * payloads). No-op for messages without owned data. Safe to call
 * multiple times. */
void tui_msg_free(TuiMsg *msg);

/* Check if message is a key press of specific type */
int tui_msg_is_key(TuiMsg msg, int key);

/* Check if message is a specific character */
int tui_msg_is_char(TuiMsg msg, uint32_t rune);

/* Check if message has specific modifier */
int tui_msg_has_mod(TuiMsg msg, int mod);

#endif /* NACRE_MSG_H */
