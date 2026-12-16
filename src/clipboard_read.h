/* clipboard_read.h - internal OSC 5522 reassembler for clipboard events.
 *
 * Not installed; not part of the public API. Feeds one OSC payload at a
 * time (no ESC ], no terminator) and assembles a complete clipboard
 * event (a TYPES list, one DATA stream, or an ERROR status) into a
 * TuiClipboardMsg. */

#ifndef NACRE_CLIPBOARD_READ_H
#define NACRE_CLIPBOARD_READ_H

#include <stddef.h>

#include <nacre/msg.h>

typedef struct TuiClipAsm TuiClipAsm;

/* 0 = 16 MiB default cap on one transfer. */
TuiClipAsm *tui_clipasm_new(size_t max_bytes);
void tui_clipasm_free(TuiClipAsm *a);

/* One OSC payload (no ESC ], no terminator), e.g.
 * "5522;type=read:status=OK;". Returns 1 and fills *out when this
 * packet completes an event (strings owned by the caller), else 0
 * (absorbed or ignored). */
int tui_clipasm_feed(TuiClipAsm *a, const char *payload, size_t len,
                     TuiClipboardMsg *out);

/* A packet of the stream was lost (the parser truncated it). If a
 * transfer is open: drop it, return 1 with an EIO error in *out; else
 * 0. Leaves the assembler idle. */
int tui_clipasm_abort(TuiClipAsm *a, TuiClipboardMsg *out);

#endif /* NACRE_CLIPBOARD_READ_H */
