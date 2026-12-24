// The guest's shared cache: built from this system's cache files at a free
// address, filled page by page on first touch.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

bool cache_map(void);                 // reserve and describe; fills nothing lazy
void cache_unmap(void);
uint8_t *cache_base(void);            // guest address of the cache header, or NULL
size_t cache_span(void);
bool cache_fill(uint64_t address);    // true if `address` was an untouched page, now filled
void cache_ensure(uint64_t address, size_t length); // fill before the kernel reads it
void cache_report(void);
// The guest's vm_protect on cache data (never on code, which must stay RX).
bool cache_protect(uint64_t address, uint64_t length, int prot);
const char *cache_path(void);         // the main cache file

// Cache code is patched with `brk` instead of branches: no stub can be within
// branch range of everywhere in a region this large.
#define CACHE_BRK_SVC 0x80u
#define CACHE_BRK_TSD 0x1000u         // | destination register
