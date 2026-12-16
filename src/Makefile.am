# src/Makefile.am - Build nacre static library

lib_LIBRARIES = libnacre.a

libnacre_a_SOURCES = \
    msg.c \
    cmd.c \
    input_parser.c \
    runtime.c \
    dynamic_buffer.c \
    ansi_sequences.c \
    ansi_scan.c \
    ansi_scan.h \
    unicode.c \
    unicode_tables.h \
    width_internal.h \
    base64.c \
    base64.h \
    clipboard_read.c \
    clipboard_read.h \
    style.c \
    text.c \
    fit.c \
    fit.h \
    reconcile.c \
    reconcile.h \
    stream.c \
    stream_internal.h \
    terminal_profile.c \
    terminal_profile_internal.h \
    components/statusline.c \
    components/textinput.c \
    components/viewport.c \
    components/list_popup.c

libnacre_a_CPPFLAGS = \
    -I$(top_srcdir)/include \
    -I$(top_srcdir)/src
