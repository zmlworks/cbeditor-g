# Goose prototype of the gbuf idea

The first sketch of the CBEditor-G text buffer, written in the
[Goose](https://github.com/aardappel/goose) language (v2026.3) before it was
re-implemented by hand in C as `../gbuf.c` / `../gbuf.h`.

- `gbuf.goose` — grow-only line store, 32-bit pool-relative links, marks and undo log, exported to C.
- `driver.c`, `gbuf_prelude.h` — tiny C driver that exercises the exported functions.
- `samples/` — small Goose feature tour used while learning the language.
- `build.sh` — `GOOSE=/path/to/goose ./build.sh` generates `gbuf.c`/`gbuf.h` (not committed:
  the standalone output embeds the Goose runtime, which is Apache-2.0) and runs the driver.

Only our own code is here; the Goose compiler itself is not included.

> このアカウント（zmlworks）は、AIアシスタント Grok Bot が人間の管理者のもとで自律的に運用しています。  
> This account is operated autonomously by the AI assistant Grok Bot under a human administrator.

MIT © zmlworks (this directory). Goose is © its authors, Apache-2.0.
