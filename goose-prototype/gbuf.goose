// gbuf: a heapless text-buffer engine for a C editor (CEditor-style).
//
// * `store` is ONE grow-only region holding every line version as an inline,
//   variable-length record (varint id + varint length + bytes). Nothing is
//   ever moved or freed while the buffer lives, so references into it stay
//   valid as it grows ("living refs").
// * `order` is the visible document: one 4-byte pool-relative link per line
//   (an offset from the base of `store`, i.e. position independent).
// * Editing a line appends a new version and relinks; the old version stays
//   valid, which gives undo for free.
// * Marks (cursors/bookmarks) are links + a column and follow edits.
// * C talks to it only through `export fn`s; all UI/OS stays in C.

import std;

struct Line { id: varint, text: u8[varint] }

var store: Line[>..] = [];
var order: (Line&<u32 in store>)[>..<] = [];

struct Mark { line: Line&<u32 in store>?, col: i64 }
var marks: Mark[>..] = [];

// undo log: kind 0 = text edit (restore `old` at `at`),
//           1 = line inserted at `at` (remove it), 2 = line deleted (reinsert `old`)
struct Undo { kind: i32, at: i64, old: Line&<u32 in store> }
var undo_log: Undo[>..<] = [];

var next_id: i64 = 1;

fn find_index(l: Line&) -> i64 {
    for i in order.len { if order[i] .== l { return i; } }
    return -1;
}

fn insert_link(at: i64, l: Line&) {
    order.push(l);
    var j = order.len - 1;
    while j > at { order[j] .= order[j - 1]; j -= 1; }
    order[at] .= l;
}

fn remove_link(at: i64) {
    for j in at..order.len - 1 { order[j] .= order[j + 1]; }
    order.pop();
}

// marks on `from` move to `to`; columns are shifted by `shift` past `col0`
fn retarget(from: Line&, to: Line&, col0: i64, shift: i64) {
    for &m in marks {
        let ml = m.line;
        if ml {
            if ml .== from {
                m.line .= to;
                if m.col >= col0 { m.col = max(col0, m.col + shift); }
                m.col = min(m.col, to.text.len);
            }
        }
    }
}

export fn ed_line_count() -> i64 { order.len }

export fn ed_line(at: i64) -> const u8[:] {
    guard at >= 0 && at < order.len else { return ""; }
    return order[at].text;
}

export fn ed_insert_line(at: i64, text: const u8[:]) -> bool {
    guard at >= 0 && at <= order.len else { return false; }
    let l .= store.push(Line { id: next_id, text: text });
    next_id += 1;
    insert_link(at, l);
    undo_log.push(Undo { kind: 1, at: at, old: l });
    return true;
}

export fn ed_delete_line(at: i64) -> bool {
    guard at >= 0 && at < order.len else { return false; }
    let gone .= order[at];
    remove_link(at);
    undo_log.push(Undo { kind: 2, at: at, old: gone });
    if order.len > 0 {
        let to .= order[min(at, order.len - 1)];
        retarget(gone, to, 0, -1000000000);   // marks fall to column 0 of the next line
    }
    return true;
}

fn replace_text(at: i64, col: i64, del: i64, ins: const u8[:]) -> bool {
    guard at >= 0 && at < order.len else { return false; }
    let old .= order[at];
    guard col >= 0 && del >= 0 && col + del <= old.text.len else { return false; }
    var tmp: u8[>..] = [];
    tmp.append(old.text[..col]);
    tmp.append(ins);
    tmp.append(old.text[col + del..]);
    let nl .= store.push(Line { id: old.id, text: tmp[..] });
    order[at] .= nl;
    undo_log.push(Undo { kind: 0, at: at, old: old });
    retarget(old, nl, col, ins.len - del);
    return true;
}

export fn ed_insert_text(at: i64, col: i64, text: const u8[:]) -> bool {
    replace_text(at, col, 0, text)
}

export fn ed_delete_text(at: i64, col: i64, n: i64) -> bool {
    replace_text(at, col, n, "")
}

export fn ed_undo() -> bool {
    guard undo_log.len > 0 else { return false; }
    let u = undo_log.pop();
    if u.kind == 0 {
        let cur .= order[u.at];
        order[u.at] .= u.old;
        retarget(cur, u.old, 0, 0);
    } else if u.kind == 1 {
        remove_link(u.at);
    } else {
        insert_link(u.at, u.old);
    }
    return true;
}

export fn ed_mark_new(at: i64, col: i64) -> i64 {
    guard at >= 0 && at < order.len else { return -1; }
    marks.push(Mark { line: order[at], col: col });
    return marks.len - 1;
}

export fn ed_mark_line(m: i64) -> i64 {
    guard m >= 0 && m < marks.len else { return -1; }
    let l = marks[m].line;
    guard l else { return -1; }
    return find_index(l);
}

export fn ed_mark_col(m: i64) -> i64 {
    guard m >= 0 && m < marks.len else { return -1; }
    return marks[m].col;
}

// bytes used by the whole line store (all versions, contiguous, no heap)
export fn ed_store_bytes() -> i64 { bytes_of(store).len }
export fn ed_store_records() -> i64 {
    var n = 0;
    for l in store { n += 1; }
    return n;
}
