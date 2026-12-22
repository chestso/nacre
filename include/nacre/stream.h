/* stream.h - streaming transcript component for nacre
 *
 * A transcript is a set of named text streams (content, reasoning,
 * system) that the app feeds deltas into. nacre turns the deltas into
 * blocks and guarantees the one invariant that makes inline chat
 * transcripts correct:
 *
 *     the scrollback receives only bytes whose rendering can no
 *     longer change; everything provisional lives in a windowed,
 *     repaintable live region.
 *
 * Ownership boundary: nacre owns the terminal, the app owns the
 * meaning. nacre never parses markdown (or any other grammar). The
 * app supplies, per stream:
 *
 *   - a classifier: one question per completed line — continues /
 *     blank / block-start (with kind) / reclassify-previous (with
 *     kind) / container-open / container-close. nacre ships a
 *     blank-line default (tui_classifier_default) correct for logs,
 *     diffs, and JSON lines.
 *   - renderers: render_block() for finalized emission units (line
 *     or block granularity), render_live() for provisional block
 *     content. Both write rows through an opaque TuiRowSink — the
 *     app cannot emit framing bytes, cursor movement, or raw
 *     buffer access. nacre owns terminators, EL, CRLF
 *     normalization, capability sequences and cursor placement.
 *     IMAGE units arrive either from the classifier (model-authored
 *     standalone image lines) or explicitly via tui_msg_stream_image;
 *     both routes render through the same measure/render_image or
 *     render_block marker ladder.
 *   - an optional `live_attr` (TuiStreamSpec): the app owns the
 *     value, nacre maps it to SGR and applies it around the live rows
 *     nacre paints itself. This is the one exception to "the app owns
 *     styling": those rows already have nacre as their writer, so
 *     routing them through an app callback would mean the app
 *     re-implementing nacre's wrap semantics on the hot live path.
 *     Everything block-granular stays app-rendered, so the app still
 *     owns all real styling.
 *
 * Emission granularity is keyed by block kind, because retention is
 * only needed where rendering can still change:
 *
 *   byte  - RAW (the system stream: tool panels, error bodies,
 *           command replies) and unlabeled fences. Rendering is
 *           byte-identity; deltas stage straight to the commit path
 *           mid-line. Nothing is retained, no live block exists.
 *   line  - paragraph, heading, list, quote, and labeled fences.
 *           A line freezes when the NEXT line completes with a
 *           non-reclassifying verdict (one-line lookahead), so a
 *           prose answer scrolls into the scrollback as it streams
 *           with ~one line of lag. Render_block is called exactly
 *           once per frozen line.
 *   block - table (column layout depends on every cell): the live
 *           block is windowed to its tail and rendered once, at
 *           finalize.
 *
 * Fence labeling flows through the classifier: CONTAINER_OPEN's
 * out_kind names TUI_BLOCK_FENCE (labeled; line-emitted and
 * app-rendered per line so a resumable highlighter can run) or
 * TUI_BLOCK_FENCE_PLAIN (unlabeled; byte-emitted verbatim). This
 * is the one verdict besides BLOCK_START/RECLASSIFY_PREV that
 * honors out_kind.
 *
 * Committing: nacre owns the commit path. Attach the transcript to
 * the runtime with tui_runtime_set_transcript(); the runtime runs
 * the commit pass at the top of tui_runtime_flush(), so all units
 * finalized within one update/drain coalesce into a single
 * tui_runtime_transcript_write — one erase/write/re-render with one
 * geometry baseline per batch. nacre is the only caller of that
 * seam; chat applications never print to the scrollback themselves.
 *
 * Inline mode only: "commit to the scrollback" has no meaning in an
 * alt-screen layout; this component targets nacre's inline frame.
 *
 * Attribute state: nacre scans every SGR and keeps the set the stream has
 * left in effect. A committed write ENDS in the default state, because
 * the live region is repainted inside that same write and must not
 * inherit a colour the app left open; a write that CONTINUES an open row
 * (or REPLACES it, the CR reading) restates the state at the point it
 * continues from, so nothing appears to lose its colour at a batch
 * boundary. The set is a byte log of the sequences since the last reset
 * — replaying it from a default terminal reproduces the attributes
 * exactly — capped at a kilobyte, past which only the newest sequence is
 * kept.
 *
 * The image tier is complete: an IMAGE unit whose rendering depends
 * on the terminal profile (measure_image installed) is DEFERRED —
 * held with everything freezing behind it, in freeze order — until
 * the profile resolves, then rendered through measure/render_image
 * into the batch. The gate is bounded by the probe's deadline.
 */

#ifndef NACRE_STREAM_H
#define NACRE_STREAM_H

#include <stddef.h>

#include "component.h"
#include "dynamic_buffer.h"
#include "msg.h"
#include "style.h"
#include "terminal_profile.h"

/* ------------------------------------------------------------------ */
/* Blocks                                                              */
/* ------------------------------------------------------------------ */

typedef enum
{
    TUI_BLOCK_PARAGRAPH,
    TUI_BLOCK_HEADING,
    TUI_BLOCK_FENCE,       /* verbatim body; labeled: line-emitted   */
    TUI_BLOCK_FENCE_PLAIN, /* verbatim body; unlabeled: byte-emitted */
    TUI_BLOCK_TABLE,
    TUI_BLOCK_QUOTE,
    TUI_BLOCK_LIST,
    TUI_BLOCK_IMAGE, /* classifier-discovered or explicit via
                      * tui_msg_stream_image */
    TUI_BLOCK_RAW,   /* app-defined via classifier; byte-emitted */
} TuiBlockKind;

typedef enum
{
    TUI_BLOCK_LIVE,      /* mutable; renders in the live region, windowed */
    TUI_BLOCK_FINAL,     /* layout frozen; not yet emitted                */
    TUI_BLOCK_COMMITTED, /* bytes are in the scrollback                   */
} TuiBlockState;

/* A block record. `off`/`len` are a byte range into the stream's raw
 * buffer (owned by the transcript; valid for the duration of the
 * render callback). Records are borrowed — never retained, never
 * freed, never mutated by the app. */
typedef struct TuiBlock
{
    TuiBlockKind kind;
    TuiBlockState state;
    size_t off, len;         /* byte range into the stream's raw buffer */
    int n_cols;              /* TABLE: locked at delimiter              */
    unsigned char col_align; /* TABLE: 2 bits per column                */
    int image_id;            /* IMAGE: nacre-assigned, per-transcript
                              * counter, monotonic across clear
                              * (kitty i= ids must never be re-used:
                              * a re-used id REPLACES the image still
                              * visible in the scrollback)          */
    int stream;              /* app-facing stream id (0..n_streams-1;
                              * -1 = system). Set for render_block and
                              * render_live blocks. Borrowed facts, like
                              * every TuiBlock field. */
} TuiBlock;

/* ------------------------------------------------------------------ */
/* Row sink                                                            */
/* ------------------------------------------------------------------ */

/* Opaque. nacre owns the destination buffer and every framing byte.
 * The handle is valid only for the duration of the callback and must
 * not be retained. The same sink type backs both the commit path and
 * the live path; the app cannot tell them apart (and must not try —
 * destination-dependent code is a design error). */
typedef struct TuiRowSink TuiRowSink;

/* Append UTF-8 text to the current row. Hard tabs expand to the next
 * multiple of 8 (physical) display columns. The COMMIT destination
 * never inserts a width break: committed bytes are the scrollback's
 * truth, so a long logical line stays one run and the terminal owns
 * soft-wrapping (and reflow on resize). The LIVE FRAME destination
 * wraps explicitly at the terminal width (never terminal soft-wrap)
 * so nacre's inline-frame row math stays exact — those bytes are
 * transient and re-rendered every flush. Control bytes other than \t
 * are not allowed; rows are ended with tui_row_end().
 *
 * Escape bytes in text are scanned, not trusted: SGR sequences
 * (styling) pass through; every framing sequence — cursor movement,
 * EL, OSC, APC/DCS — is dropped. Framing is unrepresentable by
 * construction; sequences split across calls are buffered until
 * complete. */
void tui_row_text(TuiRowSink *s, const char *utf8, size_t len);

/* Apply / reset an SGR attribute for subsequent text on this row.
 * nacre maps TuiAttr to SGR byte sequences.
 *
 * The colors are TuiColor, not raw components, so the CALLER owns the
 * tier decision: an ANSI16 color emits the palette slot (30+n / 90+n),
 * ANSI256 emits 38;5;n, RGB emits 38;2;r;g;b, and TUI_COLOR_NONE emits
 * nothing at all — the "no color" that used to be a separate has_fg
 * flag. A consumer that knows the terminal cannot show 24-bit says so
 * in the color it hands over, and this function never guesses: a
 * downsample here would be an approximation of the palette, and the
 * palette is the caller's to know. */
typedef struct TuiAttr
{
    int bold;
    int dim;
    int italic;
    int underline;
    int strikethrough;
    TuiColor fg; /* TUI_COLOR_NONE = inherit */
    TuiColor bg; /* TUI_COLOR_NONE = inherit */
} TuiAttr;

void tui_row_attr(TuiRowSink *s, TuiAttr a);
void tui_row_attr_reset(TuiRowSink *s);

/* Pad the current row with spaces up to display column `col` (0-based).
 * nacre applies glyph widths, so wide-character alignment works without
 * the app owning a second width table. No-op when already past. */
void tui_row_pad_to(TuiRowSink *s, int display_col);

/* End the current row: terminator + EL, framed for the destination
 * (commit rows are \r\n-terminated; frame rows are EL-prefixed and
 * pre-wrapped). Exactly one row is emitted per call. */
void tui_row_end(TuiRowSink *s);

/* Emit an image at the current position. `spec` names the transport
 * (the app's tier choice, from the terminal profile), the payload
 * (borrowed, callback-scoped) and the display size in CELLS — the
 * sink reserves the screen rows for this row and the next
 * `tui_row_end` (or the sink's close) emits the row terminators, so
 * the following unit starts below the image and the terminal never
 * decides layout. Commit destination only: on the live/count sinks the
 * image is dropped (a live re-render would re-transmit the payload
 * every frame — the app renders a placeholder there instead; a debug
 * assert names the violation).
 * The transport bytes are appended raw, not through the escape
 * scanner: nacre's own framing is never scanned. */
typedef enum
{
    TUI_IMAGE_KITTY,  /* kitty graphics APC, f=100 PNG payload     */
    TUI_IMAGE_ITERM2, /* iTerm2 OSC 1337 File=inline=1 (PNG/JPEG/GIF) */
    TUI_IMAGE_SIXEL,  /* sixel DCS, INDEXED8 payload + palette     */
} TuiImageTransport;

typedef enum
{
    TUI_IMAGE_PNG,
    TUI_IMAGE_JPEG,
    TUI_IMAGE_GIF,
    /* A raw display payload: one palette index per pixel (the app's
     * quantizer output). Display-only — never a wire container. */
    TUI_IMAGE_INDEXED8,
} TuiImageFormat;

typedef struct TuiImageSpec
{
    TuiImageTransport transport;
    TuiImageFormat format;
    const unsigned char *data; /* borrowed; valid for the callback */
    size_t data_len;           /* decoded byte count (INDEXED8:
                                * src_w*src_h index bytes)          */
    int src_w, src_h;          /* the payload's pixel dims. The terminal
                                * stretches the payload to disp_cols ×
                                * disp_rows CELLS, so for a 1:1 picture
                                * these must equal that cell box's pixels
                                * (disp_cols*cell_w × disp_rows*cell_h):
                                * the app fit-pads the source to the box
                                * (the chafa rule); nacre never resamples. */
    int disp_cols, disp_rows;  /* display size in cells             */
    int image_id;              /* kitty i=; from TuiBlock.image_id  */

    /* SIXEL only (ignored by kitty/iTerm2): the palette the INDEXED8
     * payload indexes into — `ncolors` RGB triples, each component
     * 0-100 (the VT340 spec's range). Set after tui_image_spec_init
     * (which zeroes them), for a TUI_IMAGE_INDEXED8 payload. */
    const unsigned char *palette;
    int ncolors;
} TuiImageSpec;

/* Fill a spec from borrowed parts. The data pointer is borrowed for
 * the duration of the tui_row_image call only. `palette`/`ncolors`
 * are left zeroed — a sixel caller sets them after the call. */
void tui_image_spec_init(TuiImageSpec *spec, TuiImageTransport transport,
                         TuiImageFormat format, const unsigned char *data,
                         size_t data_len, int src_w, int src_h, int disp_cols,
                         int disp_rows, int image_id);

void tui_row_image(TuiRowSink *s, const TuiImageSpec *spec);

/* ------------------------------------------------------------------ */
/* Classifier seam                                                     */
/* ------------------------------------------------------------------ */

typedef enum
{
    TUI_LINE_CONTINUES,       /* extends the current block             */
    TUI_LINE_BLANK,           /* block separator                       */
    TUI_LINE_BLOCK_START,     /* opens a new block (app names the kind) */
    TUI_LINE_RECLASSIFY_PREV, /* prev line's meaning changed (para->table) */
    TUI_LINE_CONTAINER_OPEN,  /* verbatim until CLOSE (fence)          */
    TUI_LINE_CONTAINER_CLOSE,
} TuiLineClass;

/* One classifier instance per stream (state is per stream; content
 * and reasoning must not share fence state).
 *
 * Every verdict but CONTINUES is a BLOCK BOUNDARY: a live block-granular
 * unit (a table or an image — the kinds retained whole) is finalized
 * before whatever the new verdict starts, so the unit's bytes commit in
 * the order the lines arrived. Container open/close are boundaries too:
 * a fence opening on a still-live table must not let the table commit
 * after the fence.
 *
 * CONTINUES is the other half of that contract, and it EXTENDS whatever
 * is live — block-granular kinds included (a table's next row; an
 * IMAGE block's next line, if the app says so). So a kind whose text is
 * ONE line has to be ended from the classifier side: the app answers
 * BLOCK_START for a line the live kind cannot own, and nacre finalizes
 * the unit there. nacre cannot do it for the app — which line a kind can
 * own is grammar, and nacre never parses any. The explicit
 * tui_msg_stream_image route needs no such care: it resets `prev`, so
 * the next line classifies against a blank and an image unit is a
 * boundary by construction. */
typedef struct TuiClassifier
{
    void *state; /* app-owned */

    /* Returns the verdict for `line`. `prev` is the previous completed
     * line's bytes (borrowed, nacre-owned, NULL for the stream's first
     * line). out_kind must be written for BLOCK_START,
     * RECLASSIFY_PREV and CONTAINER_OPEN; ignored otherwise. */
    TuiLineClass (*classify)(void *state, const char *line, size_t len,
                             const char *prev, size_t prev_len,
                             TuiBlockKind *out_kind);

    /* Called at stream end and on transcript clear. */
    void (*reset)(void *state);
} TuiClassifier;

/* nacre's default: blank-line separated blocks, kind = paragraph.
 * Stateless; correct for logs, diffs, JSON lines. */
const TuiClassifier *tui_classifier_default(void);

/* ------------------------------------------------------------------ */
/* Transcript component                                                */
/* ------------------------------------------------------------------ */

typedef struct TuiTranscript TuiTranscript;

/* Terminal capability profile (defined in terminal_profile.h; the
 * probe lands in terminal_profile.c — see that header). */

typedef struct TuiStreamSpec
{
    const char *name; /* "content", "reasoning", "system" */

    /* App-supplied attribute for nacre-painted line-granular live
     * rows (the one-line lookahead + partial tail). nacre owns those
     * rows, so nacre applies the attr; the app owns the value (keep it
     * alive for the transcript's lifetime — the spec borrows the
     * pointer). NULL = plain, the default. Block-granular LIVE
     * content goes through render_live instead and is app-rendered.
     *
     * This is the one deliberate exception to "nacre never styles":
     * it is app data, like classifiers, applied by nacre only because
     * nacre is the writer of those rows. Ignored for the system stream
     * (byte-emitted; it has no live representation). */
    const TuiAttr *live_attr;
} TuiStreamSpec;

typedef struct TuiTranscriptConfig
{
    /* Finalized emission unit -> rows. Called exactly once per unit
     * (a line in line mode; a block in block mode; never in byte
     * mode — those bytes are verbatim). */
    void (*render_block)(const TuiBlock *blk, const char *text, size_t len,
                         int width, TuiRowSink *sink, void *user_data);

    /* Provisional content of block-granular kinds, clipped to
     * `rows_cap`. Must be idempotent. */
    void (*render_live)(const TuiBlock *live, const char *text, size_t len,
                        int width, int rows_cap, TuiRowSink *sink,
                        void *user_data);

    /* IMAGE tier. measure_image is asked for the row reservation (and
     * implicitly the transport choice, which the app derives from the
     * profile) when the unit is emitted; it is called with a RESOLVED
     * profile — an unresolved verdict defers the whole unit to the
     * commit pass (the IMAGE gate), together with everything freezing
     * behind it, so emission order survives. Returns 1 with *out_rows
     * >= 1 to render as an image (render_image then runs), 0 to fall
     * back to render_block (degradation marker). NULL measure_image
     * => IMAGE blocks degrade to their text at freeze time, UNGATED:
     * nothing about a text-degraded unit's rendering depends on the
     * profile, so there is nothing to wait for. */
    int (*measure_image)(const TuiBlock *, const char *text, size_t len,
                         const TuiTerminalProfile *profile, int *out_rows,
                         void *user_data);
    void (*render_image)(const TuiBlock *, const char *text, size_t len,
                         int col_span, int rows, TuiRowSink *sink,
                         void *user_data);

    /* Per-stream, parallel arrays. A NULL classifier entry uses the
     * blank-line default. Stream -1 is the system stream (raw
     * pass-through; its entry is ignored). */
    const TuiStreamSpec *streams;
    const TuiClassifier **classifiers;
    size_t n_streams;

    void *user_data;
} TuiTranscriptConfig;

TuiTranscript *tui_transcript_create(const TuiTranscriptConfig *cfg);
void tui_transcript_free(TuiTranscript *t);
const TuiComponent *tui_transcript_component(TuiTranscript *t);

/* ----- Messages: the only way state changes (Elm) ----- */

/* A content delta for stream_id. Text is copied into the message
 * (freed by tui_msg_free); safe to post across callback boundaries. */
TuiMsg tui_msg_stream_delta(int stream_id, const char *text, size_t len);

/* Raw transcript entry, system stream only (stream_id < 0). One RAW
 * unit per call, finalized immediately: the escape hatch for tool
 * panels, command replies, error bodies. LF is normalized to CRLF by
 * nacre, and escape bytes are scanned: SGR styling survives, framing
 * (cursor movement, EL, OSC, APC/DCS) is dropped — no raw \r and no
 * app-controlled cursor bytes ever reach the scrollback.
 *
 * `reading` says how a bare CR in these bytes is read (msg.h,
 * TuiStreamReading). It is the caller's to declare because it describes
 * the producer, not the data: a tool panel's output and a child process's
 * output both arrive as bytes on the same system stream.
 *
 * TUI_STREAM_LINES — prose. A bare CR ends the row.
 *
 * TUI_STREAM_TERMINAL — a TERMINAL's own output (a child process's, a
 *   serial line's). A bare CR is a carriage return, not a line break.
 *
 *   A CR leaves the open row exactly as it is. The first glyph or tab
 *   that follows it REPLACES the row's content with what comes next, so a
 *   progress meter (`10%\r50%\r100%\n`) occupies one row and ends on its
 *   last frame, and a meter that stops at a CR keeps showing its last
 *   frame. `CR LF` is an ordinary line break (also when the two arrive in
 *   different messages). A CR on a row with nothing on it does nothing.
 *
 *   The replacement happens on the open row only — the row the stream is
 *   still writing, which is the one place nacre may still change what is on
 *   the screen. Rows already ended with a line break are never touched. It
 *   costs no latency and holds nothing back: every byte is committed in
 *   the flush that received it, and the next frame rewrites the row in the
 *   same atomic write (runtime.h, tui_runtime_transcript_write).
 *
 *   Where it differs from a terminal, deliberately: the new frame replaces
 *   the whole row rather than overwriting its first columns, so a shorter
 *   frame never leaves the tail of a longer one behind. Programs that need
 *   the tail are rare; programs that rely on the row being cleared (`CR`
 *   then `ESC[K`, or padding) are the norm, and `ESC[K` itself is a
 *   framing sequence nacre drops. SGR attributes in a replaced frame are
 *   kept (they are state, not content), so a colour set before the CR still
 *   applies to the frame after it.
 *
 *   Limit: a row that has soft-wrapped past the top of the screen cannot
 *   be rewound beyond it; the part already in the terminal's scrollback
 *   stays.
 *
 * Bytes may be cut anywhere: a process's output arrives in whatever
 * chunks the read returned, so the byte path validates UTF-8 itself. A
 * character split across two messages is completed by the second one (a
 * truncated tail is held, never committed), and a sequence that is not
 * well-formed prints U+FFFD — one per maximal subpart — instead of
 * swallowing the byte after it. Where the caller cut its bytes therefore
 * cannot change what reaches the terminal. */
TuiMsg tui_msg_stream_text(int stream_id, const char *text, size_t len,
                           TuiStreamReading reading);

/* Whole image unit for a user stream (stream_id >= 0). The block text
 * is copied and must be markdown-shaped ("![alt](src)"), without trailing
 * newlines; the transcript treats it as an explicit IMAGE unit, bypassing
 * the classifier. Degrades through the configured measure/render_image or
 * the render_block marker exactly like classifier-discovered IMAGE blocks. */
TuiMsg tui_msg_stream_image(int stream_id, const char *text, size_t len);

/* Finalize the stream's live content (stream end / turn end). */
TuiMsg tui_msg_stream_end(int stream_id);

/* Records the user line (reserved for a future session log; no echo)
 * and finalizes every LIVE block across all streams. The echo owner
 * is the runtime: tui_runtime_finish_inline persists the rendered
 * input line, exactly once between the two. */
TuiMsg tui_msg_transcript_submit(const char *text, size_t len);

/* New chat: resets every stream (buffers, blocks, classifiers,
 * watermarks) and emits nothing to the scrollback. A cleared chat
 * simply starts writing below whatever the terminal still shows. */
TuiMsg tui_msg_transcript_clear(void);

/* ----- Direct API (embedding) and component wrapper ----- */

/* Feed one message to the transcript. Embedding parents (e.g. a chat
 * app composing this with a textinput) route stream messages and
 * TUI_MSG_WINDOW_SIZE here; returns no commands. */
TuiUpdateResult tui_transcript_update(TuiTranscript *t, TuiMsg msg);

/* Live region for the current frame: rows the next view() will emit,
 * never the transcript. `rows_cap` is the parent's row budget; the
 * planner clips to the TAIL of the live content. Returns the number of
 * emitted rows, from the same plan as the bytes, for footer/cursor
 * placement. */
int tui_transcript_view(const TuiTranscript *t, DynamicBuffer *out, int width,
                        int rows_cap);

/* Count-only form of tui_transcript_view(), through the same internal
 * planner. Callers that emit the view should use its return instead of
 * planning the same live content twice. */
int tui_transcript_live_rows(const TuiTranscript *t, int width, int rows_cap);

/* ----- Test / introspection seams ----- */

/* Number of transcript_write batches driven by the commit pass. */
unsigned long tui_transcript_commit_count(const TuiTranscript *t);

/* Bytes retained in a stream's raw buffer (after trim). stream_id -1
 * addresses the system stream. */
size_t tui_transcript_stream_raw_len(const TuiTranscript *t, int stream_id);

/* Bytes staged but not yet committed. Non-zero while the commit gate
 * holds a batch (see the image gate note in stream.h). Deferred
 * (unresolved-profile) IMAGE units hold their bytes in the stream raw
 * buffers, not in staging — they are reported by
 * tui_transcript_commit_gated instead. */
size_t tui_transcript_staged_bytes(const TuiTranscript *t);

/* 1 while the commit pass is holding IMAGE units for the terminal
 * profile's verdict (the defer queue). */
int tui_transcript_commit_gated(const TuiTranscript *t);

#endif /* NACRE_STREAM_H */
