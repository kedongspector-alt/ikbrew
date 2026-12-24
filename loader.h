#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
    uint8_t *rx;          // where the guest runs
    uint8_t *rw;          // writable alias of the same memory
    size_t size;
    const uint8_t *entry; // inside rx
} ik_image;

// Maps a static arm64 MH_EXECUTE and patches its `svc #0x80` sites.
bool ik_load(const char *path, ik_image *image);
void ik_unload(ik_image *image);
