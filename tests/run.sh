#!/bin/sh
# Linux tests for the gbuf engine (VirtualAlloc is shimmed with mmap/mprotect/madvise in gbuf.c).
#   tests/run.sh          unit tests (-O2 + debug bounds checks)
#   tests/run.sh asan     the same under AddressSanitizer + UBSan
#   tests/run.sh bench    old CBEditor 1.4.1 storage vs gbuf (bench/bench.c)
set -eu
cd "$(dirname "$0")/.."
case "${1:-unit}" in
unit) gcc -O2 -Wall -Wextra -DGB_DEBUG -o /tmp/cbg_test tests/test_gbuf.c && /tmp/cbg_test ;;
asan) gcc -O1 -g -DGB_DEBUG -fsanitize=address,undefined -fno-omit-frame-pointer -o /tmp/cbg_test_asan tests/test_gbuf.c && /tmp/cbg_test_asan 1 2 3 4 6 ;;
bench) gcc -O2 -DOLD -w -o /tmp/cbg_bold bench/bench.c && gcc -O2 -o /tmp/cbg_bnew bench/bench.c
       echo "== old (CBEditor 1.4.1 piece storage)"; /tmp/cbg_bold; echo "== new (gbuf)"; /tmp/cbg_bnew ;;
*) echo "usage: $0 [unit|asan|bench]"; exit 2 ;;
esac
