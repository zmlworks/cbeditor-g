import std;
// Goose feature tour, written for the CEditor buffer idea.
// 1) inline variable-length records  2) living refs that survive growth
// 3) self-relative (position-independent) links + save/load as raw bytes
// 4) heapless: everything is on compiler-managed data stacks.

// A line record: a varint line number, the text inline, and a 1..N byte
// self-relative link back to the previous line. No pointers, no heap.
struct Line { no: varint, text: u8[varint], prev: Line&<varint>? }

// Fixed-size cursor record for the "living ref" demo.
struct Cursor { line: i32, col: i32 }

fn main() {
    // ---- 1. inline variable-length records -----------------------------
    var doc: Line[>..] = [];
    var last: Line? = null;
    var n = 0;
    each_split("#include <stdio.h>\nint main(void) {\n    puts(\"hi\");\n    return 0;\n}", '\n') {
        n += 1;
        if last { last .= doc.push(Line { no: n, text: it, prev: last }); }
        else    { last .= doc.push(Line { no: n, text: it }); }
    };
    var chars = 0;
    for l in doc { chars += l.text.len; }
    print("doc: ", doc.len, " lines, ", chars, " text bytes, stored in ",
          bytes_of(doc).len, " bytes total (one contiguous block)");

    // walk backwards through the self-relative links
    var back: u8[>..] = [];
    var cur .= last;
    while cur { format(back, cur.no, " "); cur .= cur.prev; }
    print("backward via prev links: ", back);

    // ---- 2. living refs survive growth ---------------------------------
    var cursors: Cursor[>..] = [];
    let mine .= cursors.push(Cursor { line: 1, col: 0 });
    for i in 1000000 { cursors.push(Cursor { line: i as i32, col: 7 }); }
    mine.col = 42;                          // still the same element
    print("after 1,000,000 pushes the first ref is still live: ", cursors[0],
          " (len ", cursors.len, ")");

    // ---- 3. position independent: save/load as plain bytes -------------
    var image: u8[>..] = doc.to_bytes();
    var loaded, ok = from_bytes<Line[>..]>(image);
    var lastl: Line? = null;
    for l in loaded { lastl .= l; }
    var back2: u8[>..] = [];
    var c2 .= lastl;
    while c2 { format(back2, c2.no, ":", c2.text.len, " "); c2 .= c2.prev; }
    print("reloaded ok=", ok, " from ", image.len, "-byte image; links still work: ", back2);

    image[image.len - 1] = 99;               // corrupt the last link byte
    var bad, bok = from_bytes<Line[>..]>(image);
    print("tampered image accepted? ", bok, " (len ", bad.len, ")");

    // ---- 4. scope = free ----------------------------------------------
    for round in 3 {
        var scratch: u8[>..] = [];
        for i in 100000 { scratch.push((i % 256) as! u8); }
        print("round ", round, ": ", scratch.len, " bytes scratch, freed by one store at '}'");
    }
}
