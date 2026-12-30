// SPDX-License-Identifier: GPL-3.0-or-later
// The guest's shared cache: built from this system's cache files at a free
// address, filled page by page on first touch.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// The files are read once; every guest process then gets its own copy at a
// fixed address. Its addresses are reserved, its pages are mapped as they are touched.
// Ten is what fits: a copy needs an unbroken 4.9 GB of addresses, and an app has
// about 52 GB of them free.
#define CACHE_COPIES 10

bool cache_open(void);
void cache_close(void);
int cache_new(void);                 // a new copy, or -1
uint8_t *cache_base(int copy);       // guest address of that copy's header
size_t cache_span(void);
uint64_t cache_reserved(void);       // bytes of addresses kept for all the copies
void cache_drop(int copy);           // unmap everything the copy filled
bool cache_fill(uint64_t address);   // true if `address` was an untouched page, now filled
void cache_ensure(uint64_t address, size_t length); // fill before the kernel reads it
void cache_report(int copy);
// The guest's vm_protect on cache data (never on code, which must stay RX).
bool cache_protect(uint64_t address, uint64_t length, int prot);
const char *cache_path(void);        // the main cache file

// System calls in cache code are patched with `brk`, and so are thread pointer reads
// that find no room for a jump. A trap takes microseconds, a jump about a nanosecond, and
// every lock and allocation reads the thread pointer.
#define CACHE_BRK_SVC 0x80u
#define CACHE_BRK_TSD 0x1000u         // | destination register
