/*
 * gbuf - the text engine of CBEditor-G ("Goose-style" line store).
 *
 * Ideas taken from the Goose-language prototype (goose-lang/editor/gbuf.goose), rebuilt in plain C:
 *  1. Text lives in ONE big region per generation: VirtualAlloc(MEM_RESERVE) of a large address range,
 *     committed in 1 MB steps as it grows. It never moves and is never realloc-copied.
 *  2. Every line version is a packed inline record { u32 len, u32 cap, UTF-16 units[cap] } (the line's
 *     own '\n' included) in that region. References are 32-bit refs (slot bit + offset / 8), not pointers.
 *  3. The document is an array of refs to the current version of each line (in its own reserved region).
 *     An edit appends new versions and swaps the links; the old versions ARE the undo history: an undo
 *     record only stores the old and new refs of the lines it touched (no text copy).
 *  4. Positions (caret, selection) are document offsets that the editor keeps; the line index
 *     (lazy-shift line starts) follows every edit. Marks (line link + column) are available for tests.
 *  5. Copying compaction (generational): when the region has grown well past the live data, the live
 *     records are copied in document order into a fresh region in small idle steps; the old region is
 *     then released as a whole. Records are leaves (they never point to other records), so the only
 *     roots are the document array, the undo/redo link log and the "hot" line.
 *  6. All access goes through small accessor functions; with -DGB_DEBUG they check every ref, index and
 *     length (abort with a message), compensating for C's lack of bounds checking.
 *
 * The header is included once by editor.c (single translation unit) and by the Linux unit tests.
 */
#ifndef GBUF_H
#define GBUF_H
#include <stddef.h>
#include <stdint.h>

typedef uint16_t gb_char;                   /* UTF-16 code unit (WCHAR on Windows) */
typedef uint32_t gb_ref;                    /* 0 = none; bit 31 = generation slot; low 31 bits = offset / 8 */
typedef struct GB GB;

/* called after the line array changed: lines [L, L + nRem) were replaced by [L, L + nIns).
   off != GB_NOOFF: line L kept its identity and its text changed from column off on
   (then nRem >= 1 and nIns >= 1). off == GB_NOOFF: whole lines were removed / inserted at L. */
#define GB_NOOFF ((size_t)-1)
typedef void (*gb_splice_fn)(void *ctx, size_t L, size_t nRem, size_t nIns, size_t off);

typedef struct {
    size_t textUsed, textCommitted;         /* line records: bytes allocated / committed (all generations) */
    size_t indexCommitted;                  /* line array + line starts + link log + undo records */
    size_t undoOps, redoOps, linkRefs;      /* undo history size */
    size_t histBytes;                       /* approximate bytes of old line versions kept for undo */
    unsigned gcRuns;                        /* completed compactions */
    size_t lastGcLive, lastGcFreed;         /* bytes copied / bytes given back by the last compaction */
    int gcActive;
} gb_stats;

#endif
