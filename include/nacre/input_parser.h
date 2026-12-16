/* input_parser.h - Terminal input parsing for nacre TUI library
 *
 * Parses raw terminal input bytes into TuiMsg structures.
 * Handles ANSI escape sequences, UTF-8, and control characters.
 */

#ifndef NACRE_INPUT_PARSER_H
#define NACRE_INPUT_PARSER_H

#include "msg.h"
#include <stddef.h>

/* Input parser state */
typedef struct TuiInputParser TuiInputParser;

/* Create a new input parser */
TuiInputParser *tui_input_parser_create(void);

/* Free input parser */
void tui_input_parser_free(TuiInputParser *parser);

/* Reset parser state (clear any partial sequences) */
void tui_input_parser_reset(TuiInputParser *parser);

/* Parse input bytes and return messages
 *
 * Parameters:
 *   parser: Parser state
 *   input: Input bytes to parse
 *   input_len: Number of bytes in input
 *   msgs: Output array for messages (caller allocated)
 *   max_msgs: Maximum number of messages to return
 *
 * Returns: Number of messages parsed
 */
int tui_input_parser_parse(TuiInputParser *parser, const unsigned char *input,
                           size_t input_len, TuiMsg *msgs, int max_msgs);

/* Parse a single byte and return message if complete
 *
 * Parameters:
 *   parser: Parser state
 *   byte: Input byte
 *   msg: Output message (set if complete)
 *
 * Returns: 1 if message complete, 0 if more input needed
 */
int tui_input_parser_feed(TuiInputParser *parser, unsigned char byte,
                          TuiMsg *msg);

/* A lone ESC is ambiguous: the Escape key, or the first byte of a longer
 * sequence. The parser holds it until the next byte decides. A caller
 * that owns a clock calls pending_escape() after each feed, and when the
 * input has been quiet for a few tens of milliseconds, flush_escape()
 * to settle it as the Escape key. (Terminals speaking the kitty keyboard
 * protocol never leave one pending: Escape arrives as `CSI 27 u`.) */

/* 1 while a lone ESC is parked awaiting its next byte. */
int tui_input_parser_pending_escape(const TuiInputParser *parser);

/* Settle a parked ESC as TUI_KEY_ESCAPE. Returns 1 and sets *msg when
 * one was parked, 0 otherwise. */
int tui_input_parser_flush_escape(TuiInputParser *parser, TuiMsg *msg);

/* Terminal capability-probe replies.
 *
 * OSC / DCS / APC sequences on stdin are never key input. The parser
 * captures their payloads and parks them on a small ring; a consumer
 * waiting on a probe (the runtime's terminal-profile probe,
 * terminal_profile.h) pulls them with next_reply().
 *
 * Claiming is explicit: while no probe is outstanding the parser drops
 * captures, so unsolicited string traffic (a terminal echoing OSC 52,
 * an image passthrough) cannot grow the ring. Claim/release are
 * idempotent; release discards anything still queued. */

/* Mark a probe outstanding: captures are parked for next_reply(). */
void tui_input_parser_claim_reply(TuiInputParser *parser);

/* No probe outstanding: drop queued captures and ignore new ones. */
void tui_input_parser_release_reply(TuiInputParser *parser);

/* Pull one captured reply payload into *text (heap-allocated, owned by
 * the caller; *len set). Returns 1 when one was queued, 0 when none. */
int tui_input_parser_next_reply(TuiInputParser *parser, char **text,
                                size_t *len);

/* Enable OSC 5522 clipboard replies: once enabled, a complete read
 * reply is reassembled into a TUI_MSG_CLIPBOARD from parse()/feed()
 * instead of being parked on the probe ring. `max_bytes` is the cap on
 * one transfer (0 = 16 MiB). Idempotent: a second call keeps the first
 * assembler. reset() abandons an open transfer without emitting a
 * message. */
void tui_input_parser_enable_clipboard(TuiInputParser *parser,
                                       size_t max_bytes);

#endif /* NACRE_INPUT_PARSER_H */
