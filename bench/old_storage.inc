/* text storage: piece table (UTF-16) + incremental line index         */
/* ================================================================== */
/* The loaded text (g_org) is never modified. Inserted text is appended to add blocks (append-only,
   never moved), and the document is the concatenation of the pieces in g_pc. Deleting only edits the
   piece list. Typing extends the last piece in place, so it does not create new pieces.
   In idle time, runs of small pieces are copied into line-aligned contiguous chunks (a very long line
   is stored as several chunks), so that nearly every line is one contiguous range that search and save
   read in place. Afterwards memory that no piece refers to any more is given back (see Compaction). */
typedef struct { const WCHAR *p; size_t pos, len; } Piece;   /* pos = document offset of the piece */
static WCHAR *g_org; static size_t g_orgCap;   /* original text (immutable, VirtualAlloc'ed, g_orgCap + 1 units) */
typedef struct { WCHAR *p; size_t cap; } Block;
static Block *g_blk; static size_t g_nblk;  /* all add blocks */
static WCHAR *g_add; static size_t g_addN, g_addCap;   /* current add block */
static Piece *g_pc; static size_t g_npc, g_pccap, g_pcHint;
static size_t g_len;
#define PIECES_COMPACT 50000                /* piece count that makes an edit run compaction at once */
static size_t g_cpk, g_syncAt = PIECES_COMPACT; /* compaction cursor (piece index) */
static BOOL g_cdone = TRUE, g_cclean, g_gcDue;  /* compaction finished / no work in this pass / release due */
static size_t *g_ls; static size_t g_nl, g_lscap;
/* lazy shift: entries with index >= g_dIdx must be adjusted by g_delta (typing = O(1)) */
static size_t g_dIdx = (size_t)-1; static ptrdiff_t g_delta;
static unsigned g_docVer = 1;

/* original-text buffer: committed on demand, so untouched pages cost no RAM; parts can be released */
static WCHAR *OrgAlloc(size_t n) { return VirtualAlloc(NULL, (n + 1) * sizeof(WCHAR), MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE); }
static void OrgFree(WCHAR *p) { if (p) VirtualFree(p, 0, MEM_RELEASE); }
static void Decommit(const WCHAR *a, const WCHAR *b) {   /* gives the whole pages inside [a, b) back */
    uintptr_t s = ((uintptr_t)a + 4095) & ~(uintptr_t)4095, e = (uintptr_t)b & ~(uintptr_t)4095;
    if (e > s) VirtualFree((void *)s, e - s, MEM_DECOMMIT);
}
static size_t DocLen(void) { return g_len; }
static size_t PieceAt(size_t i) {           /* piece containing offset i (< g_len); sequential access is O(1) */
    size_t k = g_pcHint;
    if (k < g_npc && i - g_pc[k].pos < g_pc[k].len) return k;
    if (++k < g_npc && i - g_pc[k].pos < g_pc[k].len) return g_pcHint = k;
    size_t lo = 0, hi = g_npc - 1;
    while (lo < hi) { size_t m = (lo + hi + 1) / 2; if (g_pc[m].pos <= i) lo = m; else hi = m - 1; }
    return g_pcHint = lo;
}
static WCHAR DocAt(size_t i) { if (i >= g_len) return 0; const Piece *c = &g_pc[PieceAt(i)]; return c->p[i - c->pos]; }
static void DocGet(size_t p, size_t n, WCHAR *d) {
    for (size_t k = n ? PieceAt(p) : 0; n; k++) {
        size_t o = p - g_pc[k].pos, a = g_pc[k].len - o; if (a > n) a = n;
        memcpy(d, g_pc[k].p + o, a * sizeof(WCHAR)); d += a; p += a; n -= a;
    }
}
/* [p, p + n) in place if it lies inside one piece, else NULL */
static const WCHAR *DocPtr(size_t p, size_t n) {
    if (!n || p >= g_len) return NULL;
    const Piece *c = &g_pc[PieceAt(p)];
    return p + n <= c->pos + c->len ? c->p + (p - c->pos) : NULL;
}
static void PcInsert(size_t k, Piece pc) {
    if (g_npc == g_pccap) { g_pccap = g_pccap * 2 + 16; g_pc = xrealloc(g_pc, g_pccap * sizeof(Piece)); }
    memmove(g_pc + k + 1, g_pc + k, (g_npc - k) * sizeof(Piece));
    g_pc[k] = pc; g_npc++;
}
static void PcShift(size_t k, ptrdiff_t d) { for (; k < g_npc; k++) g_pc[k].pos += (size_t)d; }
static size_t SplitAt(size_t p) {           /* makes p a piece boundary; returns the index of the piece starting at p */
    if (p >= g_len) return g_npc;
    size_t k = PieceAt(p); Piece *c = &g_pc[k];
    if (c->pos == p) return k;
    Piece r = { c->p + (p - c->pos), p, c->len - (p - c->pos) };
    c->len = p - c->pos;
    PcInsert(k + 1, r);
    return k + 1;
}
static WCHAR *AddAlloc(size_t n) {
    if (g_addCap - g_addN < n) {
        g_addCap = n > (1u << 20) ? n : (1u << 20); g_addN = 0;
        g_add = xmalloc(g_addCap * sizeof(WCHAR));
        g_blk = xrealloc(g_blk, (g_nblk + 1) * sizeof *g_blk); g_blk[g_nblk].p = g_add; g_blk[g_nblk++].cap = g_addCap;
    }
    WCHAR *d = g_add + g_addN; g_addN += n;
    return d;
}
static void PtInsert(size_t p, const WCHAR *s, size_t n) {
    WCHAR *t = AddAlloc(n); memcpy(t, s, n * sizeof(WCHAR));
    size_t k = SplitAt(p);
    if (k > 0 && t > g_add && g_pc[k - 1].p + g_pc[k - 1].len == t) g_pc[k - 1].len += n;   /* typing */
    else { Piece pc = { t, p, n }; PcInsert(k++, pc); }
    PcShift(k, (ptrdiff_t)n); g_len += n;
    g_cdone = g_cclean = FALSE;
}
static void PtDelete(size_t p, size_t n) {
    size_t a = SplitAt(p), b = SplitAt(p + n);
    memmove(g_pc + a, g_pc + b, (g_npc - b) * sizeof(Piece)); g_npc -= b - a;
    PcShift(a, -(ptrdiff_t)n); g_len -= n;
    g_cdone = g_cclean = FALSE;
}
/* t (n units, from OrgAlloc(cap)) becomes the whole document as one piece; old buffers are freed */
static void PtAdopt(WCHAR *t, size_t n, size_t cap) {
    if (g_org != t) OrgFree(g_org);
    for (size_t i = 0; i < g_nblk; i++) free(g_blk[i].p);
    free(g_blk); g_blk = NULL; g_nblk = 0; g_add = NULL; g_addN = g_addCap = 0;
    g_org = t; g_orgCap = cap; g_len = n; g_npc = 0; g_pcHint = 0;
    g_cpk = 0; g_cdone = TRUE; g_gcDue = FALSE; g_syncAt = PIECES_COMPACT;
    if (n) { Piece pc = { t, 0, n }; PcInsert(0, pc); }
}

/* ---- per-line metadata (kept parallel to the line index) ---- */
#define CK 128                              /* checkpoint spacing (units) */
typedef struct { int i, x; } Mark;
typedef struct {                            /* measurement progress of one display line */
    unsigned id;                            /* changes whenever the content below is invalidated */
    int mi, mx;                             /* measured prefix [0, mi) (cluster boundary), x at mi */
    Mark *ck; int nck, cck;                 /* checkpoints (i, x): ck[0] = {0, 0}, then about every CK units */
    int *rows; int nr, cr, rw;              /* wrap row starts found so far (rows[0] = 0) for wrap width rw */
    BOOL rdone;                             /* all rows found */
} LineInfo;
typedef struct { unsigned li; int rows; } LineMeta;   /* li: index into g_info (0 = none); rows: wrapped rows, 0 = not known */
static LineMeta *g_lm;
static LineInfo **g_info; static unsigned *g_ifree; static size_t g_infoCap, g_infoTop, g_nifree;   /* pool */
#define LI(L) (g_lm[L].li ? g_info[g_lm[L].li] : NULL)
static unsigned g_infoSeq; static size_t g_ninfo;
static long long g_rowsSum;                 /* wrap: sum over lines of (rows known ? rows : 1) */
static int g_rowsW = -1;                    /* wrap width the known row counts belong to */
static size_t g_bgL;                        /* idle row counting: lines below this are known */
static size_t g_tcL; static long long g_tcS; /* cache: rows above line g_tcL */

static void InfoReset(LineInfo *li) {
    li->id = ++g_infoSeq; li->mi = li->mx = 0; li->nr = 0; li->rw = -1; li->rdone = FALSE;
    if (!li->cck) { li->cck = 16; li->ck = xmalloc(16 * sizeof(Mark)); }
    li->ck[0].i = li->ck[0].x = 0; li->nck = 1;
}
static unsigned InfoNew(void) {
    unsigned i;
    if (g_nifree) i = g_ifree[--g_nifree];
    else {
        if (g_infoTop + 1 >= g_infoCap) {
            g_infoCap = g_infoCap * 2 + 64;
            g_info = xrealloc(g_info, g_infoCap * sizeof *g_info); g_ifree = xrealloc(g_ifree, g_infoCap * sizeof *g_ifree);
        }
        i = (unsigned)++g_infoTop;
    }
    LineInfo *li = calloc(1, sizeof(LineInfo)); if (!li) NoMem();
    InfoReset(li); g_info[i] = li; g_ninfo++;
    return i;
}
static void InfoFree(size_t L) {
    LineInfo *li = LI(L);
    if (li) { free(li->ck); free(li->rows); free(li); g_ifree[g_nifree++] = g_lm[L].li; g_lm[L].li = 0; g_ninfo--; }
}
static int RowsK(size_t L) { return g_lm[L].rows ? g_lm[L].rows : 1; }
static void SetRowCount(size_t L, int n) {
    int d = (n ? n : 1) - RowsK(L);
    g_rowsSum += d; if (L < g_tcL) g_tcS += d;
    g_lm[L].rows = n;
    if (!n && g_bgL > L) g_bgL = L;
}
/* text of line L changed from offset off on: keep what was measured safely before it */
static void LineEdited(size_t L, size_t off) {
    SetRowCount(L, 0);
    LineInfo *li = LI(L);
    if (!li) return;
    int keep = off > 64 ? (int)off - 64 : 0;  /* clusters and break rules look a little around a position */
    li->id = ++g_infoSeq;
    while (li->nck > 1 && li->ck[li->nck - 1].i > keep) li->nck--;
    li->mi = li->ck[li->nck - 1].i; li->mx = li->ck[li->nck - 1].x;
    /* rows[m] is still valid if rows[m + 1] <= keep (the scan that found rows[m] ended before rows[m + 1]) */
    int j = 0; while (j + 1 < li->nr && li->rows[j + 1] <= keep) j++;
    if (li->nr) li->nr = j > 1 ? j : 1;
    li->rdone = FALSE;
}

static size_t LS(size_t j) { return j >= g_dIdx ? (size_t)((ptrdiff_t)g_ls[j] + g_delta) : g_ls[j]; }
/* entries from 'from' on move by d: only the entries between the old and the new lazy start are touched */
static void ShiftFrom(size_t from, ptrdiff_t d) {
    if (from >= g_nl || d == 0) return;
    if (g_dIdx == (size_t)-1) { g_dIdx = from; g_delta = d; return; }
    if (from < g_dIdx) for (size_t j = from; j < g_dIdx && j < g_nl; j++) g_ls[j] = (size_t)((ptrdiff_t)g_ls[j] - g_delta);
    else for (size_t j = g_dIdx; j < from; j++) g_ls[j] = (size_t)((ptrdiff_t)g_ls[j] + g_delta);
    g_dIdx = from; g_delta += d;
}
static void ExactBelow(size_t j0) {         /* entries below j0 hold exact values (lazy range starts at j0 or later) */
    if (g_dIdx == (size_t)-1 || g_dIdx >= j0) return;
    for (size_t j = g_dIdx; j < j0 && j < g_nl; j++) g_ls[j] = (size_t)((ptrdiff_t)g_ls[j] + g_delta);
    g_dIdx = j0;
}
static void LsReserve(size_t n) {
    if (n <= g_lscap) return;
    g_lscap = n + n / 2 + 64;
    g_ls = xrealloc(g_ls, g_lscap * sizeof(size_t));
    g_lm = xrealloc(g_lm, g_lscap * sizeof(LineMeta));
}
static void RebuildLines(void) {  /* full scan; used only on load */
    for (size_t L = 0; L < g_nl; L++) InfoFree(L);
    g_dIdx = (size_t)-1; g_delta = 0;
    g_nl = 0; LsReserve(64);
    g_ls[g_nl++] = 0;
    for (size_t k = 0; k < g_npc; k++) {
        const WCHAR *b = g_pc[k].p, *p = b, *e = b + g_pc[k].len;
        while (p < e) {
            const WCHAR *q = wmemchr(p, L'\n', (size_t)(e - p));
            if (!q) break;
            if (g_nl == g_lscap) LsReserve(g_lscap * 2);
            g_ls[g_nl++] = g_pc[k].pos + (size_t)(q - b) + 1;
            p = q + 1;
        }
    }
    memset(g_lm, 0, g_nl * sizeof(LineMeta));
    g_rowsSum = (long long)g_nl; g_bgL = 0; g_tcL = 0; g_tcS = 0;
}
static size_t LineOf(size_t pos) {
    size_t lo = 0, hi = g_nl - 1;
    while (lo < hi) { size_t m = (lo + hi + 1) / 2; if (LS(m) <= pos) lo = m; else hi = m - 1; }
    return lo;
}
static size_t LineStart(size_t L) { return LS(L); }
static size_t LineEnd(size_t L) { return L + 1 < g_nl ? LS(L + 1) - 1 : DocLen(); }

static void CompactNow(void);
static void RawInsert(size_t p, const WCHAR *s, size_t n) {
    if (!n) return;
    size_t L = LineOf(p), k = 0;
    for (size_t i = 0; i < n; i++) if (s[i] == L'\n') k++;
    LineEdited(L, p - LineStart(L));
    PtInsert(p, s, n);
    if (k == 0) ShiftFrom(L + 1, (ptrdiff_t)n);
    else {
        ExactBelow(L + 1);
        LsReserve(g_nl + k);
        memmove(g_ls + L + 1 + k, g_ls + L + 1, (g_nl - L - 1) * sizeof(size_t));
        if (g_dIdx != (size_t)-1) g_dIdx += k;
        memmove(g_lm + L + 1 + k, g_lm + L + 1, (g_nl - L - 1) * sizeof(LineMeta));
        memset(g_lm + L + 1, 0, k * sizeof(LineMeta));
        size_t w = L + 1;
        for (size_t i = 0; i < n; i++) if (s[i] == L'\n') g_ls[w++] = p + i + 1;
        g_nl += k; g_rowsSum += (long long)k; g_tcL = 0; g_tcS = 0;
        ShiftFrom(L + 1 + k, (ptrdiff_t)n);
    }
    if (g_npc > g_syncAt) CompactNow();
    g_docVer++;
}
static void RawDelete(size_t p, size_t n) {
    if (!n) return;
    size_t L = LineOf(p), Le = LineOf(p + n);
    LineEdited(L, p - LineStart(L));
    PtDelete(p, n);
    size_t k = Le - L;
    if (k == 0) ShiftFrom(L + 1, -(ptrdiff_t)n);
    else {
        ExactBelow(L + 1);
        for (size_t j = L + 1; j <= Le; j++) { g_rowsSum -= RowsK(j); InfoFree(j); }
        memmove(g_ls + L + 1, g_ls + Le + 1, (g_nl - Le - 1) * sizeof(size_t));
        if (g_dIdx != (size_t)-1) g_dIdx = g_dIdx > Le ? g_dIdx - k : L + 1;
        memmove(g_lm + L + 1, g_lm + Le + 1, (g_nl - Le - 1) * sizeof(LineMeta));
        g_nl -= k;
        ShiftFrom(L + 1, -(ptrdiff_t)n);
        g_tcL = 0; g_tcS = 0;
    }
    if (g_bgL > g_nl) g_bgL = g_nl;
    if (g_npc > g_syncAt) CompactNow();
    g_docVer++;
}
/* ---- compaction (idle time) ----
   Copies runs of small pieces into new contiguous pieces that start and end at line boundaries; inside
   a very long line the pieces are cut into chunks of a few thousand units instead. The text does not
   change, so undo records (positions + text), the line index and the layout caches stay valid. */
#define CHUNK 16384                         /* merged pieces grow up to about this size (units) */
#define SMALL 2048                          /* pieces shorter than this are merged */
static BOOL AtLineStart(size_t p) { return p == 0 || DocAt(p - 1) == L'\n'; }
static BOOL AtLineEnd(size_t e) { return e >= g_len || DocAt(e - 1) == L'\n'; }
static BOOL PieceGood(size_t k) {
    const Piece *c = &g_pc[k];
    if (c->len >= SMALL) return TRUE;
    if (!AtLineStart(c->pos) || !AtLineEnd(c->pos + c->len)) return FALSE;
    return !(k + 1 < g_npc && g_pc[k + 1].len < SMALL && c->len + g_pc[k + 1].len <= CHUNK);
}
static size_t Materialize(size_t a, size_t b) {   /* document [a, b) becomes one new piece; returns its index */
    WCHAR *t = AddAlloc(b - a); DocGet(a, b - a, t);
    size_t i = SplitAt(a), j = SplitAt(b);
    Piece pc = { t, a, b - a };
    memmove(g_pc + i + 1, g_pc + j, (g_npc - j) * sizeof(Piece)); g_npc -= j - i - 1;
    g_pc[i] = pc; g_pcHint = i;
    return i;
}
static size_t CompactAt(size_t k) {         /* piece k is not good: merge it with its surroundings */
    size_t p = g_pc[k].pos, e = p + g_pc[k].len, a = p, b = e;
    if (AtLineStart(p) && AtLineEnd(e)) b = e + g_pc[k + 1].len;          /* two small whole-line pieces */
    else {
        size_t ls = LineStart(LineOf(p)), L2 = LineOf(e - 1), le = L2 + 1 < g_nl ? LineStart(L2 + 1) : g_len;
        if (!AtLineStart(p)) a = p - ls <= CHUNK / 2 ? ls : p - (g_pc[k - 1].len <= 2 * SMALL ? g_pc[k - 1].len : SMALL);
        if (!AtLineEnd(e)) b = le - e <= CHUNK / 2 ? le : e + (g_pc[k + 1].len <= 2 * SMALL ? g_pc[k + 1].len : SMALL);
    }
    return Materialize(a, b);
}
/* gives back add blocks no piece points into, and the pages of the original text no piece uses */
static void ReleaseUnused(void) {
    g_gcDue = FALSE;
    BYTE *live = calloc(g_nblk + 1, 1); if (!live) return;
    uintptr_t o0 = (uintptr_t)g_org, o1 = o0 + (g_orgCap + 1) * sizeof(WCHAR), last = o0;
    BOOL mono = TRUE; size_t j = 0;
    for (size_t k = 0; k < g_npc; k++) {
        uintptr_t p = (uintptr_t)g_pc[k].p;
        if (g_org && p >= o0 && p < o1) { if (p < last) mono = FALSE; last = p + g_pc[k].len * sizeof(WCHAR); continue; }
        for (size_t n = 0; n < g_nblk; n++, j = (j + 1) % g_nblk)
            if (p >= (uintptr_t)g_blk[j].p && p < (uintptr_t)(g_blk[j].p + g_blk[j].cap)) { live[j] = 1; break; }
    }
    size_t w = 0;
    for (size_t i = 0; i < g_nblk; i++) {
        if (live[i] || g_blk[i].p == g_add) g_blk[w++] = g_blk[i]; else free(g_blk[i].p);
    }
    g_nblk = w; free(live);
    if (!g_org || !mono) return;            /* original pieces always stay in text order (they are never moved) */
    const WCHAR *gap = g_org;
    for (size_t k = 0; k < g_npc; k++) {
        const WCHAR *p = g_pc[k].p;
        if ((uintptr_t)p < o0 || (uintptr_t)p >= o1) continue;
        Decommit(gap, p); gap = p + g_pc[k].len;
    }
    Decommit(gap, g_org + g_orgCap + 1);
}
/* about budget units of compaction work; returns TRUE when everything is compact */
static BOOL CompactStep(int budget) {
    while (!g_cdone && budget-- > 0) {
        if (g_cpk >= g_npc) { g_cpk = 0; if (g_cclean) g_cdone = g_gcDue = TRUE; g_cclean = TRUE; continue; }
        if (PieceGood(g_cpk)) { g_cpk++; continue; }
        g_cpk = CompactAt(g_cpk); g_cclean = FALSE; budget -= 8;
    }
    return g_cdone;
}
static void CompactNow(void) {              /* too many pieces: compact everything (memory is released in idle) */
    for (int g = 0; g < 4096 && !CompactStep(1 << 16); g++) {}
    g_syncAt = g_npc * 2 > PIECES_COMPACT ? g_npc * 2 : PIECES_COMPACT;
}
static BOOL LineContiguous(size_t L) { size_t s = LineStart(L), e = LineEnd(L); return e == s || DocPtr(s, e - s) != NULL; }
