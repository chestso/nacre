/* tui.h - Main public API for nacre TUI library
 *
 * nacre is a C library for building terminal user interfaces using
 * the Elm Architecture pattern (Model-View-Update).
 *
 * Include this header to get access to all nacre functionality.
 */

#ifndef NACRE_TUI_H
#define NACRE_TUI_H

/* Core types and utilities */
#include "ansi_sequences.h"
#include "dynamic_buffer.h"
#include "style.h"
#include "text.h"
#include "unicode.h"

/* Elm Architecture types */
#include "cmd.h"
#include "component.h"
#include "msg.h"

/* Input parsing */
#include "input_parser.h"

/* Runtime (optional, for standalone applications) */
#include "runtime.h"

/* Streaming transcript component */
#include "stream.h"

/* Terminal capability probe */
#include "terminal_profile.h"

#endif /* NACRE_TUI_H */
