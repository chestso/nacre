/* clipboard_read.c - OSC 5522 clipboard event reassembler (see
 * clipboard_read.h).
 *
 * One transfer is open at a time. Packets are parsed key=value-wise
 * (metadata order is not fixed; a pair splits at its first '=' so
 * base64 padding survives). DATA chunks are decoded independently and
 * appended; the transfer ends at DONE with one message, or at an error
 * status with an ERROR message. No regex; never reads past len and
 * never assumes the payload is NUL-terminated. */

#include "clipboard_read.h"

#include <stdlib.h>
#include <string.h>

#define TUI_CLIP_DEFAULT_MAX ((size_t)16 * 1024 * 1024)

struct TuiClipAsm
{
    size_t max_bytes;
    int open;
    int primary;
    int broken;
    int overflow;
    char *id;
    char *pw;
    char *mime;
    size_t mime_len;
    unsigned char *buf;
    size_t len;
    size_t cap;
};

static char *dup_bytes(const char *s, size_t n)
{
    char *p = (char *)malloc(n + 1);
    if (!p)
        return NULL;
    if (n > 0)
        memcpy(p, s, n);
    p[n] = '\0';
    return p;
}

static void transfer_clear(TuiClipAsm *a)
{
    free(a->id);
    free(a->pw);
    free(a->mime);
    free(a->buf);
    a->id = NULL;
    a->pw = NULL;
    a->mime = NULL;
    a->mime_len = 0;
    a->buf = NULL;
    a->len = 0;
    a->cap = 0;
    a->open = 0;
    a->primary = 0;
    a->broken = 0;
    a->overflow = 0;
}

/* Strict standard-alphabet base64 with required padding: length a
 * multiple of four, alphabet only, '=' only as the last one or two
 * bytes. Returns a NUL-terminated heap buffer ("" for an empty input)
 * and sets *out_len, or NULL on malformed input. */
static int b64_val(char c)
{
    if (c >= 'A' && c <= 'Z')
        return c - 'A';
    if (c >= 'a' && c <= 'z')
        return c - 'a' + 26;
    if (c >= '0' && c <= '9')
        return c - '0' + 52;
    if (c == '+')
        return 62;
    if (c == '/')
        return 63;
    return -1;
}

static char *b64_decode_strict(const char *s, size_t len, size_t *out_len)
{
    if (len % 4 != 0)
        return NULL;
    size_t pad = 0;
    if (len >= 2 && s[len - 2] == '=') {
        if (s[len - 1] != '=')
            return NULL;
        pad = 2;
    } else if (len >= 1 && s[len - 1] == '=') {
        pad = 1;
    }
    for (size_t i = 0; i < len - pad; i++) {
        if (b64_val(s[i]) < 0)
            return NULL;
    }
    for (size_t i = len - pad; i < len; i++) {
        if (s[i] != '=')
            return NULL;
    }
    size_t groups = len / 4;
    size_t n = groups * 3 - pad;
    char *out = (char *)malloc(n + 1);
    if (!out)
        return NULL;
    size_t o = 0;
    for (size_t g = 0; g < groups; g++) {
        const char *q = s + g * 4;
        unsigned int a = (unsigned int)b64_val(q[0]);
        unsigned int b = (unsigned int)b64_val(q[1]);
        unsigned int c = q[2] == '=' ? 0 : (unsigned int)b64_val(q[2]);
        unsigned int d = q[3] == '=' ? 0 : (unsigned int)b64_val(q[3]);
        unsigned int v = (a << 18) | (b << 12) | (c << 6) | d;
        out[o++] = (char)((v >> 16) & 0xFF);
        if (o < n)
            out[o++] = (char)((v >> 8) & 0xFF);
        if (o < n)
            out[o++] = (char)(v & 0xFF);
    }
    out[n] = '\0';
    if (out_len)
        *out_len = n;
    return out;
}

/* Find `key` in the ':'-separated metadata; returns 1 and borrows the
 * value range (the pair splits at its first '='). */
static int meta_find(const char *meta, size_t mlen, const char *key,
                     const char **val, size_t *vlen)
{
    size_t klen = strlen(key);
    size_t i = 0;
    for (;;) {
        size_t start = i;
        while (i < mlen && meta[i] != ':')
            i++;
        size_t end = i;
        if (i < mlen && meta[i] == ':')
            i++;
        if (end > start) {
            size_t eq = start;
            while (eq < end && meta[eq] != '=')
                eq++;
            if (eq < end && eq - start == klen &&
                memcmp(meta + start, key, klen) == 0) {
                *val = meta + eq + 1;
                *vlen = end - (eq + 1);
                return 1;
            }
        }
        if (i >= mlen)
            break;
    }
    return 0;
}

static int meta_eq(const char *meta, size_t mlen, const char *key,
                   const char *want)
{
    const char *v = NULL;
    size_t vl = 0;
    if (!meta_find(meta, mlen, key, &v, &vl))
        return 0;
    size_t wl = strlen(want);
    return vl == wl && memcmp(v, want, wl) == 0;
}

/* Append decoded bytes, enforcing max_bytes. Returns 0 ok, -1 overflow
 * (caller frees the buffer), -2 allocation failure. */
static int transfer_append(TuiClipAsm *a, const unsigned char *data,
                           size_t n)
{
    if (n == 0)
        return 0;
    if (n > a->max_bytes - a->len)
        return -1;
    size_t need = a->len + n;
    if (need > a->cap) {
        size_t nc = a->cap ? a->cap : 256;
        while (nc < need) {
            if (nc > ((size_t)-1) / 2) {
                nc = need;
                break;
            }
            nc *= 2;
        }
        unsigned char *nb = (unsigned char *)realloc(a->buf, nc);
        if (!nb)
            return -2;
        a->buf = nb;
        a->cap = nc;
    }
    memcpy(a->buf + a->len, data, n);
    a->len += n;
    return 0;
}

static void fill_error(TuiClipboardMsg *out, const char *text, size_t text_len,
                       int primary, char *id, char *pw)
{
    memset(out, 0, sizeof(*out));
    out->kind = TUI_CLIP_ERROR;
    out->primary = primary;
    out->id = id;
    out->pw = pw;
    out->mime = NULL;
    out->data = dup_bytes(text, text_len);
    out->len = out->data ? text_len : 0;
}

static void finish_error(TuiClipAsm *a, TuiClipboardMsg *out,
                         const char *status)
{
    char *id = a->id;
    char *pw = a->pw;
    a->id = NULL;
    a->pw = NULL;
    fill_error(out, status, strlen(status), a->primary, id, pw);
    transfer_clear(a);
}

TuiClipAsm *tui_clipasm_new(size_t max_bytes)
{
    TuiClipAsm *a = (TuiClipAsm *)calloc(1, sizeof(*a));
    if (!a)
        return NULL;
    a->max_bytes = max_bytes ? max_bytes : TUI_CLIP_DEFAULT_MAX;
    return a;
}

void tui_clipasm_free(TuiClipAsm *a)
{
    if (!a)
        return;
    transfer_clear(a);
    free(a);
}

int tui_clipasm_feed(TuiClipAsm *a, const char *payload, size_t len,
                     TuiClipboardMsg *out)
{
    if (!a || !payload || !out || len < 5)
        return 0;
    if (memcmp(payload, "5522;", 5) != 0)
        return 0;

    const char *rest = payload + 5;
    size_t rlen = len - 5;
    const char *semi = (const char *)memchr(rest, ';', rlen);
    const char *meta = rest;
    size_t mlen = rlen;
    const char *data = NULL;
    size_t dlen = 0;
    if (semi) {
        mlen = (size_t)(semi - rest);
        data = semi + 1;
        dlen = rlen - mlen - 1;
    }

    const char *v = NULL;
    size_t vl = 0;
    if (!meta_find(meta, mlen, "type", &v, &vl) || vl != 4 ||
        memcmp(v, "read", 4) != 0)
        return 0;
    if (!meta_find(meta, mlen, "status", &v, &vl))
        return 0;

    if (vl == 2 && memcmp(v, "OK", 2) == 0) {
        transfer_clear(a);
        a->open = 1;
        a->primary = meta_eq(meta, mlen, "loc", "primary");
        if (meta_find(meta, mlen, "id", &v, &vl))
            a->id = dup_bytes(v, vl);
        if (meta_find(meta, mlen, "pw", &v, &vl)) {
            char *pw = b64_decode_strict(v, vl, NULL);
            if (!pw)
                a->broken = 1;
            else
                a->pw = pw;
        }
        return 0;
    }

    if (vl == 4 && memcmp(v, "DATA", 4) == 0) {
        if (!a->open)
            return 0;
        if (a->broken)
            return 0;
        const char *mv = NULL;
        size_t mvl = 0;
        if (!meta_find(meta, mlen, "mime", &mv, &mvl)) {
            a->broken = 1;
            return 0;
        }
        size_t mime_len = 0;
        char *mime = b64_decode_strict(mv, mvl, &mime_len);
        if (!mime || memchr(mime, '\0', mime_len) != NULL) {
            free(mime);
            a->broken = 1;
            return 0;
        }
        if (a->mime) {
            int same = mime_len == a->mime_len &&
                       memcmp(mime, a->mime, mime_len) == 0;
            free(mime);
            if (!same)
                return 0; /* one type per transfer */
        } else {
            a->mime = mime;
            a->mime_len = mime_len;
        }
        if (dlen == 0 || a->overflow)
            return 0;
        size_t chunk_len = 0;
        char *chunk = b64_decode_strict(data, dlen, &chunk_len);
        if (!chunk) {
            a->broken = 1;
            return 0;
        }
        int rc = transfer_append(a, (const unsigned char *)chunk, chunk_len);
        free(chunk);
        if (rc == -1) {
            free(a->buf);
            a->buf = NULL;
            a->len = 0;
            a->cap = 0;
            a->overflow = 1;
        } else if (rc == -2) {
            a->broken = 1;
        }
        return 0;
    }

    if (vl == 4 && memcmp(v, "DONE", 4) == 0) {
        if (!a->open)
            return 0;
        if (a->broken) {
            finish_error(a, out, "EIO");
            return 1;
        }
        if (a->overflow) {
            finish_error(a, out, "EFBIG");
            return 1;
        }
        if (!a->mime) {
            finish_error(a, out, "ENODATA");
            return 1;
        }
        memset(out, 0, sizeof(*out));
        out->primary = a->primary;
        out->id = a->id;
        a->id = NULL;
        out->pw = a->pw;
        a->pw = NULL;
        if (a->mime_len == 1 && a->mime[0] == '.') {
            out->kind = TUI_CLIP_TYPES;
            out->mime = NULL;
            size_t n = a->len;
            if (n > 0 && a->buf[n - 1] == '\n') {
                n--;
                if (n > 0 && a->buf[n - 1] == '\r')
                    n--;
            }
            out->data = dup_bytes(a->buf ? (const char *)a->buf : "", n);
            out->len = out->data ? n : 0;
        } else {
            out->kind = TUI_CLIP_DATA;
            out->mime = a->mime;
            a->mime = NULL;
            out->data =
                dup_bytes(a->buf ? (const char *)a->buf : "", a->len);
            out->len = out->data ? a->len : 0;
        }
        transfer_clear(a);
        return 1;
    }

    if (vl >= 3 && vl <= 9 && v[0] == 'E') {
        int ok = 1;
        for (size_t i = 1; i < vl; i++) {
            if (v[i] < 'A' || v[i] > 'Z') {
                ok = 0;
                break;
            }
        }
        if (ok) {
            transfer_clear(a);
            char *id = NULL;
            char *pw = NULL;
            int primary = meta_eq(meta, mlen, "loc", "primary");
            if (meta_find(meta, mlen, "id", &v, &vl))
                id = dup_bytes(v, vl);
            /* Re-find status after the id lookup clobbered v/vl. */
            const char *sv = NULL;
            size_t svl = 0;
            meta_find(meta, mlen, "status", &sv, &svl);
            if (meta_find(meta, mlen, "pw", &v, &vl))
                pw = b64_decode_strict(v, vl, NULL);
            fill_error(out, sv ? sv : "EIO", sv ? svl : 3, primary, id, pw);
            return 1;
        }
    }
    return 0;
}

int tui_clipasm_abort(TuiClipAsm *a, TuiClipboardMsg *out)
{
    if (!a || !out || !a->open)
        return 0;
    char *id = a->id;
    char *pw = a->pw;
    a->id = NULL;
    a->pw = NULL;
    fill_error(out, "EIO", 3, a->primary, id, pw);
    transfer_clear(a);
    return 1;
}
