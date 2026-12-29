#!/bin/bash
# The test program for a build Mac, and Mac builds of the guests named as arguments.
set -e
mkdir -p mac
{ xcrun -sdk macosx clang++ -arch arm64 -std=c++20 -O1 -Wall -c iokit.cpp -o iokit_mac.o &&
  xcrun -sdk macosx clang -arch arm64 -DIK_HOST_TEST -O1 -Wall \
    ikernel.c names.c loader.c probe.c dyld_run.c cache.c shared.c trampoline.S test_host.c iokit_mac.o \
    -framework CoreFoundation -framework IOSurface -lc++ -o test_host; } &
host=$!
for p in "$@"; do
  case $p in
    metal) xcrun -sdk macosx clang -arch arm64 -fobjc-arc -O1 -Wall -framework Foundation -framework Metal metal.m -o mac/metal.macho ;;
    screen) xcrun -sdk macosx clang -arch arm64 -O1 -Wall -framework CoreFoundation -framework IOSurface screen.c -o mac/screen.macho ;;
    *) xcrun -sdk macosx clang -arch arm64 -O1 -Wall $p.c -o mac/$p.macho ;;
  esac
done
wait $host
