#!/bin/sh
# Cross/native mingw-w64 build - produced bin/QuarrySaveManager2.exe
set -e
cd "$(dirname "$0")/src"
CC=x86_64-w64-mingw32-gcc
CXX=x86_64-w64-mingw32-g++
$CC  -std=c11   -O2 -c comp/mz/mz_inflate.c -o ../mz_inflate.o
$CC  -std=c11   -O2 -c comp/mz/mz_deflate.c -o ../mz_deflate.o
x86_64-w64-mingw32-windres -I. app.rc -O coff -o ../res.o
$CXX -std=c++17 -O2 -municode -mwindows -I. \
  -DUNICODE -D_UNICODE -DWINVER=0x0A00 -D_WIN32_WINNT=0x0A00 \
  main.cpp quarrysave.cpp catalog.cpp costume.cpp blobvars.cpp ui.cpp images.cpp sfx.cpp comp/deflate.cpp \
  ../mz_inflate.o ../mz_deflate.o ../res.o \
  -o ../bin/QuarrySaveManager2.exe \
  -static -static-libgcc -static-libstdc++ \
  -luser32 -lgdi32 -ladvapi32 -lshell32 -lole32 -lcomctl32 -lwinmm \
  -Wall -Wextra -Wno-missing-field-initializers -Wno-cast-function-type
x86_64-w64-mingw32-strip ../bin/QuarrySaveManager2.exe
rm -f ../mz_inflate.o ../mz_deflate.o ../res.o
echo "-> bin/QuarrySaveManager2.exe"
