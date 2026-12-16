/* test_clipboard_read.c - OSC 5522 clipboard event reassembler
 * (src/clipboard_read.c).
 *
 * Pure decoder: payloads are handed to tui_clipasm_feed() directly (no
 * ESC ], no terminator), exactly as the input parser will once it
 * routes 5522 replies to the assembler.
 */

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <nacre/ansi_sequences.h>
#include <nacre/msg.h>

#include "base64.h"
#include "clipboard_read.h"

static int tests_run = 0;
static int tests_passed = 0;

#define RUN_TEST(fn)                 \
    do {                             \
        tests_run++;                 \
        fn();                        \
        tests_passed++;              \
        printf("  PASS: %s\n", #fn); \
    } while (0)

#define PW_B64 "b3RwLTAxMjM0NTY3ODlhYmNkZWY="

static void clip_free(TuiClipboardMsg *m)
{
    free(m->id);
    free(m->pw);
    free(m->mime);
    free(m->data);
    memset(m, 0, sizeof(*m));
}

static int feed(TuiClipAsm *a, const char *payload, TuiClipboardMsg *out)
{
    return tui_clipasm_feed(a, payload, strlen(payload), out);
}

static int feed_chunk(TuiClipAsm *a, const char *mime_b64,
                      const unsigned char *bytes, size_t n,
                      TuiClipboardMsg *out)
{
    size_t b64len = NACRE_BASE64_ENCODED_LEN(n);
    char *b64 = (char *)malloc(b64len + 1);
    assert(b64 != NULL);
    nacre_base64_encode(bytes, n, b64, b64len);
    b64[b64len] = '\0';

    static const char prefix[] = "5522;type=read:status=DATA:mime=";
    size_t cap = sizeof(prefix) - 1 + strlen(mime_b64) + 1 + b64len + 1;
    char *p = (char *)malloc(cap);
    assert(p != NULL);
    int len = snprintf(p, cap, "%s%s;%s", prefix, mime_b64, b64);
    assert(len > 0);
    int rc = tui_clipasm_feed(a, p, (size_t)len, out);
    free(p);
    free(b64);
    return rc;
}

static void test_paste_event_types(void)
{
    TuiClipAsm *a = tui_clipasm_new(0);
    assert(a != NULL);
    TuiClipboardMsg m;
    memset(&m, 0, sizeof(m));

    assert(feed(a, "5522;type=read:status=OK:pw=" PW_B64, &m) == 0);
    assert(feed(a,
                "5522;type=read:status=DATA:mime=Lg==;"
                "aW1hZ2UvcG5nIHRleHQvcGxhaW4K",
                &m) == 0);
    assert(feed(a, "5522;type=read:status=DONE:pw=" PW_B64, &m) == 1);

    assert(m.kind == TUI_CLIP_TYPES);
    assert(m.primary == 0);
    assert(m.mime == NULL);
    assert(m.id == NULL);
    assert(m.pw != NULL && strcmp(m.pw, "otp-0123456789abcdef") == 0);
    assert(m.data != NULL);
    assert(strcmp(m.data, "image/png text/plain") == 0);
    assert(m.len == strlen("image/png text/plain"));
    clip_free(&m);
    tui_clipasm_free(a);
}

static void test_primary_flag(void)
{
    TuiClipAsm *a = tui_clipasm_new(0);
    assert(a != NULL);
    TuiClipboardMsg m;
    memset(&m, 0, sizeof(m));

    assert(feed(a, "5522;type=read:status=OK:loc=primary:pw=" PW_B64,
                &m) == 0);
    assert(feed(a, "5522;type=read:status=DATA:mime=Lg==;", &m) == 0);
    assert(feed(a, "5522;type=read:status=DONE", &m) == 1);
    assert(m.kind == TUI_CLIP_TYPES);
    assert(m.primary == 1);
    assert(m.pw != NULL && strcmp(m.pw, "otp-0123456789abcdef") == 0);
    clip_free(&m);
    tui_clipasm_free(a);
}

static void test_empty_clipboard_event(void)
{
    TuiClipAsm *a = tui_clipasm_new(0);
    assert(a != NULL);
    TuiClipboardMsg m;
    memset(&m, 0, sizeof(m));

    assert(feed(a, "5522;type=read:status=OK:pw=" PW_B64, &m) == 0);
    assert(feed(a, "5522;type=read:status=DATA:mime=Lg==", &m) == 0);
    assert(feed(a, "5522;type=read:status=DONE", &m) == 1);
    assert(m.kind == TUI_CLIP_TYPES);
    assert(m.len == 0);
    assert(m.data != NULL && m.data[0] == '\0');
    clip_free(&m);
    tui_clipasm_free(a);
}

static void test_data_split_over_packets(void)
{
    unsigned char pattern[10000];
    for (size_t i = 0; i < sizeof(pattern); i++)
        pattern[i] = (unsigned char)((i * 7 + 3) & 0xFF);

    TuiClipAsm *a = tui_clipasm_new(0);
    assert(a != NULL);
    TuiClipboardMsg m;
    memset(&m, 0, sizeof(m));
    assert(feed(a, "5522;type=read:status=OK", &m) == 0);

    static const char mime[] = "aW1hZ2UvcG5n"; /* image/png */
    assert(feed_chunk(a, mime, pattern, 4096, &m) == 0);
    assert(feed_chunk(a, mime, pattern + 4096, 4096, &m) == 0);
    assert(feed_chunk(a, mime, pattern + 8192, 1808, &m) == 0);
    assert(feed(a, "5522;type=read:status=DONE", &m) == 1);

    assert(m.kind == TUI_CLIP_DATA);
    assert(m.mime != NULL && strcmp(m.mime, "image/png") == 0);
    assert(m.len == sizeof(pattern));
    assert(m.data != NULL && m.data[sizeof(pattern)] == '\0');
    assert(memcmp(m.data, pattern, sizeof(pattern)) == 0);
    clip_free(&m);
    tui_clipasm_free(a);
}

static void test_metadata_key_order(void)
{
    TuiClipAsm *a = tui_clipasm_new(0);
    assert(a != NULL);
    TuiClipboardMsg m;
    memset(&m, 0, sizeof(m));

    assert(feed(a, "5522;type=read:pw=" PW_B64 ":id=req-7:status=OK",
                &m) == 0);
    assert(feed(a,
                "5522;type=read:mime=dGV4dC9wbGFpbg==:id=req-7:"
                "status=DATA;aGVsbG8=",
                &m) == 0);
    assert(feed(a, "5522;type=read:id=req-7:status=DONE", &m) == 1);

    assert(m.kind == TUI_CLIP_DATA);
    assert(m.id != NULL && strcmp(m.id, "req-7") == 0);
    assert(m.pw != NULL && strcmp(m.pw, "otp-0123456789abcdef") == 0);
    assert(m.mime != NULL && strcmp(m.mime, "text/plain") == 0);
    assert(m.data != NULL && strcmp(m.data, "hello") == 0);
    assert(m.len == 5);
    clip_free(&m);
    tui_clipasm_free(a);
}

static void test_error_statuses(void)
{
    TuiClipAsm *a = tui_clipasm_new(0);
    assert(a != NULL);
    TuiClipboardMsg m;
    memset(&m, 0, sizeof(m));

    assert(feed(a, "5522;type=read:status=EPERM", &m) == 1);
    assert(m.kind == TUI_CLIP_ERROR);
    assert(m.data != NULL && strcmp(m.data, "EPERM") == 0);
    assert(m.len == 5);
    assert(m.mime == NULL);
    clip_free(&m);

    assert(feed(a, "5522;type=read:status=ENOSYS", &m) == 1);
    assert(m.kind == TUI_CLIP_ERROR);
    assert(m.data != NULL && strcmp(m.data, "ENOSYS") == 0);
    clip_free(&m);

    /* An open transfer is closed by an error packet and the assembler
     * is idle afterwards. */
    assert(feed(a, "5522;type=read:status=OK:id=9", &m) == 0);
    assert(feed(a, "5522;type=read:status=DATA:mime=dGV4dC9wbGFpbg==;"
                   "aGVsbG8=",
                &m) == 0);
    assert(feed(a, "5522;type=read:status=EBUSY:id=9", &m) == 1);
    assert(m.kind == TUI_CLIP_ERROR);
    assert(m.data != NULL && strcmp(m.data, "EBUSY") == 0);
    assert(m.id != NULL && strcmp(m.id, "9") == 0);
    clip_free(&m);
    assert(feed(a, "5522;type=read:status=DONE", &m) == 0);

    /* Unknown statuses are ignored. */
    assert(feed(a, "5522;type=read:status=MAYBE", &m) == 0);
    tui_clipasm_free(a);
}

static void test_second_ok_discards_first(void)
{
    TuiClipAsm *a = tui_clipasm_new(0);
    assert(a != NULL);
    TuiClipboardMsg m;
    memset(&m, 0, sizeof(m));

    assert(feed(a, "5522;type=read:status=OK:pw=" PW_B64, &m) == 0);
    assert(feed(a, "5522;type=read:status=OK:pw=bmV3LW90cA==", &m) == 0);
    assert(feed(a,
                "5522;type=read:status=DATA:mime=dGV4dC9wbGFpbg==;"
                "aGVsbG8=",
                &m) == 0);
    assert(feed(a, "5522;type=read:status=DONE", &m) == 1);
    assert(m.kind == TUI_CLIP_DATA);
    assert(m.pw != NULL && strcmp(m.pw, "new-otp") == 0);
    clip_free(&m);
    tui_clipasm_free(a);
}

static void test_stray_packets(void)
{
    TuiClipAsm *a = tui_clipasm_new(0);
    assert(a != NULL);
    TuiClipboardMsg m;
    memset(&m, 0, sizeof(m));

    assert(feed(a, "5522;type=read:status=DONE", &m) == 0);
    assert(feed(a,
                "5522;type=read:status=DATA:mime=dGV4dC9wbGFpbg==;"
                "aGVsbG8=",
                &m) == 0);
    /* OK then DONE with no DATA at all. */
    assert(feed(a, "5522;type=read:status=OK", &m) == 0);
    assert(feed(a, "5522;type=read:status=DONE", &m) == 1);
    assert(m.kind == TUI_CLIP_ERROR);
    assert(m.data != NULL && strcmp(m.data, "ENODATA") == 0);
    clip_free(&m);

    assert(feed(a, "5522;type=write:status=OK", &m) == 0);
    assert(feed(a, "type=read:status=OK", &m) == 0);
    tui_clipasm_free(a);
}

static void test_cap_overflow(void)
{
    TuiClipAsm *a = tui_clipasm_new(8);
    assert(a != NULL);
    TuiClipboardMsg m;
    memset(&m, 0, sizeof(m));

    static const unsigned char ten[] = "0123456789";
    assert(feed(a, "5522;type=read:status=OK", &m) == 0);
    assert(feed_chunk(a, "aW1hZ2UvcG5n", ten, sizeof(ten) - 1, &m) == 0);
    assert(feed(a, "5522;type=read:status=DONE", &m) == 1);
    assert(m.kind == TUI_CLIP_ERROR);
    assert(m.data != NULL && strcmp(m.data, "EFBIG") == 0);
    clip_free(&m);
    tui_clipasm_free(a);
}

static void test_invalid_base64_chunks(void)
{
    TuiClipAsm *a = tui_clipasm_new(0);
    assert(a != NULL);
    TuiClipboardMsg m;
    memset(&m, 0, sizeof(m));

    assert(feed(a, "5522;type=read:status=OK", &m) == 0);
    assert(feed(a, "5522;type=read:status=DATA:mime=dGV4dC9wbGFpbg==;!!!!",
                &m) == 0);
    assert(feed(a, "5522;type=read:status=DONE", &m) == 1);
    assert(m.kind == TUI_CLIP_ERROR);
    assert(m.data != NULL && strcmp(m.data, "EIO") == 0);
    clip_free(&m);

    /* A chunk that is not padded to a multiple of four. */
    assert(feed(a, "5522;type=read:status=OK", &m) == 0);
    assert(feed(a, "5522;type=read:status=DATA:mime=dGV4dC9wbGFpbg==;YWJ",
                &m) == 0);
    assert(feed(a, "5522;type=read:status=DONE", &m) == 1);
    assert(m.kind == TUI_CLIP_ERROR);
    assert(m.data != NULL && strcmp(m.data, "EIO") == 0);
    clip_free(&m);
    tui_clipasm_free(a);
}

static void test_second_mime_ignored(void)
{
    TuiClipAsm *a = tui_clipasm_new(0);
    assert(a != NULL);
    TuiClipboardMsg m;
    memset(&m, 0, sizeof(m));

    assert(feed(a, "5522;type=read:status=OK", &m) == 0);
    assert(feed(a,
                "5522;type=read:status=DATA:mime=dGV4dC9wbGFpbg==;"
                "aGVsbG8=",
                &m) == 0);
    assert(feed(a, "5522;type=read:status=DATA:mime=aW1hZ2UvcG5n;AAAA",
                &m) == 0);
    assert(feed(a, "5522;type=read:status=DONE", &m) == 1);
    assert(m.kind == TUI_CLIP_DATA);
    assert(m.mime != NULL && strcmp(m.mime, "text/plain") == 0);
    assert(m.data != NULL && strcmp(m.data, "hello") == 0);
    assert(m.len == 5);
    clip_free(&m);
    tui_clipasm_free(a);
}

static void test_abort(void)
{
    TuiClipAsm *a = tui_clipasm_new(0);
    assert(a != NULL);
    TuiClipboardMsg m;
    memset(&m, 0, sizeof(m));

    assert(tui_clipasm_abort(a, &m) == 0);
    assert(feed(a, "5522;type=read:status=OK:pw=" PW_B64, &m) == 0);
    assert(tui_clipasm_abort(a, &m) == 1);
    assert(m.kind == TUI_CLIP_ERROR);
    assert(m.data != NULL && strcmp(m.data, "EIO") == 0);
    assert(m.pw != NULL && strcmp(m.pw, "otp-0123456789abcdef") == 0);
    clip_free(&m);

    /* Idle again: a following DONE produces nothing. */
    assert(tui_clipasm_abort(a, &m) == 0);
    assert(feed(a, "5522;type=read:status=DONE", &m) == 0);
    tui_clipasm_free(a);
}

int main(void)
{
    printf("Running clipboard read tests...\n");

    RUN_TEST(test_paste_event_types);
    RUN_TEST(test_primary_flag);
    RUN_TEST(test_empty_clipboard_event);
    RUN_TEST(test_data_split_over_packets);
    RUN_TEST(test_metadata_key_order);
    RUN_TEST(test_error_statuses);
    RUN_TEST(test_second_ok_discards_first);
    RUN_TEST(test_stray_packets);
    RUN_TEST(test_cap_overflow);
    RUN_TEST(test_invalid_base64_chunks);
    RUN_TEST(test_second_mime_ignored);
    RUN_TEST(test_abort);

    printf("\n%d/%d tests passed\n", tests_passed, tests_run);
    return tests_passed == tests_run ? 0 : 1;
}
