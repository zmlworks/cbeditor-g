/* C side of the editor: owns I/O, calls the Goose buffer engine. */
#include "gbuf_prelude.h"
#include "gbuf.h"
#include <stdio.h>
#include <string.h>

static sl_u8 S(const char *s) { sl_u8 v = { (uint8_t *)s, (int64_t)strlen(s) }; return v; }

static void dump(const char *title) {
    printf("-- %s (%lld lines)\n", title, (long long)ed_line_count());
    for (int64_t i = 0; i < ed_line_count(); i++) {
        int64_t n; const uint8_t *p = ed_line(i, &n);
        printf("%3lld| %.*s\n", (long long)(i + 1), (int)n, (const char *)p);
    }
}
static void mark(const char *name, int64_t m) {
    printf("   mark %s -> line %lld col %lld\n", name,
           (long long)ed_mark_line(m) + 1, (long long)ed_mark_col(m));
}

int main(int argc, char **argv) {
    goose_init(argc, argv);
    int fails = 0;
#define CHECK(c) do { if (!(c)) { printf("FAIL: %s (line %d)\n", #c, __LINE__); fails++; } } while (0)

    ed_insert_line(0, S("int main(void) {"));
    ed_insert_line(1, S("    return 0;"));
    ed_insert_line(2, S("}"));
    ed_insert_line(0, S("#include <stdio.h>"));        /* insert at the top */
    dump("initial");

    int64_t m_ret = ed_mark_new(2, 4);                 /* on 'return' */
    int64_t m_brace = ed_mark_new(3, 0);               /* on the closing brace */
    mark("ret", m_ret); mark("brace", m_brace);

    ed_insert_line(2, S("    puts(\"hello from Goose\");"));  /* mark lines shift */
    ed_insert_text(3, 4, S("/* ok */ "));             /* text before the mark's column */
    dump("after insert line + insert text");
    mark("ret", m_ret); mark("brace", m_brace);
    CHECK(ed_mark_line(m_ret) == 3 && ed_mark_col(m_ret) == 13);
    CHECK(ed_mark_line(m_brace) == 4);

    ed_delete_text(3, 4, 9);                           /* remove the comment again */
    ed_delete_line(0);                                 /* drop #include */
    dump("after delete text + delete line");
    mark("ret", m_ret);
    CHECK(ed_mark_line(m_ret) == 2 && ed_mark_col(m_ret) == 4);
    { int64_t n; const uint8_t *p = ed_line(2, &n);
      CHECK(n == 13 && memcmp(p, "    return 0;", 13) == 0); }

    /* grow the buffer a lot: earlier marks/links must stay valid */
    for (int i = 0; i < 50000; i++) { ed_insert_text(1, 4, S("x")); ed_delete_text(1, 4, 1); }
    for (int i = 0; i < 100000; i++) ed_undo();
    dump("after 100000 edits + 100000 undos");
    mark("ret", m_ret);
    CHECK(ed_mark_line(m_ret) == 2);
    { int64_t n; ed_line(1, &n); CHECK(n == (int64_t)strlen("    puts(\"hello from Goose\");")); }

    while (ed_undo()) {}                               /* undo everything */
    dump("after undoing all");
    CHECK(ed_line_count() == 0);

    printf("store: %lld line records, %lld bytes, one contiguous region\n",
           (long long)ed_store_records(), (long long)ed_store_bytes());
    printf(fails ? "TESTS FAILED: %d\n" : "ALL TESTS PASSED\n", fails);
    return fails != 0;
}
