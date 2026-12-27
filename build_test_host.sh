#!/bin/bash
# The test program for a build Mac, and Mac builds of the guests named as arguments.
set -e
mkdir -p mac
xcrun -sdk macosx clang -arch arm64 -DIK_HOST_TEST -O1 -Wall \
  ikernel.c loader.c probe.c dyld_run.c cache.c shared.c trampoline.S test_host.c -framework CoreFoundation -o test_host &
host=$!
for p in "$@"; do
  case $p in
    metal) xcrun -sdk macosx clang -arch arm64 -fobjc-arc -O1 -Wall -framework Foundation -framework Metal metal.m -o mac/metal.macho ;;
    *) xcrun -sdk macosx clang -arch arm64 -O1 -Wall $p.c -o mac/$p.macho ;;
  esac
done
wait $host
