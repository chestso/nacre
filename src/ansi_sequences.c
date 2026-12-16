/* ansi_sequences.c - Helper functions for parameterized ANSI sequences */

#include "base64.h"
#include <nacre/ansi_sequences.h>
#include <stdio.h>
#include <string.h>

/* SGR color parameter prefixes for 256-color and RGB modes */
#define SGR_FG_256_PREFIX                              \
    "38;5;" /* 256-color foreground - CSI 38;5;color m \
             */
#define SGR_BG_256_PREFIX                                                    \
    "48;5;"                       /* 256-color background - CSI 48;5;color m \
                                   */
#define SGR_FG_RGB_PREFIX "38;2;" /* RGB foreground - CSI 38;2;r;g;b m */
#define SGR_BG_RGB_PREFIX "48;2;" /* RGB background - CSI 48;2;r;g;b m */

void ansi_format_cursor_pos(char *buf, size_t size, int row, int col)
{
    if (!buf || size < 16)
        return;
    snprintf(buf, size, CSI "%d;%d" CUP_FINAL, row, col);
}

void ansi_format_scroll_region(char *buf, size_t size, int top, int bottom)
{
    if (!buf || size < 24)
        return;
    snprintf(buf, size, CSI "%d;%d" DECSTBM_FINAL, top, bottom);
}

void ansi_format_cursor_up(char *buf, size_t size, int n)
{
    if (!buf || size < 16)
        return;
    if (n <= 0) {
        buf[0] = '\0';
        return;
    }
    snprintf(buf, size, CSI "%dA", n);
}

/* Kitty keyboard protocol: push a flag set (ESC [ > <flags> u). The
 * terminal keeps a stack, so this pairs with ANSI_DISABLE_KITTY_KBD. */
void ansi_format_kbd_push(char *buf, size_t size, int flags)
{
    if (!buf || size < ANSI_KBD_PUSH_BUFSIZE) {
        if (buf && size > 0)
            buf[0] = '\0';
        return;
    }
    if (flags <= 0) {
        buf[0] = '\0';
        return;
    }
    snprintf(buf, size, CSI ">%du", flags);
}

void ansi_format_cursor_down(char *buf, size_t size, int n)
{
    if (!buf || size < 16)
        return;
    if (n <= 0) {
        buf[0] = '\0';
        return;
    }
    snprintf(buf, size, CSI "%dB", n);
}

void ansi_format_cursor_fwd(char *buf, size_t size, int n)
{
    if (!buf || size < 16)
        return;
    if (n <= 0) {
        buf[0] = '\0';
        return;
    }
    snprintf(buf, size, CSI "%dC", n);
}

void ansi_format_cursor_back(char *buf, size_t size, int n)
{
    if (!buf || size < 16)
        return;
    if (n <= 0) {
        buf[0] = '\0';
        return;
    }
    snprintf(buf, size, CSI "%dD", n);
}

void ansi_format_fg_color_256(char *buf, size_t size, int color)
{
    if (!buf || size < 16)
        return;
    snprintf(buf, size, CSI SGR_FG_256_PREFIX "%d" SGR_FINAL, color);
}

void ansi_format_bg_color_256(char *buf, size_t size, int color)
{
    if (!buf || size < 16)
        return;
    snprintf(buf, size, CSI SGR_BG_256_PREFIX "%d" SGR_FINAL, color);
}

void ansi_format_fg_color_rgb(char *buf, size_t size, int r, int g, int b)
{
    if (!buf || size < 24)
        return;
    snprintf(buf, size, CSI SGR_FG_RGB_PREFIX "%d;%d;%d" SGR_FINAL, r, g, b);
}

void ansi_format_bg_color_rgb(char *buf, size_t size, int r, int g, int b)
{
    if (!buf || size < 24)
        return;
    snprintf(buf, size, CSI SGR_BG_RGB_PREFIX "%d;%d;%d" SGR_FINAL, r, g, b);
}

void ansi_set_window_title(char *buf, size_t size, const char *title)
{
    if (!buf || size < 8 || !title)
        return;
    snprintf(buf, size, OSC "2;%s" ST, title);
}

size_t ansi_format_osc52(char *buf, size_t size, const char *text,
                         size_t text_len)
{
    if (!buf)
        return 0;
    if (!text && text_len > 0)
        return 0;

    /* Required: 7 (ESC ] 5 2 ; c ;) + b64_len + 2 (ESC \) ; we also write
     * a trailing null when there is room. */
    static const char prefix[] = OSC "52;c;";
    static const size_t prefix_len = sizeof(prefix) - 1;
    static const char suffix[] = ST;
    static const size_t suffix_len = sizeof(suffix) - 1;

    size_t b64_len = NACRE_BASE64_ENCODED_LEN(text_len);
    size_t needed = prefix_len + b64_len + suffix_len;

    if (size < needed)
        return 0;

    memcpy(buf, prefix, prefix_len);
    size_t written = nacre_base64_encode((const unsigned char *)text,
                                         text_len, buf + prefix_len,
                                         size - prefix_len);
    if (written != b64_len)
        return 0;
    memcpy(buf + prefix_len + b64_len, suffix, suffix_len);

    size_t total = prefix_len + b64_len + suffix_len;
    if (size > total)
        buf[total] = '\0';

    return total;
}

size_t ansi_format_clipboard_read(char *buf, size_t size, const char *mimes,
                                  const char *password, const char *name,
                                  int primary)
{
    if (!buf || !mimes || !*mimes)
        return 0;
    if (password && *password && (!name || !*name))
        return 0;

    const char *pw = password ? password : "";
    const char *nm = name ? name : "";
    size_t pw_len = strlen(pw);
    size_t nm_len = strlen(nm);
    size_t mimes_len = strlen(mimes);

    size_t pw_b64 = NACRE_BASE64_ENCODED_LEN(pw_len);
    size_t nm_b64 = NACRE_BASE64_ENCODED_LEN(nm_len);
    size_t mimes_b64 = NACRE_BASE64_ENCODED_LEN(mimes_len);

    static const char prefix[] = OSC "5522;type=read";
    static const size_t prefix_len = sizeof(prefix) - 1;
    static const char loc[] = ":loc=primary";
    static const size_t loc_len = sizeof(loc) - 1;
    static const char pw_tag[] = ":pw=";
    static const size_t pw_tag_len = sizeof(pw_tag) - 1;
    static const char name_tag[] = ":name=";
    static const size_t name_tag_len = sizeof(name_tag) - 1;
    static const char suffix[] = ST;
    static const size_t suffix_len = sizeof(suffix) - 1;

    size_t needed = prefix_len + (primary ? loc_len : 0) +
                    (pw_len ? pw_tag_len + pw_b64 : 0) +
                    (nm_len ? name_tag_len + nm_b64 : 0) + 1 + mimes_b64 +
                    suffix_len;
    if (size < needed)
        return 0;

    size_t o = 0;
    memcpy(buf + o, prefix, prefix_len);
    o += prefix_len;
    if (primary) {
        memcpy(buf + o, loc, loc_len);
        o += loc_len;
    }
    if (pw_len) {
        memcpy(buf + o, pw_tag, pw_tag_len);
        o += pw_tag_len;
        size_t written = nacre_base64_encode((const unsigned char *)pw,
                                             pw_len, buf + o, size - o);
        if (written != pw_b64)
            return 0;
        o += written;
    }
    if (nm_len) {
        memcpy(buf + o, name_tag, name_tag_len);
        o += name_tag_len;
        size_t written = nacre_base64_encode((const unsigned char *)nm,
                                             nm_len, buf + o, size - o);
        if (written != nm_b64)
            return 0;
        o += written;
    }
    buf[o++] = ';';
    size_t written = nacre_base64_encode((const unsigned char *)mimes,
                                         mimes_len, buf + o, size - o);
    if (written != mimes_b64)
        return 0;
    o += written;
    memcpy(buf + o, suffix, suffix_len);
    o += suffix_len;
    if (size > o)
        buf[o] = '\0';
    return o;
}
