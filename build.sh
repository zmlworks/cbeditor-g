#!/bin/sh
# CBEditor-G - Windows x64 build with MinGW-w64 cross toolchain (Debian/Ubuntu: gcc-mingw-w64-x86-64)
# output: out/CBEditorG-<version>.exe   (gbuf.c is #included by editor.c)
set -eu
cd "$(dirname "$0")"
VER=$(sed -n 's/^#define APPVER *L"\(.*\)"/\1/p' editor.c)
CC=${CC:-x86_64-w64-mingw32-gcc}
WINDRES=${WINDRES:-x86_64-w64-mingw32-windres}
mkdir -p out
$WINDRES -O coff -i app.rc -o app.res.o
$CC -O2 -Wall -Wextra -std=c11 -municode -mwindows -static -s ${CFLAGS:-} \
    -Wl,--dynamicbase -Wl,--nxcompat -Wl,--high-entropy-va \
    -o out/CBEditorG-$VER.exe editor.c regex.c app.res.o \
    -limm32 -ldwmapi -luxtheme -lcomctl32 -lcomdlg32 -lshell32 -lgdi32 -luser32 -lpsapi -lkernel32
rm -f app.res.o
echo "built out/CBEditorG-$VER.exe ($(stat -c %s out/CBEditorG-$VER.exe) bytes)"
