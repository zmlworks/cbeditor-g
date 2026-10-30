/* gbuf.c - see gbuf.h. Portable C11; the only OS dependency is the tiny VM shim below
   (VirtualAlloc on Windows, mmap on Linux for the unit tests). Included into one translation unit. */
#if !defined(_WIN32) && !defined(_DEFAULT_SOURCE)
#define _DEFAULT_SOURCE                     /* madvise / MAP_NORESERVE */
#endif
#include "gbuf.h"
#include <string.h>
#include <stdlib.h>
#include <stdio.h>

#ifndef GB_FN
#define GB_FN static __attribute__((unused))
#endif

/* ------------------------------------------------------------------ */
/* VM shim                                                             */
/* ------------------------------------------------------------------ */
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
static void *vm_reserve(size_t n) { return VirtualAlloc(NULL, n, MEM_RESERVE, PAGE_NOACCESS); }
static int vm_commit(void *p, size_t n) { return VirtualAlloc(p, n, MEM_COMMIT, PAGE_READWRITE) != NULL; }
static void vm_decommit(void *p, size_t n) { VirtualFree(p, n, MEM_DECOMMIT); }
static void vm_release(void *p, size_t n) { (void)n; VirtualFree(p, 0, MEM_RELEASE); }
#else
#include <sys/mman.h>
static void *vm_reserve(size_t n) {
    void *p = mmap(NULL, n, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    return p == MAP_FAILED ? NULL : p;
}
static int vm_commit(void *p, size_t n) { return mprotect(p, n, PROT_READ | PROT_WRITE) == 0; }
static void vm_decommit(void *p, size_t n) { madvise(p, n, MADV_DONTNEED); mprotect(p, n, PROT_NONE); }
static void vm_release(void *p, size_t n) { munmap(p, n); }
#endif

/* ------------------------------------------------------------------ */
/* debug checks                                                        */
/* ------------------------------------------------------------------ */
#ifdef GB_DEBUG
static void gb_fail(const char *what, const char *file, int line) {
    fprintf(stderr, "gbuf check failed: %s (%s:%d)\n", what, file, line);
    abort();
}
#define GB_ASSERT(c) do { if (!(c)) gb_fail(#c, __FILE__, __LINE__); } while (0)
#else
#define GB_ASSERT(c) ((void)0)
#endif

/* ------------------------------------------------------------------ */
/* regions                                                             */
/* ------------------------------------------------------------------ */
#define GB_COMMIT_STEP ((size_t)1 << 20)    /* commit granularity: 1 MB */
typedef struct { uint8_t *base; size_t res, com, used; } Region;

static void (*gb_nomem)(void);
static void NoMemory(void) { if (gb_nomem) gb_nomem(); fprintf(stderr, "gbuf: out of memory\n"); abort(); }

static int reg_init(Region *r, size_t want) {
    memset(r, 0, sizeof *r);
    for (size_t n = want; n >= ((size_t)64 << 20); n /= 2) {   /* fall back to smaller reservations */
        r->base = vm_reserve(n);
        if (r->base) { r->res = n; return 1; }
    }
    return 0;
}
static void reg_free(Region *r) { if (r->base) vm_release(r->base, r->res); memset(r, 0, sizeof *r); }
/* makes [0, need) committed */
static void reg_commit(Region *r, size_t need) {
    if (need <= r->com) return;
    size_t c = (need + GB_COMMIT_STEP - 1) & ~(GB_COMMIT_STEP - 1);
    if (c > r->res) c = r->res;
    if (need > c || !vm_commit(r->base + r->com, c - r->com)) NoMemory();
    r->com = c;
}
/* gives back committed memory above 'keep' (rounded up to the commit step) */
static void reg_trim(Region *r, size_t keep) {
    size_t c = (keep + GB_COMMIT_STEP - 1) & ~(GB_COMMIT_STEP - 1);
    if (c < GB_COMMIT_STEP) c = GB_COMMIT_STEP;
    if (c < r->com) { vm_decommit(r->base + c, r->com - c); r->com = c; }
}

/* ------------------------------------------------------------------ */
/* line records                                                        */
/* ------------------------------------------------------------------ */
typedef struct { uint32_t len, cap; } Rec;  /* followed by gb_char text[cap]; 8-byte aligned */
#define FWD 0xFFFFFFFFu                     /* len of a record moved by compaction; cap = its new ref */
#define SLOT(r) ((int)((r) >> 31))
#define OFFS(r) ((size_t)((r) & 0x7FFFFFFFu) << 3)
#define MKREF(slot, off) ((gb_ref)(((uint32_t)(slot) << 31) | (uint32_t)((off) >> 3)))
#define REC_BYTES(cap) ((sizeof(Rec) + (size_t)(cap) * sizeof(gb_char) + 7) & ~(size_t)7)
#define TXT(rp) ((gb_char *)((rp) + 1))

#if UINTPTR_MAX > 0xFFFFFFFFu
#define TEXT_RESERVE ((size_t)16 << 30)     /* 16 GB of address space per generation (31-bit offset * 8) */
#define ORD_RESERVE  ((size_t)4 << 30)      /* 1G lines */
#define LS_RESERVE   ((size_t)8 << 30)
#define LINK_RESERVE ((size_t)4 << 30)
#define OPS_RESERVE  ((size_t)256 << 20)
#else
#define TEXT_RESERVE ((size_t)1 << 30)
#define ORD_RESERVE  ((size_t)128 << 20)
#define LS_RESERVE   ((size_t)256 << 20)
#define LINK_RESERVE ((size_t)128 << 20)
#define OPS_RESERVE  ((size_t)64 << 20)
#endif

#define GB_LONG 4096                        /* lines longer than this use position/text undo records */
#define GB_UNDO_MAX_OPS 1000000             /* undo limit: records ... */
#define GB_HIST_MAX ((size_t)1 << 30)       /* ... and about 1 GB of old line versions kept for undo */

enum { OP_LINK = 1, OP_DELTA = 2 };
typedef struct {
    uint8_t kind; int grp;
    size_t at;                              /* LINK: first line; DELTA: document position */
    uint32_t nOld, nNew;                    /* LINK: line counts; DELTA: 1, 1 (deleted text, inserted text) */
    size_t lk;                              /* first entry in the link log: nOld old refs, then nNew new refs */
    size_t cb, ab, cp;                      /* caret / anchor before, caret after (for redo) */
    size_t hist;                            /* bytes of old text this record keeps alive (approx.) */
} GbOp;

struct GB {
    Region txt[2]; int cur;                 /* text generations; new records go to txt[cur] */
    Region ord, ls;                         /* document: refs of the current line versions, line starts */
    size_t nl, len;
    size_t dIdx; ptrdiff_t delta;           /* lazy shift: ls[j] for j >= dIdx must be adjusted by delta */
    Region links, undo, redo; size_t nu, nr;
    gb_ref hot; ptrdiff_t hotOwner;         /* the line version that may be edited in place (see Edit) */
    size_t hist;
    /* compaction */
    int gc, from, phase; size_t gi, gj; size_t gcAt; unsigned gcRuns; size_t gcLive, gcFreed;
    /* sequential-access hint */
    size_t hL, hs, he; const gb_char *hp; unsigned ver, hver;
    /* loading */
    size_t lrec; size_t lcount; int lcr;
    size_t *mk; size_t nmk, mkcap;          /* marks: document positions that follow edits */
    gb_splice_fn splice; void *ctx;
};

/* ---- accessors (all ref / index access goes through these) ---- */
static Rec *RecRaw(const GB *g, gb_ref r) {
    GB_ASSERT(r != 0);
    const Region *R = &g->txt[SLOT(r)];
    GB_ASSERT(R->base != NULL);
    GB_ASSERT(OFFS(r) >= 8 && OFFS(r) + sizeof(Rec) <= R->used);
    Rec *p = (Rec *)(R->base + OFFS(r));
    GB_ASSERT(p->len == FWD || (p->len <= p->cap && OFFS(r) + REC_BYTES(p->cap) <= R->used));
    return p;
}
static gb_ref Resolve(const GB *g, gb_ref r) {   /* follows compaction forwarding ("living refs") */
    if (g->gc && SLOT(r) == g->from) { Rec *p = RecRaw(g, r); if (p->len == FWD) r = p->cap; }
    return r;
}
static Rec *RecOf(const GB *g, gb_ref r) { Rec *p = RecRaw(g, Resolve(g, r)); GB_ASSERT(p->len != FWD); return p; }
static gb_ref *Ord(const GB *g) { return (gb_ref *)g->ord.base; }
static size_t *Ls(const GB *g) { return (size_t *)g->ls.base; }
static gb_ref *Links(const GB *g) { return (gb_ref *)g->links.base; }
static GbOp *UndoV(const GB *g) { return (GbOp *)g->undo.base; }
static GbOp *RedoV(const GB *g) { return (GbOp *)g->redo.base; }
static gb_ref LineRef(const GB *g, size_t L) { GB_ASSERT(L < g->nl); return Resolve(g, Ord(g)[L]); }
static Rec *LineRec(const GB *g, size_t L) { return RecOf(g, LineRef(g, L)); }
static gb_ref LinkAt(const GB *g, size_t i) { GB_ASSERT(i < g->links.used / sizeof(gb_ref)); return Links(g)[i]; }

static gb_ref Alloc(GB *g, size_t cap) {
    Region *R = &g->txt[g->cur];
    if (cap > 0xFFFFFFF0u) NoMemory();
    size_t b = REC_BYTES(cap), off = R->used;
    if (off + b > (size_t)0x7FFFFFFF << 3 || off + b > R->res) NoMemory();
    reg_commit(R, off + b);
    R->used = off + b;
    Rec *p = (Rec *)(R->base + off); p->len = 0; p->cap = (uint32_t)cap;
    return MKREF(g->cur, off);
}
static gb_ref NewRec(GB *g, const gb_char *s, size_t n, size_t cap) {
    if (cap < n) cap = n;
    gb_ref r = Alloc(g, cap); Rec *p = RecRaw(g, r);
    if (n) memcpy(TXT(p), s, n * sizeof(gb_char));
    p->len = (uint32_t)n;
    return r;
}
static int AtTail(const GB *g, gb_ref r) {
    const Rec *p = RecRaw(g, r);
    return SLOT(r) == g->cur && OFFS(r) + REC_BYTES(p->cap) == g->txt[g->cur].used;
}
/* a record at the end of the current region can grow in place */
static int GrowTail(GB *g, gb_ref r, size_t cap) {
    if (!AtTail(g, r) || cap > 0xFFFFFFF0u) return 0;
    Region *R = &g->txt[g->cur]; size_t end = OFFS(r) + REC_BYTES(cap);
    if (end > R->res || end > (size_t)0x7FFFFFFF << 3) return 0;
    reg_commit(R, end); R->used = end; RecRaw(g, r)->cap = (uint32_t)cap;
    return 1;
}
static size_t Slack(size_t n) { return n + n / 2 + 16; }

/* ------------------------------------------------------------------ */
/* line index (same lazy-shift scheme as CBEditor 1.3)                 */
/* ------------------------------------------------------------------ */
static size_t LS(const GB *g, size_t j) { GB_ASSERT(j < g->nl); return j >= g->dIdx ? (size_t)((ptrdiff_t)Ls(g)[j] + g->delta) : Ls(g)[j]; }
static void ShiftFrom(GB *g, size_t from, ptrdiff_t d) {
    size_t *ls = Ls(g);
    if (from >= g->nl || d == 0) return;
    if (g->dIdx == (size_t)-1) { g->dIdx = from; g->delta = d; return; }
    if (from < g->dIdx) for (size_t j = from; j < g->dIdx && j < g->nl; j++) ls[j] = (size_t)((ptrdiff_t)ls[j] - g->delta);
    else for (size_t j = g->dIdx; j < from; j++) ls[j] = (size_t)((ptrdiff_t)ls[j] + g->delta);
    g->dIdx = from; g->delta += d;
}
static void ExactBelow(GB *g, size_t j0) {
    size_t *ls = Ls(g);
    if (g->dIdx == (size_t)-1 || g->dIdx >= j0) return;
    for (size_t j = g->dIdx; j < j0 && j < g->nl; j++) ls[j] = (size_t)((ptrdiff_t)ls[j] + g->delta);
    g->dIdx = j0;
}
static size_t LineEndNl(const GB *g, size_t L) { return L + 1 < g->nl ? LS(g, L + 1) : g->len; }   /* after its '\n' */

GB_FN size_t gb_len(const GB *g) { return g->len; }
GB_FN size_t gb_lines(const GB *g) { return g->nl; }
GB_FN size_t gb_line_start(const GB *g, size_t L) { return LS(g, L); }
GB_FN size_t gb_line_end(const GB *g, size_t L) { return L + 1 < g->nl ? LS(g, L + 1) - 1 : g->len; }
GB_FN size_t gb_line_of(GB *g, size_t pos) {
    if (g->hver == g->ver && g->hL < g->nl && pos >= g->hs && (pos < g->he || (pos == g->len && g->hL == g->nl - 1))) return g->hL;
    size_t lo = 0, hi = g->nl - 1;
    while (lo < hi) { size_t m = (lo + hi + 1) / 2; if (LS(g, m) <= pos) lo = m; else hi = m - 1; }
    return lo;
}
/* points the hint at the line holding pos (pos < len) */
static void Hint(GB *g, size_t pos) {
    if (g->hver == g->ver && g->hL < g->nl) {
        if (pos >= g->hs && pos < g->he) return;
        if (pos >= g->he && g->hL + 1 < g->nl && pos < LineEndNl(g, g->hL + 1)) {   /* sequential */
            g->hL++; g->hs = g->he; g->he = LineEndNl(g, g->hL); g->hp = TXT(LineRec(g, g->hL)); return;
        }
    }
    size_t L = gb_line_of(g, pos);
    g->hL = L; g->hs = LS(g, L); g->he = LineEndNl(g, L); g->hp = TXT(LineRec(g, L)); g->hver = g->ver;
}
GB_FN gb_char gb_at(GB *g, size_t i) { if (i >= g->len) return 0; Hint(g, i); return g->hp[i - g->hs]; }
GB_FN void gb_get(GB *g, size_t p, size_t n, gb_char *d) {
    GB_ASSERT(p + n <= g->len);
    while (n) {
        Hint(g, p);
        size_t o = p - g->hs, a = g->he - p; if (a > n) a = n;
        memcpy(d, g->hp + o, a * sizeof(gb_char)); d += a; p += a; n -= a;
    }
}
/* [p, p + n) in place if it lies inside one line record (always true for a line's text), else NULL */
GB_FN const gb_char *gb_ptr(GB *g, size_t p, size_t n) {
    if (!n || p >= g->len) return NULL;
    Hint(g, p);
    return p + n <= g->he ? g->hp + (p - g->hs) : NULL;
}
GB_FN const gb_char *gb_line_text(const GB *g, size_t L, size_t *n) {
    Rec *r = LineRec(g, L); size_t k = r->len;
    if (k && TXT(r)[k - 1] == '\n') k--;
    *n = k; return TXT(r);
}

/* ------------------------------------------------------------------ */
/* splice: lines [L, L + nRem) become refs[0, nIns) (records already exist) */
/* ------------------------------------------------------------------ */
static void Splice(GB *g, size_t L, size_t nRem, const gb_ref *refs, size_t nIns, size_t off) {
    GB_ASSERT(L + nRem <= g->nl && (L < g->nl || g->nl == 0));
    size_t start = g->nl ? LS(g, L) : 0, endOld = L + nRem < g->nl ? LS(g, L + nRem) : g->len, I = 0;
    for (size_t i = 0; i < nIns; i++) I += RecOf(g, refs[i])->len;
    size_t R = endOld - start, onl = g->nl, nnl = onl - nRem + nIns;
    if (nRem == 1 && nIns == 1) {           /* the common case: one line changed */
        Ord(g)[L] = refs[0];
    } else {
        reg_commit(&g->ord, (nnl + 1) * sizeof(gb_ref)); g->ord.used = nnl * sizeof(gb_ref);
        reg_commit(&g->ls, (nnl + 1) * sizeof(size_t)); g->ls.used = nnl * sizeof(size_t);
        gb_ref *o = Ord(g); size_t *ls = Ls(g);
        memmove(o + L + nIns, o + L + nRem, (onl - L - nRem) * sizeof(gb_ref));
        memcpy(o + L, refs, nIns * sizeof(gb_ref));
        ExactBelow(g, L + nRem);
        memmove(ls + L + nIns, ls + L + nRem, (onl - L - nRem) * sizeof(size_t));
        if (g->dIdx != (size_t)-1) g->dIdx = g->dIdx + nIns - nRem;
        size_t pos = start;
        for (size_t i = 0; i < nIns; i++) { ls[L + i] = pos; pos += RecOf(g, refs[i])->len; }
        g->nl = nnl;
        if (g->dIdx != (size_t)-1 && g->dIdx >= g->nl) { g->dIdx = (size_t)-1; g->delta = 0; }
    }
    g->len = g->len - R + I;
    ShiftFrom(g, L + nIns, (ptrdiff_t)I - (ptrdiff_t)R);
    g->ver++;
    if (g->gc && g->phase == 0 && g->gi > L) g->gi = L;   /* compaction rescans the moved part */
    if (g->splice) g->splice(g->ctx, L, nRem, nIns, off);
}

/* ------------------------------------------------------------------ */
/* instances, loading                                                  */
/* ------------------------------------------------------------------ */
GB_FN void gb_free(GB *g) {
    if (!g) return;
    reg_free(&g->txt[0]); reg_free(&g->txt[1]); reg_free(&g->ord); reg_free(&g->ls);
    reg_free(&g->links); reg_free(&g->undo); reg_free(&g->redo);
    free(g->mk); free(g);
}
static void EmptyDoc(GB *g) {               /* one empty line */
    gb_ref r = Alloc(g, 0);
    reg_commit(&g->ord, sizeof(gb_ref)); reg_commit(&g->ls, sizeof(size_t));
    Ord(g)[0] = r; Ls(g)[0] = 0; g->ord.used = sizeof(gb_ref); g->ls.used = sizeof(size_t);
    g->nl = 1; g->len = 0;
}
GB_FN GB *gb_new(gb_splice_fn fn, void *ctx) {
    GB *g = calloc(1, sizeof *g);
    if (!g) NoMemory();
    if (!reg_init(&g->txt[0], TEXT_RESERVE) || !reg_init(&g->ord, ORD_RESERVE) || !reg_init(&g->ls, LS_RESERVE) ||
        !reg_init(&g->links, LINK_RESERVE) || !reg_init(&g->undo, OPS_RESERVE) || !reg_init(&g->redo, OPS_RESERVE)) { gb_free(g); NoMemory(); }
    g->txt[0].used = 8;                     /* offset 0 is never a record, so ref 0 means "none" */
    g->cur = 0; g->dIdx = (size_t)-1; g->hotOwner = -1; g->hL = (size_t)-1; g->ver = 1;
    g->splice = fn; g->ctx = ctx;
    EmptyDoc(g);
    g->gcAt = (size_t)16 << 20;
    return g;
}
/* loading: text is fed in pieces; CR LF / lone CR become LF, NUL is dropped (as CBEditor's NormalizeNewlines) */
GB_FN void gb_undo_clear(GB *g);
GB_FN void gb_load_begin(GB *g) {
    gb_undo_clear(g); g->nmk = 0;
    /* nothing refers to the old text any more: start the text region over and give the memory back */
    if (g->gc) { reg_free(&g->txt[g->from]); g->gc = 0; }
    g->txt[g->cur].used = 8; reg_trim(&g->txt[g->cur], 8);
    reg_trim(&g->ord, 0); reg_trim(&g->ls, 0); reg_trim(&g->links, 0); reg_trim(&g->undo, 0); reg_trim(&g->redo, 0);
    g->hL = (size_t)-1; g->ver++;
    g->nl = 0; g->len = 0; g->ord.used = g->ls.used = 0;
    g->lrec = 0; g->lcount = 0; g->lcr = 0;
}
static void LoadOpen(GB *g) {               /* a record whose text grows at the end of the region */
    Region *R = &g->txt[g->cur];
    reg_commit(R, R->used + sizeof(Rec) + 4096);
    g->lrec = R->used; g->lcount = 0;
}
static void LoadClose(GB *g) {
    Region *R = &g->txt[g->cur];
    Rec *p = (Rec *)(R->base + g->lrec); p->len = p->cap = (uint32_t)g->lcount;
    R->used = g->lrec + REC_BYTES(g->lcount);
    size_t n = g->nl + 1;
    if (n * sizeof(gb_ref) > g->ord.com) reg_commit(&g->ord, n * sizeof(gb_ref));
    if (n * sizeof(size_t) > g->ls.com) reg_commit(&g->ls, n * sizeof(size_t));
    Ord(g)[g->nl] = MKREF(g->cur, g->lrec); Ls(g)[g->nl] = g->len; g->nl = n;
    g->len += g->lcount; g->lrec = 0;
}
static void LoadPut(GB *g, const gb_char *s, size_t n) {   /* n units without CR / LF / NUL, or one LF */
    if (!g->lrec) LoadOpen(g);
    Region *R = &g->txt[g->cur];
    if (g->lcount + n > 0xFFFFFFF0u) NoMemory();
    size_t end = g->lrec + sizeof(Rec) + (g->lcount + n) * sizeof(gb_char) + 8;
    if (end > R->com) reg_commit(R, end + ((g->lcount + n) >> 2));
    memcpy((uint8_t *)(R->base + g->lrec + sizeof(Rec)) + g->lcount * sizeof(gb_char), s, n * sizeof(gb_char));
    g->lcount += n;
}
GB_FN void gb_load_feed(GB *g, const gb_char *s, size_t n) {
    static const gb_char lf = '\n';
    size_t i = 0;
    while (i < n) {
        size_t j = i;
        while (j < n && s[j] > '\r') j++;    /* fast run: nothing special below CR */
        while (j < n && s[j] != '\r' && s[j] != '\n' && s[j] != 0) j++;
        if (j > i) { LoadPut(g, s + i, j - i); g->lcr = 0; i = j; continue; }
        gb_char c = s[i++];
        if (c == 0) { g->lcr = 0; continue; }   /* NUL is dropped; like CBEditor, CR NUL LF is two line breaks */
        if (c == '\n' && g->lcr) { g->lcr = 0; continue; }
        g->lcr = c == '\r';
        LoadPut(g, &lf, 1); LoadClose(g);
    }
}
GB_FN void gb_load_end(GB *g) {
    if (!g->lrec) LoadOpen(g);
    LoadClose(g);                           /* the last line (without '\n'), possibly empty */
    g->ord.used = g->nl * sizeof(gb_ref); g->ls.used = g->nl * sizeof(size_t);
    reg_trim(&g->txt[g->cur], g->txt[g->cur].used);
    size_t used = g->txt[g->cur].used;
    g->gcAt = used + (used > ((size_t)16 << 20) ? used : ((size_t)16 << 20));
    g->dIdx = (size_t)-1; g->delta = 0; g->ver++;
}
GB_FN void gb_set_text(GB *g, const gb_char *s, size_t n) { gb_load_begin(g); gb_load_feed(g, s, n); gb_load_end(g); }


/* ------------------------------------------------------------------ */
/* marks: positions that follow edits (the editor keeps its own caret; marks serve bookmarks / tests) */
/* a mark at or before an edit stays; one after it shifts; one inside deleted text moves to the edit start */
/* ------------------------------------------------------------------ */
GB_FN size_t gb_mark_add(GB *g, size_t pos) {
    if (g->nmk == g->mkcap) {
        size_t c = g->mkcap ? g->mkcap * 2 : 8; size_t *m = realloc(g->mk, c * sizeof(size_t));
        if (!m) NoMemory();
        g->mk = m; g->mkcap = c;
    }
    g->mk[g->nmk] = pos > g->len ? g->len : pos;
    return g->nmk++;
}
GB_FN size_t gb_mark_get(const GB *g, size_t id) { GB_ASSERT(id < g->nmk); return g->mk[id]; }
GB_FN void gb_mark_set(GB *g, size_t id, size_t pos) { GB_ASSERT(id < g->nmk); g->mk[id] = pos > g->len ? g->len : pos; }
static void MarksChange(GB *g, size_t p, size_t R, size_t I) {
    for (size_t i = 0; i < g->nmk; i++) {
        size_t m = g->mk[i];
        if (m <= p) continue;
        g->mk[i] = m >= p + R ? m - R + I : p;
    }
}
/* lines [L, L + nFrom) (R units from p0) become refs to[0, nTo) (I units): the exact change is found by
   trimming the common prefix and suffix, so marks outside the really changed text stay put */
static void MarksRegion(GB *g, size_t L, size_t nFrom, const gb_ref *to, size_t nTo, size_t p0, size_t R, size_t I) {
    gb_char *a = malloc((R + 1) * sizeof(gb_char)), *b = malloc((I + 1) * sizeof(gb_char));
    if (!a || !b) NoMemory();
    size_t k = 0;
    for (size_t i = 0; i < nFrom; i++) { Rec *r = LineRec(g, L + i); memcpy(a + k, TXT(r), r->len * sizeof(gb_char)); k += r->len; }
    k = 0;
    for (size_t i = 0; i < nTo; i++) { Rec *r = RecOf(g, to[i]); memcpy(b + k, TXT(r), r->len * sizeof(gb_char)); k += r->len; }
    size_t pre = 0, suf = 0;
    while (pre < R && pre < I && a[pre] == b[pre]) pre++;
    while (suf < R - pre && suf < I - pre && a[R - 1 - suf] == b[I - 1 - suf]) suf++;
    MarksChange(g, p0 + pre, R - pre - suf, I - pre - suf);
    free(a); free(b);
}

/* ------------------------------------------------------------------ */
/* raw edits                                                           */
/* ------------------------------------------------------------------ */
typedef struct {
    size_t L0, L1, off0, off1, k;           /* first / last line touched, columns, newlines inserted */
    size_t L, nRem, nIns;                   /* the splice */
    int lines;                              /* whole lines only: existing records are kept */
    int single;                             /* one line stays one line */
} Plan;
static void MakePlan(GB *g, size_t p, size_t d, const gb_char *s, size_t n, Plan *pl) {
    GB_ASSERT(p + d <= g->len);
    memset(pl, 0, sizeof *pl);
    for (size_t i = 0; i < n; i++) if (s[i] == '\n') pl->k++;
    pl->L0 = gb_line_of(g, p); pl->off0 = p - LS(g, pl->L0);
    if (d) { pl->L1 = gb_line_of(g, p + d); pl->off1 = p + d - LS(g, pl->L1); }
    else { pl->L1 = pl->L0; pl->off1 = pl->off0; }
    if (pl->off0 == 0 && pl->off1 == 0 && (n == 0 || s[n - 1] == '\n') && (d || n)) {
        pl->lines = 1; pl->L = pl->L0; pl->nRem = pl->L1 - pl->L0; pl->nIns = pl->k;
    } else {
        pl->L = pl->L0; pl->nRem = pl->L1 - pl->L0 + 1; pl->nIns = pl->k + 1;
        pl->single = pl->L0 == pl->L1 && pl->k == 0;
    }
}
/* builds the new records of a plan and splices them in */
static void Execute(GB *g, const Plan *pl, const gb_char *s, size_t n) {
    gb_ref one, *refs = pl->nIns <= 1 ? &one : malloc(pl->nIns * sizeof(gb_ref));
    if (!refs) NoMemory();
    if (pl->lines) {
        size_t a = 0;
        for (size_t i = 0; i < pl->nIns; i++) {
            size_t b = a; while (s[b] != '\n') b++;
            refs[i] = NewRec(g, s + a, b + 1 - a, 0); a = b + 1;
        }
        Splice(g, pl->L, pl->nRem, refs, pl->nIns, GB_NOOFF);
    } else {
        Rec *r0 = LineRec(g, pl->L0), *r1 = LineRec(g, pl->L1);
        const gb_char *t0 = TXT(r0), *t1 = TXT(r1) + pl->off1;
        size_t sufN = r1->len - pl->off1, a = 0;
        int slack = pl->nIns <= 4;          /* lines that are likely typed into next get spare room */
        for (size_t i = 0; i < pl->nIns; i++) {
            size_t b = a; while (b < n && s[b] != '\n') b++;
            size_t segN = b < n ? b + 1 - a : b - a;
            size_t pre = i == 0 ? pl->off0 : 0, suf = i + 1 == pl->nIns ? sufN : 0, tot = pre + segN + suf;
            gb_ref r = Alloc(g, slack ? Slack(tot) : tot); Rec *rp = RecRaw(g, r); gb_char *t = TXT(rp);
            if (pre) memcpy(t, t0, pre * sizeof(gb_char));
            if (segN) memcpy(t + pre, s + a, segN * sizeof(gb_char));
            if (suf) memcpy(t + pre + segN, t1, suf * sizeof(gb_char));
            rp->len = (uint32_t)tot; refs[i] = r; a = b + 1;
        }
        Splice(g, pl->L, pl->nRem, refs, pl->nIns, pl->off0);
    }
    if (refs != &one) free(refs);
}
/* single-line edit of line L's current record in place (it must not be referenced by history);
   returns the record's ref (a new one if it had to move to grow) */
static gb_ref InPlace(GB *g, size_t L, size_t off, size_t d, const gb_char *s, size_t n) {
    gb_ref r = LineRef(g, L); Rec *p = RecOf(g, r);
    size_t len = p->len, nl = len - d + n;
    gb_char *tmp = NULL;
    if (n && s >= TXT(p) && s < TXT(p) + p->cap) { tmp = malloc(n * sizeof(gb_char)); if (!tmp) NoMemory(); memcpy(tmp, s, n * sizeof(gb_char)); s = tmp; }
    if (nl > p->cap && !GrowTail(g, r, Slack(nl))) {
        gb_ref q = Alloc(g, Slack(nl)); Rec *qp = RecRaw(g, q); p = RecOf(g, r);
        memcpy(TXT(qp), TXT(p), off * sizeof(gb_char));
        if (n) memcpy(TXT(qp) + off, s, n * sizeof(gb_char));
        memcpy(TXT(qp) + off + n, TXT(p) + off + d, (len - off - d) * sizeof(gb_char));
        qp->len = (uint32_t)nl; r = q; Ord(g)[L] = q;
    } else {
        p = RecOf(g, r);
        memmove(TXT(p) + off + n, TXT(p) + off + d, (len - off - d) * sizeof(gb_char));
        if (n) memcpy(TXT(p) + off, s, n * sizeof(gb_char));
        p->len = (uint32_t)nl;
    }
    free(tmp);
    g->len = g->len - d + n;
    ShiftFrom(g, L + 1, (ptrdiff_t)n - (ptrdiff_t)d);
    g->ver++;
    if (g->splice) g->splice(g->ctx, L, 1, 1, off);
    return r;
}
/* replace [p, p + d) by s[0, n) without undo */
GB_FN void gb_raw_replace(GB *g, size_t p, size_t d, const gb_char *s, size_t n) {
    if (!d && !n) return;
    Plan pl; MakePlan(g, p, d, s, n, &pl);
    Execute(g, &pl, s, n);
    MarksChange(g, p, d, n);
}

/* ------------------------------------------------------------------ */
/* undo history                                                        */
/* ------------------------------------------------------------------ */
static size_t LinkPush(GB *g, const gb_ref *v, size_t n) {
    size_t at = g->links.used / sizeof(gb_ref);
    reg_commit(&g->links, (at + n) * sizeof(gb_ref));
    if (n) memcpy(Links(g) + at, v, n * sizeof(gb_ref));
    g->links.used = (at + n) * sizeof(gb_ref);
    return at;
}
static GbOp *GbOpPush(GB *g, Region *R, size_t *cnt) {
    reg_commit(R, (*cnt + 1) * sizeof(GbOp)); R->used = (*cnt + 1) * sizeof(GbOp);
    GbOp *o = (GbOp *)R->base + (*cnt)++; memset(o, 0, sizeof *o);
    (void)g; return o;
}
static size_t RefBytes(const GB *g, gb_ref r) { return REC_BYTES(RecOf(g, r)->len); }
static void DropOldest(GB *g) {             /* undo limit: forget the oldest groups (in batches) */
    size_t drop = 0;
    GbOp *u = UndoV(g);
    if (g->nu <= GB_UNDO_MAX_OPS && g->hist <= GB_HIST_MAX) return;
    while (g->nu > 1 && (g->nu > GB_UNDO_MAX_OPS / 10 * 9 || g->hist > GB_HIST_MAX / 10 * 9)) {
        size_t k = 0; int grp = u[0].grp;
        while (k < g->nu && u[k].grp == grp) { g->hist -= u[k].hist; k++; }
        if (k >= g->nu) break;              /* never drop the newest group */
        u += k; g->nu -= k; drop += k;
        if (g->hotOwner >= 0) { g->hotOwner -= (ptrdiff_t)k; if (g->hotOwner < 0) { g->hot = 0; g->hotOwner = -1; } }
    }
    if (drop) { memmove(UndoV(g), u, g->nu * sizeof(GbOp)); g->undo.used = g->nu * sizeof(GbOp); }
}
static void ClearRedo(GB *g) { g->nr = 0; g->redo.used = 0; }
GB_FN void gb_undo_clear(GB *g) {
    g->nu = g->nr = 0; g->undo.used = g->redo.used = 0; g->links.used = 0;
    g->hot = 0; g->hotOwner = -1; g->hist = 0;
}
GB_FN size_t gb_undo_count(const GB *g) { return g->nu; }
GB_FN size_t gb_redo_count(const GB *g) { return g->nr; }
static int HotOk(const GB *g, size_t L, ptrdiff_t owner) {
    return g->hot && LineRef(g, L) == Resolve(g, g->hot) && g->hotOwner == owner;
}
static void UnHot(GB *g, gb_ref r) { if (g->hot && Resolve(g, g->hot) == Resolve(g, r)) { g->hot = 0; g->hotOwner = -1; } }

/* replace [p, p + d) by s[0, n) and record it for undo.
   grp: edits with the same group are undone together (and may share one record);
   cb / ab: caret and anchor before the edit (restored by undo). */
GB_FN void gb_edit(GB *g, size_t p, size_t d, const gb_char *s, size_t n, int grp, size_t cb, size_t ab) {
    if (!d && !n) return;
    ClearRedo(g);
    MarksChange(g, p, d, n);                /* positions only: safe before the text changes */
    size_t cp = n ? p + n : p;
    Plan pl; MakePlan(g, p, d, s, n, &pl);
    GbOp *top = g->nu ? &UndoV(g)[g->nu - 1] : NULL;
    ptrdiff_t topIdx = (ptrdiff_t)g->nu - 1;
    if (pl.single && (LineRec(g, pl.L0)->len > GB_LONG || LineRec(g, pl.L0)->len - d + n > GB_LONG)) {
        /* long line: a position + text record (the line itself is not versioned) */
        GbOp *o = NULL;
        if (top && top->kind == OP_DELTA && top->grp == grp) {
            Rec *D = RecOf(g, LinkAt(g, top->lk)), *I = RecOf(g, LinkAt(g, top->lk + 1));
            if (!d && !D->len && p == top->at + I->len) o = top;                       /* typing */
            else if (!n && !I->len && (p == top->at || p + d == top->at)) o = top;     /* Delete / Backspace */
        }
        if (o) {
            gb_ref *lk = &Links(g)[o->lk];
            if (n) {                        /* append to the inserted text */
                gb_ref ir = Resolve(g, lk[1]); Rec *I = RecOf(g, ir); size_t m = I->len + n;
                if (m > I->cap && !GrowTail(g, ir, Slack(m))) { gb_ref q = NewRec(g, TXT(RecOf(g, ir)), I->len, Slack(m)); lk[1] = ir = q; }
                I = RecOf(g, ir); memcpy(TXT(I) + I->len, s, n * sizeof(gb_char)); I->len = (uint32_t)m;
                g->hist += n * sizeof(gb_char); o->hist += n * sizeof(gb_char);
            } else {                        /* add to the deleted text (in front for Backspace) */
                gb_ref dr = Resolve(g, lk[0]); Rec *D = RecOf(g, dr); size_t m = D->len + d;
                if (m > D->cap && !GrowTail(g, dr, Slack(m))) { gb_ref q = NewRec(g, TXT(RecOf(g, dr)), D->len, Slack(m)); lk[0] = dr = q; }
                D = RecOf(g, dr);
                if (p + d == o->at) { memmove(TXT(D) + d, TXT(D), D->len * sizeof(gb_char)); gb_get(g, p, d, TXT(D)); o->at = p; }
                else gb_get(g, p, d, TXT(D) + D->len);
                D->len = (uint32_t)m;
                g->hist += d * sizeof(gb_char); o->hist += d * sizeof(gb_char);
            }
        } else {
            gb_ref v[2];
            v[0] = Alloc(g, d); { Rec *D = RecRaw(g, v[0]); gb_get(g, p, d, TXT(D)); D->len = (uint32_t)d; }
            v[1] = NewRec(g, s, n, n);
            o = GbOpPush(g, &g->undo, &g->nu);
            o->kind = OP_DELTA; o->grp = grp; o->at = p; o->nOld = o->nNew = 1; o->lk = LinkPush(g, v, 2);
            o->cb = cb; o->ab = ab; o->hist = REC_BYTES(d) + REC_BYTES(n);
            g->hist += o->hist;
            if (g->hotOwner >= 0) { g->hot = 0; g->hotOwner = -1; }   /* the hot line belonged to an older record */
        }
        o->cp = cp;
        if (HotOk(g, pl.L0, -1)) InPlace(g, pl.L0, pl.off0, d, s, n);
        else {                              /* first edit since the line was shared: one private copy */
            Rec *r = LineRec(g, pl.L0); size_t len = r->len;
            gb_ref q = NewRec(g, TXT(r), len, Slack(len - d + n));
            Splice(g, pl.L0, 1, &q, 1, GB_NOOFF);   /* same text: only the ref changes */
            g->ver++;
            g->hot = q; g->hotOwner = -1;
            InPlace(g, pl.L0, pl.off0, d, s, n);
            g->hot = LineRef(g, pl.L0);
        }
        g->hot = LineRef(g, pl.L0);
        DropOldest(g);
        return;
    }
    /* line versions: the record keeps the refs of the replaced lines and of their replacements */
    if (top && top->kind == OP_LINK && top->grp == grp && pl.L >= top->at && pl.L + pl.nRem <= top->at + top->nNew) {
        /* the edit falls inside the lines this record already replaced: merge */
        if (pl.single && HotOk(g, pl.L0, topIdx)) {
            gb_ref r = InPlace(g, pl.L0, pl.off0, d, s, n);
            Links(g)[top->lk + top->nOld + (pl.L0 - top->at)] = r; g->hot = r;
        } else {
            Execute(g, &pl, s, n);
            size_t nNew = top->nNew - pl.nRem + pl.nIns, rel = pl.L - top->at;
            size_t tail = top->lk + top->nOld + top->nNew == g->links.used / sizeof(gb_ref);
            if (tail) {                     /* the newest record's refs end the log: edit them in place */
                reg_commit(&g->links, (top->lk + top->nOld + nNew + top->nNew) * sizeof(gb_ref));
                gb_ref *v = Links(g) + top->lk + top->nOld;
                memmove(v + rel + pl.nIns, v + rel + pl.nRem, (top->nNew - rel - pl.nRem) * sizeof(gb_ref));
                for (size_t i = 0; i < pl.nIns; i++) v[rel + i] = Ord(g)[pl.L + i];
                g->links.used = (top->lk + top->nOld + nNew) * sizeof(gb_ref);
            } else {
                gb_ref *v = malloc((top->nOld + nNew) * sizeof(gb_ref)); if (!v) NoMemory();
                memcpy(v, Links(g) + top->lk, top->nOld * sizeof(gb_ref));
                for (size_t i = 0; i < nNew; i++) v[top->nOld + i] = Ord(g)[top->at + i];
                top->lk = LinkPush(g, v, top->nOld + nNew); free(v);
            }
            top->nNew = (uint32_t)nNew;
            if (pl.nIns == 1) { g->hot = Ord(g)[pl.L]; g->hotOwner = topIdx; } else { g->hot = 0; g->hotOwner = -1; }
        }
        top->cp = cp;
        return;
    }
    /* a new record */
    size_t nOld = pl.nRem, at = pl.L;
    gb_ref *v = malloc((nOld + pl.nIns + 1) * sizeof(gb_ref)); if (!v) NoMemory();
    size_t hist = 0;
    for (size_t i = 0; i < nOld; i++) { v[i] = LineRef(g, at + i); hist += RefBytes(g, v[i]); UnHot(g, v[i]); }
    if (g->hotOwner >= 0) { g->hot = 0; g->hotOwner = -1; }
    Execute(g, &pl, s, n);
    for (size_t i = 0; i < pl.nIns; i++) v[nOld + i] = Ord(g)[at + i];
    GbOp *o = GbOpPush(g, &g->undo, &g->nu);
    o->kind = OP_LINK; o->grp = grp; o->at = at; o->nOld = (uint32_t)nOld; o->nNew = (uint32_t)pl.nIns;
    o->lk = LinkPush(g, v, nOld + pl.nIns); o->cb = cb; o->ab = ab; o->cp = cp; o->hist = hist;
    g->hist += hist;
    if (pl.nIns == 1) { g->hot = v[nOld]; g->hotOwner = (ptrdiff_t)g->nu - 1; }
    free(v);
    DropOldest(g);
}
/* applies a record backwards (undo) or forwards (redo) */
static void Apply(GB *g, const GbOp *o, int forward) {
    if (o->kind == OP_LINK) {
        const gb_ref *lk = Links(g) + o->lk;
        size_t nFrom = forward ? o->nOld : o->nNew, nTo = forward ? o->nNew : o->nOld;
        const gb_ref *to = forward ? lk + o->nOld : lk;
        gb_ref *tmp = malloc((nTo + 1) * sizeof(gb_ref)); if (!tmp) NoMemory();
        for (size_t i = 0; i < nTo; i++) tmp[i] = Resolve(g, to[i]);
        size_t p0 = LS(g, o->at), R = 0, I = 0;
        for (size_t i = 0; i < nFrom; i++) R += LineRec(g, o->at + i)->len;
        for (size_t i = 0; i < nTo; i++) I += RecOf(g, tmp[i])->len;
        if (g->nmk) MarksRegion(g, o->at, nFrom, tmp, nTo, p0, R, I);
        Splice(g, o->at, nFrom, tmp, nTo, GB_NOOFF);
        free(tmp);
        g->hot = 0; g->hotOwner = -1;
    } else {
        gb_ref D = Resolve(g, Links(g)[o->lk]), I = Resolve(g, Links(g)[o->lk + 1]);
        gb_ref del = forward ? D : I, ins = forward ? I : D;
        size_t dn = RecOf(g, del)->len, in = RecOf(g, ins)->len;
        size_t L = gb_line_of(g, o->at), off = o->at - LS(g, L);
        MarksChange(g, o->at, dn, in);
        if (!HotOk(g, L, -1)) {
            Rec *r = LineRec(g, L); size_t len = r->len;
            gb_ref q = NewRec(g, TXT(r), len, Slack(len - dn + in));
            Splice(g, L, 1, &q, 1, GB_NOOFF);
            g->hot = q; g->hotOwner = -1;
        }
        InPlace(g, L, off, dn, TXT(RecOf(g, ins)), in);
        g->hot = LineRef(g, L); g->hotOwner = -1;
    }
}
/* undoes the newest group; returns 0 if there is nothing to undo */
GB_FN int gb_undo(GB *g, size_t *cb, size_t *ab) {
    if (!g->nu) return 0;
    int grp = UndoV(g)[g->nu - 1].grp;
    while (g->nu && UndoV(g)[g->nu - 1].grp == grp) {
        GbOp o = UndoV(g)[--g->nu]; g->undo.used = g->nu * sizeof(GbOp);
        if (g->hotOwner >= (ptrdiff_t)g->nu) { g->hot = 0; g->hotOwner = -1; }
        Apply(g, &o, 0);
        g->hist -= o.hist;
        *cb = o.cb; *ab = o.ab;
        *GbOpPush(g, &g->redo, &g->nr) = o;
    }
    return 1;
}
GB_FN int gb_redo(GB *g, size_t *cp) {
    if (!g->nr) return 0;
    int grp = RedoV(g)[g->nr - 1].grp;
    while (g->nr && RedoV(g)[g->nr - 1].grp == grp) {
        GbOp o = RedoV(g)[--g->nr]; g->redo.used = g->nr * sizeof(GbOp);
        Apply(g, &o, 1);
        g->hist += o.hist;
        *cp = o.cp;
        *GbOpPush(g, &g->undo, &g->nu) = o;
    }
    return 1;
}
GB_FN int gb_top_group(const GB *g) { return g->nu ? UndoV(g)[g->nu - 1].grp : 0; }

/* ------------------------------------------------------------------ */
/* compaction (copying, incremental)                                   */
/* ------------------------------------------------------------------ */
static gb_ref GcCopy(GB *g, gb_ref r, size_t *work) {
    if (!r || SLOT(r) != g->from) return r;
    Rec *p = RecRaw(g, r);
    if (p->len == FWD) return p->cap;
    size_t cap = p->len;
    if (r == g->hot) cap = p->cap;          /* the line being typed into keeps its spare room */
    gb_ref q = NewRec(g, TXT(p), p->len, cap);
    p = RecRaw(g, r); p->len = FWD; p->cap = q;
    *work += REC_BYTES(cap);
    return q;
}
static void GcLinks(GB *g, GbOp *ops, size_t n, size_t *i, size_t *j, size_t *work, size_t budget) {
    gb_ref *lk = Links(g);
    for (; *i < n && *work < budget; (*i)++, *j = 0) {
        size_t m = (size_t)ops[*i].nOld + ops[*i].nNew;
        for (; *j < m && *work < budget; (*j)++) { size_t k = ops[*i].lk + *j; lk[k] = GcCopy(g, lk[k], work); }
        if (*j < m) return;
    }
}
static void GcFinish(GB *g) {
    size_t w = 0;
    for (size_t L = 0; L < g->nl; L++) Ord(g)[L] = GcCopy(g, Ord(g)[L], &w);
    size_t i = 0, j = 0; GcLinks(g, UndoV(g), g->nu, &i, &j, &w, (size_t)-1);
    i = j = 0; GcLinks(g, RedoV(g), g->nr, &i, &j, &w, (size_t)-1);
    if (g->hot) {
        gb_ref h = g->hot;
        if (SLOT(h) == g->from) { Rec *p = RecRaw(g, h); h = p->len == FWD ? p->cap : 0; }
        g->hot = h; if (!h) g->hotOwner = -1;
    }
    /* the link log is compacted too: only the refs of live records are kept */
    Region nl; if (!reg_init(&nl, LINK_RESERVE)) NoMemory();
    size_t at = 0;
    for (int s = 0; s < 2; s++) {
        GbOp *ops = s ? RedoV(g) : UndoV(g); size_t n = s ? g->nr : g->nu;
        for (size_t k = 0; k < n; k++) {
            size_t m = (size_t)ops[k].nOld + ops[k].nNew;
            reg_commit(&nl, (at + m) * sizeof(gb_ref));
            memcpy((gb_ref *)nl.base + at, Links(g) + ops[k].lk, m * sizeof(gb_ref));
            ops[k].lk = at; at += m;
        }
    }
    nl.used = at * sizeof(gb_ref);
    reg_free(&g->links); g->links = nl;
    g->gcFreed = g->txt[g->from].com;
    reg_free(&g->txt[g->from]);
    g->gc = 0; g->gcRuns++;
    size_t used = g->txt[g->cur].used;
    g->gcLive = used;
    g->gcAt = used + (used > ((size_t)16 << 20) ? used : ((size_t)16 << 20));
    g->ver++;
}
/* about 'budget' bytes of compaction work; returns 1 when there is nothing (more) to do */
GB_FN int gb_gc_step(GB *g, size_t budget) {
    if (!g->gc) {
        if (g->txt[g->cur].used < g->gcAt) return 1;
        int to = 1 - g->cur;
        if (!reg_init(&g->txt[to], TEXT_RESERVE)) return 1;
        g->txt[to].used = 8;
        g->from = g->cur; g->cur = to; g->gc = 1; g->phase = 0; g->gi = g->gj = 0;
    }
    size_t work = 0;
    g->ver++;                               /* records may move: drop the access hint */
    while (work < budget) {
        if (g->phase == 0) {
            gb_ref *o = Ord(g);
            while (g->gi < g->nl && work < budget) { o[g->gi] = GcCopy(g, o[g->gi], &work); g->gi++; work += 4; }
            if (g->gi >= g->nl) { g->phase = 1; g->gi = g->gj = 0; }
        } else if (g->phase == 1) {
            if (g->gi > g->nu) g->gi = g->nu, g->gj = 0;
            GcLinks(g, UndoV(g), g->nu, &g->gi, &g->gj, &work, budget);
            if (g->gi >= g->nu) { g->phase = 2; g->gi = g->gj = 0; }
        } else if (g->phase == 2) {
            if (g->gi > g->nr) g->gi = g->nr, g->gj = 0;
            GcLinks(g, RedoV(g), g->nr, &g->gi, &g->gj, &work, budget);
            if (g->gi >= g->nr) g->phase = 3;
        } else { GcFinish(g); return 1; }
    }
    return 0;
}
GB_FN int gb_gc_active(const GB *g) { return g->gc; }
GB_FN void gb_gc_begin(GB *g) { if (!g->gc) { size_t a = g->gcAt; g->gcAt = 0; gb_gc_step(g, 0); g->gcAt = a; } }
GB_FN void gb_set_callback(GB *g, gb_splice_fn fn, void *ctx) { g->splice = fn; g->ctx = ctx; }
GB_FN void gb_gc_full(GB *g) {              /* forces a complete compaction now */
    if (!g->gc) { size_t a = g->gcAt; g->gcAt = 0; gb_gc_step(g, 0); g->gcAt = a; }
    while (g->gc) gb_gc_step(g, (size_t)1 << 30);
}
GB_FN void gb_get_stats(const GB *g, gb_stats *st) {
    memset(st, 0, sizeof *st);
    for (int s = 0; s < 2; s++) { st->textUsed += g->txt[s].used; st->textCommitted += g->txt[s].com; }
    st->indexCommitted = g->ord.com + g->ls.com + g->links.com + g->undo.com + g->redo.com;
    st->undoOps = g->nu; st->redoOps = g->nr; st->linkRefs = g->links.used / sizeof(gb_ref);
    st->histBytes = g->hist; st->gcRuns = g->gcRuns; st->lastGcLive = g->gcLive; st->lastGcFreed = g->gcFreed;
    st->gcActive = g->gc;
}

/* ------------------------------------------------------------------ */
/* consistency check (tests / self-test)                               */
/* ------------------------------------------------------------------ */
GB_FN int gb_check(GB *g) {
    size_t pos = 0;
    if (!g->nl) return 0;
    for (size_t L = 0; L < g->nl; L++) {
        Rec *r = LineRec(g, L); const gb_char *t = TXT(r);
        if (LS(g, L) != pos) return 0;
        for (size_t i = 0; i + 1 < r->len; i++) if (t[i] == '\n') return 0;
        int nl = r->len && t[r->len - 1] == '\n';
        if (L + 1 < g->nl ? !nl : nl) return 0;
        pos += r->len;
    }
    return pos == g->len;
}
