/* undo / redo                                                         */
/* ================================================================== */
typedef struct { BOOL ins; size_t pos; WCHAR *s; size_t n; int grp; size_t cb, ab, cap; } Op;
typedef struct { Op *v; size_t n, cap; } OpStack;
static OpStack g_undo, g_redo;
static int g_grp = 1;
enum { K_NONE, K_TYPE, K_IME, K_DEL, K_BS, K_OTHER };
static int g_lastKind = K_NONE; static size_t g_lastEnd;

static void OpPush(OpStack *st, Op o) {
    if (st->n == st->cap) { st->cap = st->cap ? st->cap * 2 : 64; st->v = xrealloc(st->v, st->cap * sizeof(Op)); }
    st->v[st->n++] = o;
}
static void OpClear(OpStack *st) { for (size_t i = 0; i < st->n; i++) free(st->v[i].s); st->n = 0; }
static void NewGroup(void) { g_grp++; }
static void BreakUndoMerge(void) { g_lastKind = K_NONE; }
/* the last undo record of the current group, if it can take n more units */
static Op *OpTail(BOOL ins, size_t n) {
    Op *t = g_undo.n ? &g_undo.v[g_undo.n - 1] : NULL;
    if (!t || t->ins != ins || t->grp != g_grp) return NULL;
    if (t->n + n > t->cap) { t->cap = (t->n + n) * 2; t->s = xrealloc(t->s, t->cap * sizeof(WCHAR)); }
    return t;
}
static void EditInsert(size_t p, const WCHAR *s, size_t n) {
    if (!n) return;
    Op *t = g_undo.n && g_undo.v[g_undo.n - 1].pos + g_undo.v[g_undo.n - 1].n == p ? OpTail(TRUE, n) : NULL;
    if (t) { memcpy(t->s + t->n, s, n * sizeof(WCHAR)); t->n += n; }      /* typing: "ab" at p == "a" at p, "b" at p+1 */
    else {
        Op o = { TRUE, p, xmalloc(n * sizeof(WCHAR)), n, g_grp, g_caret, g_anchor, n };
        memcpy(o.s, s, n * sizeof(WCHAR));
        OpPush(&g_undo, o);
    }
    OpClear(&g_redo);
    RawInsert(p, s, n);
    g_modified = TRUE;
}
static void EditDelete(size_t p, size_t n) {
    if (!n) return;
    Op *t = NULL;
    if (g_undo.n) { const Op *l = &g_undo.v[g_undo.n - 1]; if (l->pos == p || p + n == l->pos) t = OpTail(FALSE, n); }
    if (t && t->pos == p) { DocGet(p, n, t->s + t->n); t->n += n; }                   /* Delete key */
    else if (t) { memmove(t->s + n, t->s, t->n * sizeof(WCHAR)); DocGet(p, n, t->s); t->n += n; t->pos = p; }   /* Backspace */
    else {
        Op o = { FALSE, p, xmalloc(n * sizeof(WCHAR)), n, g_grp, g_caret, g_anchor, n };
        DocGet(p, n, o.s);
        OpPush(&g_undo, o);
    }
    OpClear(&g_redo);
    RawDelete(p, n);
    g_modified = TRUE;
}
