#!/bin/sh
# Compile the Goose prototype buffer engine to C and run the small C driver.
# GOOSE: path to the Goose compiler (https://github.com/aardappel/goose), default "goose" on PATH.
set -e
cd "$(dirname "$0")"
G=${GOOSE:-goose}
$G --standalone --header gbuf.h -o gbuf.c gbuf.goose
gcc -O2 gbuf.c driver.c -o editor_test -lm -pthread
./editor_test
