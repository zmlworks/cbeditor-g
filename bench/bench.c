/* Old (CBEditor 1.4.1 piece table + string undo) vs new (gbuf) on the same workloads, on Linux.
   The old engine's code is taken verbatim from the original editor.c (bench/old_*.inc, extracted by
   bench/run.sh) with a few Win32 shims. Run each engine in its own process for clean RSS numbers:
     bench old | bench new */
#define _DEFAULT_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <time.h>
#include <sys/mman.h>

#ifdef OLD
#include <stddef.h>
/* ---- Win32 shims for the old code ---- */
typedef uint16_t WCHAR; typedef int BOOL; typedef unsigned char BYTE;
#define TRUE 1
#define FALSE 0
#undef L
#define MEM_RESERVE 1
#define MEM_COMMIT 2
#define PAGE_READWRITE 4
#define MEM_RELEASE 8
#define MEM_DECOMMIT 16
static void *VirtualAlloc(void *a, size_t n, int t, int p) {
    (void)a; (void)t; (void)p;
    size_t *q = mmap(NULL, n + 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (q == MAP_FAILED) return NULL;
    q[0] = n + 4096; return (char *)q + 4096;
}
static int VirtualFree(void *p, size_t n, int t) {
    if (t == MEM_RELEASE) { size_t *q = (size_t *)((char *)p - 4096); munmap(q, q[0]); }
    else madvise(p, n, MADV_DONTNEED);
    return 1;
}
static const WCHAR *wmemchr16(const WCHAR *p, WCHAR c, size_t n) { for (; n; n--, p++) if (*p == c) return p; return NULL; }
#define wmemchr(p, c, n) wmemchr16(p, c, n)
static void NoMem(void) { fprintf(stderr, "out of memory\n"); exit(1); }
static void *xrealloc(void *p, size_t n) { void *q = realloc(p, n ? n : 1); if (!q) NoMem(); return q; }
static void *xmalloc(size_t n) { return xrealloc(NULL, n); }
#define APPNAME "x"
#include "old_storage.inc"
static size_t g_caret, g_anchor; static BOOL g_modified;
#include "old_undo.inc"
static const char *E = "old (CBEditor 1.4.1 piece table)";
static size_t NormalizeNewlines(WCHAR *t, size_t n) {
    size_t k = 0;
    for (size_t i = 0; i < n; i++) { WCHAR c = t[i]; if (c == '\r') { if (i + 1 < n && t[i + 1] == '\n') i++; c = '\n'; } if (c == 0) continue; t[k++] = c; }
    return k;
}
static void e_load(const WCHAR *raw, size_t n) {
    WCHAR *w = OrgAlloc(n); memcpy(w, raw, n * 2);
    size_t wn = NormalizeNewlines(w, n); w[wn] = 0; Decommit(w + wn + 1, w + n + 1);
    PtAdopt(w, wn, n); RebuildLines(); OpClear(&g_undo); OpClear(&g_redo);
}
static void e_edit(size_t p, size_t d, const WCHAR *s, size_t n, int grp) { g_grp = grp; g_caret = g_anchor = p; EditDelete(p, d); EditInsert(p, s, n); }
static int e_undo(void) {
    if (!g_undo.n) return 0;
    int grp = g_undo.v[g_undo.n - 1].grp;
    while (g_undo.n && g_undo.v[g_undo.n - 1].grp == grp) { Op o = g_undo.v[--g_undo.n]; if (o.ins) RawDelete(o.pos, o.n); else RawInsert(o.pos, o.s, o.n); OpPush(&g_redo, o); }
    return 1;
}
static int e_redo(void) {
    if (!g_redo.n) return 0;
    int grp = g_redo.v[g_redo.n - 1].grp;
    while (g_redo.n && g_redo.v[g_redo.n - 1].grp == grp) { Op o = g_redo.v[--g_redo.n]; if (o.ins) RawInsert(o.pos, o.s, o.n); else RawDelete(o.pos, o.n); OpPush(&g_undo, o); }
    return 1;
}
static size_t e_len(void) { return DocLen(); }
static size_t e_lines(void) { return g_nl; }
static size_t e_linestart(size_t L) { return LineStart(L); }
static WCHAR e_at(size_t i) { return DocAt(i); }
static void e_idle(void) { CompactStep(1 << 16); if (g_gcDue) ReleaseUnused(); }
static size_t e_undobytes(void) { size_t b = g_undo.cap * sizeof(Op) + g_redo.cap * sizeof(Op); for (size_t i = 0; i < g_undo.n; i++) b += g_undo.v[i].cap * 2 + 16; for (size_t i = 0; i < g_redo.n; i++) b += g_redo.v[i].cap * 2 + 16; return b; }
static size_t e_textbytes(void) { size_t b = g_npc * sizeof(Piece); for (size_t i = 0; i < g_nblk; i++) b += g_blk[i].cap * 2; return b; }
#else
#include "../gbuf.c"
typedef uint16_t WCHAR;
typedef struct { unsigned li; int rows; } LineMeta;   /* what the editor keeps per line (same as the old engine) */
static LineMeta *g_lm; static size_t g_lmcap, g_lmn;
static void onSplice(void *c, size_t L, size_t nRem, size_t nIns, size_t off) {
    (void)c; (void)off;
    size_t nn = g_lmn - nRem + nIns;
    if (nn > g_lmcap) { g_lmcap = nn + nn / 2 + 64; g_lm = realloc(g_lm, g_lmcap * sizeof(LineMeta)); }
    if (nRem != nIns) memmove(g_lm + L + nIns, g_lm + L + nRem, (g_lmn - L - nRem) * sizeof(LineMeta));
    memset(g_lm + L, 0, nIns * sizeof(LineMeta)); g_lmn = nn;
}
static GB *G;
static const char *E = "new (gbuf)";
static void e_load(const WCHAR *raw, size_t n) {
    if (!G) G = gb_new(onSplice, NULL);
    gb_load_begin(G);
    for (size_t i = 0; i < n; i += 1 << 21) gb_load_feed(G, raw + i, n - i < (1u << 21) ? n - i : 1u << 21);
    gb_load_end(G);
    g_lmn = gb_lines(G); g_lmcap = g_lmn + g_lmn / 2 + 64; free(g_lm); g_lm = calloc(g_lmcap, sizeof(LineMeta));
}
static void e_edit(size_t p, size_t d, const WCHAR *s, size_t n, int grp) { gb_edit(G, p, d, s, n, grp, p, p); }
static int e_undo(void) { size_t a, b; return gb_undo(G, &a, &b); }
static int e_redo(void) { size_t a; return gb_redo(G, &a); }
static size_t e_len(void) { return gb_len(G); }
static size_t e_lines(void) { return gb_lines(G); }
static size_t e_linestart(size_t L) { return gb_line_start(G, L); }
static WCHAR e_at(size_t i) { return gb_at(G, i); }
static void e_idle(void) { gb_gc_step(G, 1 << 20); }
static size_t e_undobytes(void) { gb_stats s; gb_get_stats(G, &s); return s.histBytes + G->undo.used + G->redo.used + G->links.used; }
static size_t e_textbytes(void) { gb_stats s; gb_get_stats(G, &s); return s.textCommitted; }
#endif

static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }
static long rssKB(void) { FILE *f = fopen("/proc/self/status", "r"); char b[256]; long v = 0; while (f && fgets(b, sizeof b, f)) if (!strncmp(b, "VmRSS:", 6)) v = atol(b + 6); if (f) fclose(f); return v; }
static uint64_t rng = 88172645463325252ull;
static uint32_t rnd(void) { rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17; return (uint32_t)(rng >> 11); }
static size_t rn(size_t n) { return n ? rnd() % n : 0; }
static uint64_t sum;

int main(void) {
    printf("== %s ==\n", E);
    /* 1. 50 MB / ~1M lines CRLF document */
    size_t N = 25u << 20; WCHAR *raw = malloc(N * 2); size_t n = 0;
    while (n + 50 < N) { size_t k = 10 + rn(26); for (size_t i = 0; i < k; i++) raw[n++] = 'a' + rn(26); raw[n++] = '\r'; raw[n++] = '\n'; }
    long r0 = rssKB(); double t0 = now();
    e_load(raw, n);
    double t1 = now(); long r1 = rssKB();
    printf("load 50 MB, %zu lines: %.0f ms, RSS +%ld MB\n", e_lines(), (t1 - t0) * 1e3, (r1 - r0) / 1024);
    free(raw); r1 = rssKB();
    t0 = now(); for (size_t i = 0; i < e_len(); i++) sum += e_at(i); t1 = now();
    printf("sequential read of all %zu units: %.0f ms\n", e_len(), (t1 - t0) * 1e3);
    /* 2. typing and Enter near the top */
    t0 = now(); for (int i = 0; i < 20000; i++) { WCHAR c = 'x'; size_t p = e_linestart(10 + (size_t)(i / 40)) + 3 + (size_t)(i % 40); e_edit(p, 0, &c, 1, i / 40 + 1); } t1 = now();
    printf("20,000 typed chars (500 groups) near the top: %.1f ms (%.2f us/char)\n", (t1 - t0) * 1e3, (t1 - t0) * 1e6 / 20000);
    t0 = now(); for (int i = 0; i < 1000; i++) { WCHAR c = '\n'; size_t p = e_linestart(100 + (size_t)i) + 5; e_edit(p, 0, &c, 1, 1000 + i); } t1 = now();
    printf("1,000 Enter presses near the top: %.1f ms (%.0f us each)\n", (t1 - t0) * 1e3, (t1 - t0) * 1e6 / 1000);
    t0 = now(); int u = 0; while (e_undo()) u++; t1 = now();
    printf("undo all %d groups: %.1f ms\n", u, (t1 - t0) * 1e3);
    t0 = now(); while (e_redo()); t1 = now();
    printf("redo all: %.1f ms\n", (t1 - t0) * 1e3);
    /* 3. 200k mixed edits in a 2 MB document */
    {
        size_t M = 1 << 20; WCHAR *b = malloc(M * 2); size_t m = 0;
        while (m + 40 < M) { for (int i = 0; i < 40; i++) b[m++] = 'a' + rn(26); b[m++] = '\n'; }
        e_load(b, m); free(b);
        long q0 = rssKB(); WCHAR ins[300]; int grp = 1; size_t caret = 5000;
        t0 = now();
        for (int i = 0; i < 200000; i++) {
            size_t len = e_len(), p, d = 0, k = 0; int r = rn(100);
            if (caret > len) caret = len;
            if (r < 60) { ins[0] = 'a' + rn(26); k = 1; p = caret; }
            else if (r < 67) { ins[0] = '\n'; k = 1; p = caret; grp++; }
            else if (r < 77) { p = caret ? caret - 1 : 0; d = caret ? 1 : 0; }
            else if (r < 80) { grp++; p = rn(len + 1); k = 1 + rn(200); for (size_t j = 0; j < k; j++) ins[j] = rn(20) ? 'a' + rn(26) : '\n'; }
            else if (r < 82) { grp++; p = rn(len + 1); d = rn(len - p + 1) % 200; }
            else if (r < 88) { grp++; caret = rn(len + 1); continue; }
            else if (r < 92) { e_undo(); grp++; continue; }
            else if (r < 94) { e_redo(); grp++; continue; }
            else { if (r == 99) e_idle(); continue; }
            if (!d && !k) continue;
            e_edit(p, d, ins, k, grp); caret = p + k;
        }
        t1 = now();
        long q1 = rssKB();
        printf("200,000 mixed edits in a 2 MB document: %.0f ms (%.2f us/op), RSS +%ld KB, text store %zu KB, undo history %zu KB\n",
               (t1 - t0) * 1e3, (t1 - t0) * 1e6 / 200000, q1 - q0, e_textbytes() / 1024, e_undobytes() / 1024);
        for (int i = 0; i < 200; i++) e_idle();
        printf("  after idle compaction: RSS %+ld KB vs before the edits, text store %zu KB\n", rssKB() - q0, e_textbytes() / 1024);
    }
    printf("(checksum %llu)\n", (unsigned long long)(sum & 0xff));
    (void)r1;
    return 0;
}
