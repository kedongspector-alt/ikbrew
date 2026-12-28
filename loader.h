// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
    uint8_t *rx;          // where the guest runs
    uint8_t *rw;          // writable alias of the same memory
    size_t size;
    const uint8_t *entry; // inside rx
    const uint8_t *header; // the loaded mach_header, inside rx
} ik_image;

// Maps an arm64(e) executable or dylinker and patches its `svc #0x80` and thread
// pointer reads. Executables that need dyld are refused unless `dynamic_ok`.
bool ik_load(const char *path, ik_image *image, bool dynamic_ok);
void ik_unload(ik_image *image);
