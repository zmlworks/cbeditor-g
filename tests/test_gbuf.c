/* Linux unit tests for gbuf (the VM shim maps VirtualAlloc to mmap/mprotect).
   build: gcc -O2 -DGB_DEBUG -o /tmp/test_gbuf tests/test_gbuf.c   (see tests/run.sh) */
#define _DEFAULT_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/resource.h>
#include "../gbuf.c"

static int fails;
#define CHECK(c) do { if (!(c)) { printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); fails++; } } while (0)
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }
static long rssKB(void) {
    FILE *f = fopen("/proc/self/status", "r"); char b[256]; long v = 0;
    while (f && fgets(b, sizeof b, f)) if (!strncmp(b, "VmRSS:", 6)) v = atol(b + 6);
    if (f) fclose(f);
    return v;
}
static uint64_t rng = 88172645463325252ull;
static uint32_t rnd(void) { rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17; return (uint32_t)(rng >> 11); }
static size_t rn(size_t n) { return n ? rnd() % n : 0; }

/* ---- reference model: a flat UTF-16 array and an undo log of (pos, deleted, inserted) ---- */
typedef struct { gb_char *s; size_t n, cap; } Str;
static void sput(Str *t, size_t p, size_t d, const gb_char *s, size_t n) {
    if (t->n - d + n + 1 > t->cap) { t->cap = (t->n - d + n + 1) * 2; t->s = realloc(t->s, t->cap * sizeof(gb_char)); }
    memmove(t->s + p + n, t->s + p + d, (t->n - p - d) * sizeof(gb_char));
    if (n) memcpy(t->s + p, s, n * sizeof(gb_char));
    t->n = t->n - d + n;
}
typedef struct { int grp; size_t p; Str del, ins; size_t cb, ab; } ROp;
typedef struct { Str t; ROp *u, *r; size_t nu, nr, cu, cr; } Ref;
static void rclearR(Ref *m) { for (size_t i = 0; i < m->nr; i++) { free(m->r[i].del.s); free(m->r[i].ins.s); } m->nr = 0; }
static void redit(Ref *m, size_t p, size_t d, const gb_char *s, size_t n, int grp, size_t cb, size_t ab) {
    rclearR(m);
    if (m->nu == m->cu) { m->cu = m->cu ? m->cu * 2 : 64; m->u = realloc(m->u, m->cu * sizeof(ROp)); }
    ROp *o = &m->u[m->nu++]; memset(o, 0, sizeof *o);
    o->grp = grp; o->p = p; o->cb = cb; o->ab = ab;
    sput(&o->del, 0, 0, m->t.s + p, d); sput(&o->ins, 0, 0, s, n);
    sput(&m->t, p, d, s, n);
}
static int rundo(Ref *m, size_t *cb, size_t *ab) {
    if (!m->nu) return 0;
    int grp = m->u[m->nu - 1].grp;
    while (m->nu && m->u[m->nu - 1].grp == grp) {
        ROp o = m->u[--m->nu];
        sput(&m->t, o.p, o.ins.n, o.del.s, o.del.n);
        *cb = o.cb; *ab = o.ab;
        if (m->nr == m->cr) { m->cr = m->cr ? m->cr * 2 : 64; m->r = realloc(m->r, m->cr * sizeof(ROp)); }
        m->r[m->nr++] = o;
    }
    return 1;
}
static int rredo(Ref *m, size_t *cp) {
    if (!m->nr) return 0;
    int grp = m->r[m->nr - 1].grp;
    while (m->nr && m->r[m->nr - 1].grp == grp) {
        ROp o = m->r[--m->nr];
        sput(&m->t, o.p, o.del.n, o.ins.s, o.ins.n);
        *cp = o.p + o.ins.n;
        if (m->nu == m->cu) { m->cu = m->cu ? m->cu * 2 : 64; m->u = realloc(m->u, m->cu * sizeof(ROp)); }
        m->u[m->nu++] = o;
    }
    return 1;
}
static void rfree(Ref *m) { rclearR(m); for (size_t i = 0; i < m->nu; i++) { free(m->u[i].del.s); free(m->u[i].ins.s); } free(m->u); free(m->r); free(m->t.s); memset(m, 0, sizeof *m); }

static int same(GB *g, const Str *t) {
    if (gb_len(g) != t->n) return 0;
    if (!gb_check(g)) return 0;
    gb_char *b = malloc((t->n + 1) * sizeof(gb_char));
    gb_get(g, 0, t->n, b);
    int ok = !memcmp(b, t->s, t->n * sizeof(gb_char));
    free(b);
    /* line index vs reference */
    size_t L = 0;
    for (size_t i = 0; ok && i < t->n; i++) if (t->s[i] == '\n') { L++; if (gb_line_start(g, L) != i + 1) ok = 0; }
    return ok && gb_lines(g) == L + 1;
}
static size_t w(gb_char *d, const char *s) { size_t n = 0; while (s[n]) { d[n] = (unsigned char)s[n]; n++; } return n; }
static gb_char W[1 << 16];
#define S(str) W, w(W, str)
static int eqs(GB *g, const char *s) { Str t = {0}; gb_char b[4096]; size_t n = w(b, s); sput(&t, 0, 0, b, n); int r = same(g, &t); free(t.s); return r; }

/* ---------------------------------------------------------------- */
static size_t cbL, cbR, cbI, cbOff, cbN;
static void onSplice(void *ctx, size_t L, size_t r, size_t i, size_t off) { (void)ctx; cbL = L; cbR = r; cbI = i; cbOff = off; cbN++; }

static void t_basic(void) {
    printf("basic: insert/delete lines and text\n");
    GB *g = gb_new(onSplice, NULL);
    CHECK(gb_len(g) == 0 && gb_lines(g) == 1 && gb_check(g));
    gb_raw_replace(g, 0, 0, S("hello world"));
    CHECK(eqs(g, "hello world")); CHECK(cbL == 0 && cbR == 1 && cbI == 1);
    gb_raw_replace(g, 5, 0, S("\nbig\n"));
    CHECK(eqs(g, "hello\nbig\n world")); CHECK(gb_lines(g) == 3 && gb_line_start(g, 2) == 10 && gb_line_end(g, 0) == 5);
    gb_raw_replace(g, 6, 0, S("line A\nline B\n"));            /* whole lines: no record copying */
    CHECK(eqs(g, "hello\nline A\nline B\nbig\n world")); CHECK(cbOff == GB_NOOFF && cbI == 2 && cbR == 0);
    gb_raw_replace(g, 6, 14, NULL, 0);                         /* delete whole lines */
    CHECK(eqs(g, "hello\nbig\n world")); CHECK(cbOff == GB_NOOFF && cbR == 2 && cbI == 0);
    gb_raw_replace(g, 3, 8, S("P"));                           /* across lines */
    CHECK(eqs(g, "helPworld"));
    gb_raw_replace(g, 0, gb_len(g), NULL, 0);
    CHECK(eqs(g, ""));
    gb_set_text(g, S("a\r\nb\rc\n\0d"));                       /* CR LF / CR / NUL normalisation */
    CHECK(eqs(g, "a\nb\nc\n"));
    { gb_char x[] = { 'a', '\r', 0, '\n', 'b' }; gb_set_text(g, x, 5); CHECK(eqs(g, "a\n\nb")); }   /* as NormalizeNewlines */
    gb_load_begin(g); { gb_char a[] = { 'x', '\r' }, b[] = { '\n', 'y' }; gb_load_feed(g, a, 2); gb_load_feed(g, b, 2); } gb_load_end(g);
    CHECK(eqs(g, "x\ny"));                                      /* CR LF split over two pieces */
    size_t n; const gb_char *t = gb_line_text(g, 0, &n); CHECK(n == 1 && t[0] == 'x');
    CHECK(gb_at(g, 2) == 'y' && gb_at(g, 1) == '\n');
    CHECK(gb_ptr(g, 0, 2) != NULL && gb_ptr(g, 0, 3) == NULL);
    CHECK(gb_line_of(g, 0) == 0 && gb_line_of(g, 2) == 1 && gb_line_of(g, 3) == 1);
    gb_free(g);
}

static void t_undo(void) {
    printf("undo/redo: random grouped edits against a reference model\n");
    GB *g = gb_new(NULL, NULL); Ref m = {0};
    gb_char ins[64]; int grp = 1; size_t steps = 0, und = 0, red = 0;
    for (int round = 0; round < 20000; round++) {
        size_t len = gb_len(g), r = rn(100);
        if (r < 12) {
            size_t cb1, ab1, cb2, ab2; int a = gb_undo(g, &cb1, &ab1), b = rundo(&m, &cb2, &ab2);
            CHECK(a == b); if (a) { CHECK(cb1 == cb2 && ab1 == ab2); und++; }
        } else if (r < 20) {
            size_t c1, c2; int a = gb_redo(g, &c1), b = rredo(&m, &c2);
            CHECK(a == b); if (a) { CHECK(c1 == c2); red++; }
        } else {
            if (rn(10) < 3) grp++;
            size_t p = rn(len + 1), d = rn(4) == 0 ? rn(len - p + 1) % 40 : (rn(2) ? 0 : rn(len - p + 1) % 3), n = rn(3) ? rn(4) : rn(30);
            if (len > 3000) d = len - p < 200 ? len - p : 200, n = 0;
            for (size_t i = 0; i < n; i++) ins[i] = rn(6) == 0 ? '\n' : (gb_char)('a' + rn(26));
            if (rn(5) == 0 && n) ins[n - 1] = '\n';
            if (!d && !n) continue;
            if (p == 0 || rn(3) == 0) { size_t L = gb_line_of(g, p); p = gb_line_start(g, L); }   /* line-aligned edits too */
            if (p + d > len) d = len - p;
            gb_edit(g, p, d, ins, n, grp, p, p + d); redit(&m, p, d, ins, n, grp, p, p + d);
            steps++;
        }
        if (!same(g, &m.t)) { printf("  FAIL mismatch at round %d\n", round); fails++; break; }
        if (gb_undo_count(g) == 0) CHECK(m.nu == 0);
        if (round % 997 == 0) gb_gc_step(g, 4096);
    }
    /* undo everything, redo everything */
    size_t cb, ab, cp; while (gb_undo(g, &cb, &ab)) rundo(&m, &cb, &ab);
    CHECK(same(g, &m.t)); CHECK(gb_len(g) == 0);
    while (gb_redo(g, &cp)) rredo(&m, &cp);
    CHECK(same(g, &m.t));
    printf("  %zu edits, %zu undos, %zu redos, final length %zu, lines %zu\n", steps, und, red, gb_len(g), gb_lines(g));
    rfree(&m); gb_free(g);
}

static void t_marks(void) {
    printf("marks follow edits (and undo / redo)\n");
    GB *g = gb_new(NULL, NULL);
    gb_set_text(g, S("alpha\nbeta\ngamma\n"));
    size_t a = gb_mark_add(g, 7), b = gb_mark_add(g, 13), c = gb_mark_add(g, 2);   /* e(t)a, ga(m)ma, al(p)ha */
    gb_edit(g, 6, 0, S("NEW\n"), 1, 0, 0);                       /* insert a line before beta */
    CHECK(gb_mark_get(g, a) == 11 && gb_mark_get(g, b) == 17 && gb_mark_get(g, c) == 2);
    gb_edit(g, 0, 0, S("xx"), 2, 0, 0);                          /* type at the start */
    CHECK(gb_mark_get(g, a) == 13 && gb_mark_get(g, b) == 19 && gb_mark_get(g, c) == 4);
    gb_edit(g, 12, 3, NULL, 0, 3, 0, 0);                         /* delete around mark a ("bet") */
    CHECK(gb_mark_get(g, a) == 12 && gb_mark_get(g, b) == 16);
    size_t cb, ab, cp;
    gb_undo(g, &cb, &ab);                                        /* text back: a stays at the edit start */
    CHECK(gb_mark_get(g, b) == 19 && gb_mark_get(g, a) == 12);
    gb_undo(g, &cb, &ab); gb_undo(g, &cb, &ab);
    CHECK(eqs(g, "alpha\nbeta\ngamma\n")); CHECK(gb_mark_get(g, b) == 13 && gb_mark_get(g, c) == 2);
    gb_redo(g, &cp); CHECK(gb_mark_get(g, b) == 17);
    /* a 100 KB line: marks after an edit in a long line */
    gb_char *big = malloc(200000); for (int i = 0; i < 100000; i++) big[i] = 'a' + i % 26;
    gb_set_text(g, big, 100000); size_t e = gb_mark_add(g, 90000);
    gb_edit(g, 10, 0, S("HELLO"), 1, 0, 0); CHECK(gb_mark_get(g, e) == 90005);
    gb_undo(g, &cb, &ab); CHECK(gb_mark_get(g, e) == 90000);
    free(big); gb_free(g);
}

static void t_long(void) {
    printf("long lines: typing / Backspace / Delete in a 2 MB line, undo by groups\n");
    GB *g = gb_new(NULL, NULL); Ref m = {0};
    size_t N = 1 << 20; gb_char *big = malloc(N * 2); for (size_t i = 0; i < N; i++) big[i] = 'a' + i % 26;
    gb_set_text(g, big, N); sput(&m.t, 0, 0, big, N);
    gb_stats st0; gb_get_stats(g, &st0);
    double t0 = now(); int grp = 1;
    for (int i = 0; i < 20000; i++) {
        size_t len = gb_len(g), p, d = 0, n = 0; gb_char c[2];
        int k = rn(10);
        if (k < 6) { p = 500000 + (size_t)(i % 7000); if (p > len) p = len; c[0] = 'X'; n = 1; }
        else if (k < 8) { p = 400000; d = 1; }
        else { p = 300000 + rn(1000); d = 1; c[0] = 'Q'; n = 1; }
        if (rn(50) == 0) grp++;
        gb_edit(g, p, d, c, n, grp, p, p); redit(&m, p, d, c, n, grp, p, p);
    }
    double t1 = now();
    CHECK(same(g, &m.t));
    gb_stats st; gb_get_stats(g, &st);
    printf("  20000 edits in one 1M-unit line: %.1f ms, undo history %zu KB in %zu records, text region %zu -> %zu KB\n",
           (t1 - t0) * 1e3, st.histBytes / 1024, st.undoOps, st0.textUsed / 1024, st.textUsed / 1024);
    CHECK(st.histBytes < 2 * 1024 * 1024);
    size_t cb, ab, cp; int u = 0;
    while (gb_undo(g, &cb, &ab)) { rundo(&m, &cb, &ab); if (++u % 50 == 0) CHECK(same(g, &m.t)); }
    CHECK(same(g, &m.t)); CHECK(gb_len(g) == N);
    while (gb_redo(g, &cp)) rredo(&m, &cp);
    CHECK(same(g, &m.t));
    /* split the long line with Enter and join it back, then undo */
    gb_edit(g, 1000, 0, S("\n"), ++grp, 0, 0); redit(&m, 1000, 0, S("\n"), grp, 0, 0);
    gb_edit(g, 1000, 1, NULL, 0, ++grp, 0, 0); redit(&m, 1000, 1, NULL, 0, grp, 0, 0);
    gb_edit(g, 1000, 0, S("Z"), grp, 0, 0); redit(&m, 1000, 0, S("Z"), grp, 0, 0);
    CHECK(same(g, &m.t));
    for (int i = 0; i < 2; i++) { gb_undo(g, &cb, &ab); rundo(&m, &cb, &ab); CHECK(same(g, &m.t)); }
    gb_gc_full(g); CHECK(same(g, &m.t));
    while (gb_undo(g, &cb, &ab)) rundo(&m, &cb, &ab);
    CHECK(same(g, &m.t));
    free(big); rfree(&m); gb_free(g);
}

static void t_stress(void) {
    printf("stress: 100,000 edits (typing, Enter, deletes, pastes, undo/redo) with idle compaction\n");
    GB *g = gb_new(NULL, NULL); Ref m = {0};
    { gb_char *b = malloc(2 * 400000); size_t n = 0; for (int L = 0; L < 10000; L++) { for (int i = 0; i < 30; i++) b[n++] = 'a' + rn(26); b[n++] = '\n'; }
      gb_set_text(g, b, n); sput(&m.t, 0, 0, b, n); free(b); }
    g->gcAt = g->txt[g->cur].used + (1 << 20);   /* small threshold so idle compaction runs during the test */
    gb_char ins[600]; int grp = 1; size_t caret = 1000;
    double t0 = now(), tcheck = 0; unsigned gcSteps = 0;
    for (int i = 0; i < 100000; i++) {
        size_t len = gb_len(g), p, d = 0, n = 0; int k = rn(100);
        if (caret > len) caret = len;
        if (k < 55) { ins[0] = 'a' + rn(26); n = 1; p = caret; }                    /* typing at the caret */
        else if (k < 62) { ins[0] = '\n'; n = 1; p = caret; grp++; }               /* Enter */
        else if (k < 72) { p = caret ? caret - 1 : 0; d = caret ? 1 : 0; }         /* Backspace */
        else if (k < 76) { p = caret; d = len - p > 0; }                           /* Delete */
        else if (k < 80) { grp++; p = rn(len + 1); n = 1 + rn(500); for (size_t j = 0; j < n; j++) ins[j] = rn(20) ? 'a' + rn(26) : '\n'; } /* paste */
        else if (k < 83) { grp++; p = rn(len + 1); d = rn(len - p + 1) % 300; }    /* delete selection */
        else if (k < 86) { grp++; caret = rn(len + 1); continue; }                 /* caret jump */
        else if (k < 93) { size_t cb, ab; if (gb_undo(g, &cb, &ab)) { rundo(&m, &cb, &ab); caret = cb; } grp++; goto check; }
        else if (k < 97) { size_t cp; if (gb_redo(g, &cp)) { rredo(&m, &cp); caret = cp; } grp++; goto check; }
        else { if (!gb_gc_step(g, 1 << 16)) gcSteps++; continue; }
        if (!d && !n) continue;
        gb_edit(g, p, d, ins, n, grp, caret, caret); redit(&m, p, d, ins, n, grp, caret, caret);
        caret = p + n;
    check:
        if (i % 5000 == 0 || i == 99999) {
            double a = now();
            if (!same(g, &m.t)) { printf("  FAIL mismatch at edit %d\n", i); fails++; break; }
            tcheck += now() - a;
        }
    }
    double t1 = now();
    gb_stats st; gb_get_stats(g, &st);
    printf("  %.0f ms (%.2f us/op, excluding checks), %zu lines, undo records %zu, link refs %zu, compactions %u (+%u partial steps)\n",
           (t1 - t0 - tcheck) * 1e3, (t1 - t0 - tcheck) * 1e6 / 100000, gb_lines(g), st.undoOps, st.linkRefs, st.gcRuns, gcSteps);
    printf("  text region: %zu KB used, %zu KB committed; old versions held for undo ~%zu KB\n", st.textUsed / 1024, st.textCommitted / 1024, st.histBytes / 1024);
    /* compaction keeps content and undo */
    gb_gc_full(g); CHECK(same(g, &m.t));
    gb_stats s2; gb_get_stats(g, &s2);
    printf("  full compaction: %zu KB -> %zu KB live\n", st.textUsed / 1024, s2.textUsed / 1024);
    size_t cb, ab, cp; int nund = 0;
    while (gb_undo(g, &cb, &ab)) { rundo(&m, &cb, &ab); if (++nund % 3000 == 0) { CHECK(same(g, &m.t)); gb_gc_step(g, 1 << 15); } }
    CHECK(same(g, &m.t));
    gb_gc_full(g); CHECK(same(g, &m.t));
    int nred = 0; while (gb_redo(g, &cp)) { rredo(&m, &cp); if (++nred % 3000 == 0) CHECK(same(g, &m.t)); }
    CHECK(same(g, &m.t));
    printf("  after compaction: undid %d groups and redid %d groups, content verified\n", nund, nred);
    rfree(&m); gb_free(g);
}

static void t_gc(void) {
    printf("compaction: interleaved with edits/undo, content and undo stay correct\n");
    GB *g = gb_new(NULL, NULL); Ref m = {0};
    gb_char ins[100]; int grp = 1;
    for (int round = 0; round < 40; round++) {
        for (int i = 0; i < 3000; i++) {
            size_t len = gb_len(g), p = rn(len + 1), n = 1 + rn(60), d = rn(4) ? 0 : rn(len - p + 1) % 50;
            for (size_t j = 0; j < n; j++) ins[j] = rn(8) ? 'a' + rn(26) : '\n';
            if (rn(3) == 0) grp++;
            gb_edit(g, p, d, ins, n, grp, 0, 0); redit(&m, p, d, ins, n, grp, 0, 0);
            if (rn(5) == 0) { size_t cb, ab; if (gb_undo(g, &cb, &ab)) rundo(&m, &cb, &ab); }
            if (rn(9) == 0) { size_t cp; if (gb_redo(g, &cp)) rredo(&m, &cp); }
            if (g->gc || rn(50) == 0) { if (!g->gc) { g->gcAt = 0; } gb_gc_step(g, 2000); }
        }
        if (!same(g, &m.t)) { printf("  FAIL round %d\n", round); fails++; break; }
    }
    gb_stats st; gb_get_stats(g, &st);
    printf("  %u compactions completed during 120k edits; last: %zu KB live, %zu KB released\n", st.gcRuns, st.lastGcLive / 1024, st.lastGcFreed / 1024);
    CHECK(st.gcRuns > 10);
    size_t cb, ab, cp; while (gb_undo(g, &cb, &ab)) { rundo(&m, &cb, &ab); if (g->gc) gb_gc_step(g, 1000); }
    CHECK(same(g, &m.t)); CHECK(gb_len(g) == 0);
    while (gb_redo(g, &cp)) { rredo(&m, &cp); if (rn(100) == 0) gb_gc_full(g); }
    CHECK(same(g, &m.t));
    rfree(&m); gb_free(g);
}

static void t_load(void) {
    printf("load: 50 MB / 1M lines\n");
    size_t N = 25u << 20;                   /* 25M UTF-16 units = 50 MB */
    gb_char *b = malloc(N * 2); size_t n = 0, lines = 0;
    while (n < N) { size_t k = 10 + rn(26); for (size_t i = 0; i < k && n < N - 2; i++) b[n++] = 'a' + rn(26); b[n++] = '\r'; b[n++] = '\n'; lines++; if (n + 50 > N) break; }
    long r0 = rssKB();
    GB *g = gb_new(NULL, NULL);
    double t0 = now();
    gb_load_begin(g);
    for (size_t i = 0; i < n; i += 1 << 20) gb_load_feed(g, b + i, n - i < (1u << 20) ? n - i : 1u << 20);
    gb_load_end(g);
    double t1 = now();
    long r1 = rssKB();
    printf("  %zu lines, %.1f MB text: load %.0f ms, RSS +%ld MB (text %zu MB in records)\n", gb_lines(g), n * 2 / 1048576.0, (t1 - t0) * 1e3, (r1 - r0) / 1024, g->txt[g->cur].used >> 20);
    CHECK(gb_lines(g) == lines + 1);
    /* random access / scrolling / typing at the end of a big document */
    t0 = now(); size_t sum = 0;
    for (int i = 0; i < 1000000; i++) { size_t L = rn(gb_lines(g)); size_t k; const gb_char *t = gb_line_text(g, L, &k); sum += k ? t[0] : 0; }
    t1 = now(); printf("  1M random line reads: %.0f ms\n", (t1 - t0) * 1e3);
    t0 = now(); for (size_t i = 0; i < gb_len(g); i++) sum += gb_at(g, i); t1 = now();
    printf("  sequential gb_at over all %zu units: %.0f ms\n", gb_len(g), (t1 - t0) * 1e3);
    t0 = now(); for (int i = 0; i < 10000; i++) { size_t p = gb_line_start(g, 10 + (size_t)(i / 50)); gb_edit(g, p + 3, 0, S("x"), i / 50, 0, 0); } t1 = now();
    printf("  10,000 typed chars near the top: %.1f ms (%.2f us/char)\n", (t1 - t0) * 1e3, (t1 - t0) * 1e6 / 10000);
    t0 = now(); for (int i = 0; i < 1000; i++) { size_t p = gb_line_start(g, 100 + (size_t)i); gb_edit(g, p, 0, S("\n"), 10000 + i, 0, 0); } t1 = now();
    printf("  1,000 Enter presses near the top: %.1f ms (%.1f us each)\n", (t1 - t0) * 1e3, (t1 - t0) * 1e6 / 1000);
    size_t cb, ab; t0 = now(); while (gb_undo(g, &cb, &ab)); t1 = now();
    printf("  undo all: %.1f ms\n", (t1 - t0) * 1e3);
    t0 = now(); gb_gc_full(g); t1 = now();
    printf("  full compaction of the 50 MB document: %.0f ms\n", (t1 - t0) * 1e3);
    t0 = now(); gb_raw_replace(g, 0, gb_len(g) / 2, NULL, 0); t1 = now();
    printf("  delete first half (raw): %.0f ms\n", (t1 - t0) * 1e3);
    CHECK(gb_check(g));
    if (sum == 1) printf(" ");
    free(b); gb_free(g);
}

int main(int argc, char **argv) {
    int only = argc > 1 ? atoi(argv[1]) : 0;
    double t0 = now();
    if (!only || only == 1) t_basic();
    if (!only || only == 2) t_undo();
    if (!only || only == 3) t_marks();
    if (!only || only == 4) t_long();
    if (!only || only == 5) t_stress();
    if (!only || only == 6) t_gc();
    if (!only || only == 7) t_load();
    printf("%s (%d failures, %.1f s)\n", fails ? "FAILED" : "ALL PASSED", fails, now() - t0);
    return fails != 0;
}
