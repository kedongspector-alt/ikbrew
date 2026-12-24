// Static Mach-O loader. Code is written through a RW alias and run from the RX
// view (the only method that works on the test phone). No dyld and no rebasing:
// the guest must be position independent with no absolute pointers in its data.
#include "loader.h"
#include "ikernel.h"
#include "kernel_internal.h"

#include <errno.h>
#include <libkern/OSByteOrder.h>
#include <libkern/OSCacheControl.h>
#include <mach-o/fat.h>
#include <mach-o/loader.h>
#include <mach/mach.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

extern void ik_trampoline(void);

#define SVC_80       0xD4001001u
#define MRS_TPIDRRO  0xD53BD060u   // low 5 bits are the destination register
#define STUB_SIZE    40
#define MAX_FILE     (64u << 20)
#define MAX_SPAN     (100u << 20)  // keeps every `b` to a stub in range
#define MAX_SEGMENTS 16
#define ARM64_STATE  6             // ARM_THREAD_STATE64
#define ARM64_PC_AT  (16 + 32 * 8) // offset of pc inside LC_UNIXTHREAD

static uint32_t enc_b(const uint8_t *from, const uint8_t *to) {
    return 0x14000000u | ((uint32_t)((to - from) >> 2) & 0x03FFFFFFu);
}

static void write_stub(uint8_t *stub, const uint8_t *resume) {
    uint32_t code[8] = {
        0xD10203FFu,               // sub sp, sp, #128   (keep the guest's red zone)
        0xA9BF7BF0u,               // stp x16, x30, [sp, #-16]!
        0x580000DEu,               // ldr x30, =trampoline (literal at +32)
        0xD63F03C0u,               // blr x30
        0xA8C17BF0u,               // ldp x16, x30, [sp], #16
        0x910203FFu,               // add sp, sp, #128
        enc_b(stub + 24, resume),  // b back to the instruction after svc
        0xD503201Fu,               // nop
    };
    uint64_t target = (uint64_t)&ik_trampoline;
    memcpy(stub, code, sizeof code);
    memcpy(stub + 32, &target, sizeof target);
}

// mrs xN, TPIDRRO_EL0 becomes a branch here. Touches only xN.
static void write_tsd_stub(uint8_t *stub, const uint8_t *resume, uint32_t reg) {
    uint32_t code[4] = {
        0x58000000u | (4u << 5) | reg,         // ldr xN, =&ik_guest_tsd (literal at +16)
        0xF9400000u | (reg << 5) | reg,        // ldr xN, [xN]
        enc_b(stub + 8, resume),
        0xD503201Fu,                           // nop
    };
    uint64_t target = (uint64_t)&ik_guest_tsd;
    memcpy(stub, code, sizeof code);
    memcpy(stub + 16, &target, sizeof target);
}

static uint8_t *read_file(const char *path, size_t *len) {
    FILE *f = fopen(path, "rb");
    if (!f) { ik_log("open failed: %s\n", strerror(errno)); return NULL; }
    uint8_t *data = NULL;
    long n = -1;
    if (fseek(f, 0, SEEK_END) == 0) n = ftell(f);
    if (n > 0 && (unsigned long)n <= MAX_FILE && fseek(f, 0, SEEK_SET) == 0) data = malloc((size_t)n);
    if (data && fread(data, 1, (size_t)n, f) != (size_t)n) { free(data); data = NULL; }
    fclose(f);
    if (!data) ik_log("could not read the whole file\n");
    else *len = (size_t)n;
    return data;
}

typedef struct {
    struct segment_command_64 seg[MAX_SEGMENTS];
    const uint8_t *sections[MAX_SEGMENTS]; // section headers in the file buffer
    size_t count;
    uint64_t lo, hi, entry, text;
} layout_t;

static bool parse(const uint8_t *file, size_t len, size_t page, bool dynamic_ok, layout_t *out) {
    struct mach_header_64 h;
    if (len < sizeof h) { ik_log("too small to be a Mach-O\n"); return false; }
    memcpy(&h, file, sizeof h);
    if (h.magic != MH_MAGIC_64 || h.cputype != CPU_TYPE_ARM64 ||
        (h.filetype != MH_EXECUTE && h.filetype != MH_DYLINKER)) {
        ik_log("not an arm64 executable or dylinker\n");
        return false;
    }
    if (h.sizeofcmds > len - sizeof h) { ik_log("load commands run past the file\n"); return false; }

    memset(out, 0, sizeof *out);
    out->lo = UINT64_MAX;
    uint64_t text_addr = 0, entry_off = 0;
    bool has_main = false, has_thread = false;

    const uint8_t *cmd = file + sizeof h;
    size_t left = h.sizeofcmds;
    for (uint32_t i = 0; i < h.ncmds; i++) {
        struct load_command lc;
        if (left < sizeof lc) { ik_log("truncated load command\n"); return false; }
        memcpy(&lc, cmd, sizeof lc);
        if (lc.cmdsize < sizeof lc || lc.cmdsize > left) { ik_log("bad load command size\n"); return false; }

        if (!dynamic_ok && (lc.cmd == LC_LOAD_DYLINKER || lc.cmd == LC_LOAD_DYLIB)) {
            ik_log("needs dyld, which this ikernel does not provide yet\n");
            return false;
        } else if (lc.cmd == LC_ENCRYPTION_INFO_64 && lc.cmdsize >= sizeof(struct encryption_info_command_64)) {
            struct encryption_info_command_64 enc;
            memcpy(&enc, cmd, sizeof enc);
            if (enc.cryptid != 0) { ik_log("binary is encrypted\n"); return false; }
        } else if (lc.cmd == LC_SEGMENT_64) {
            struct segment_command_64 s;
            if (lc.cmdsize < sizeof s) { ik_log("short segment command\n"); return false; }
            memcpy(&s, cmd, sizeof s);
            // __LINKEDIT is mapped: dyld reads its own fixup chains from it.
            bool skip = s.maxprot == 0; // __PAGEZERO
            if (!skip) {
                if (out->count == MAX_SEGMENTS ||
                    s.nsects > (lc.cmdsize - sizeof s) / sizeof(struct section_64) ||
                    s.vmaddr % page != 0 || s.filesize > s.vmsize ||
                    s.fileoff > len || s.filesize > len - s.fileoff ||
                    s.vmsize > MAX_SPAN || s.vmaddr > UINT64_MAX - MAX_SPAN ||
                    ((s.initprot & VM_PROT_WRITE) && (s.initprot & VM_PROT_EXECUTE))) {
                    ik_log("unsupported segment %.16s\n", s.segname);
                    return false;
                }
                if (strncmp(s.segname, SEG_TEXT, 16) == 0) text_addr = s.vmaddr;
                if (s.vmaddr < out->lo) out->lo = s.vmaddr;
                if (s.vmaddr + s.vmsize > out->hi) out->hi = s.vmaddr + s.vmsize;
                out->seg[out->count] = s;
                out->sections[out->count] = cmd + sizeof s;
                out->count++;
            }
        } else if (lc.cmd == LC_MAIN && lc.cmdsize >= sizeof(struct entry_point_command)) {
            struct entry_point_command ep;
            memcpy(&ep, cmd, sizeof ep);
            entry_off = ep.entryoff;
            has_main = true;
        } else if (lc.cmd == LC_UNIXTHREAD && lc.cmdsize >= ARM64_PC_AT + 8) {
            uint32_t flavor;
            memcpy(&flavor, cmd + 8, sizeof flavor);
            if (flavor != ARM64_STATE) { ik_log("unexpected thread state\n"); return false; }
            memcpy(&out->entry, cmd + ARM64_PC_AT, sizeof out->entry);
            has_thread = true;
        }
        cmd += lc.cmdsize;
        left -= lc.cmdsize;
    }

    if (!out->count || out->hi - out->lo > MAX_SPAN) { ik_log("no loadable segments, or too large\n"); return false; }
    out->text = text_addr;
    if (has_main) out->entry = text_addr + entry_off;
    else if (!has_thread) { ik_log("no entry point\n"); return false; }

    for (size_t i = 0; i < out->count; i++) {
        const struct segment_command_64 *s = &out->seg[i];
        if ((s->initprot & VM_PROT_EXECUTE) && out->entry >= s->vmaddr && out->entry - s->vmaddr < s->vmsize)
            return true;
    }
    ik_log("entry point is not in an executable segment\n");
    return false;
}

// Visits every svc in instruction sections (not the whole __TEXT, which also
// holds constants). Patches when `rw` is set; always returns the count.
static bool for_each_svc(const uint8_t *file, const layout_t *l, uint8_t *rw, size_t stubs_off, size_t *sites) {
    size_t n = 0;
    for (size_t i = 0; i < l->count; i++) {
        const struct segment_command_64 *s = &l->seg[i];
        for (uint32_t j = 0; j < s->nsects; j++) {
            struct section_64 sec;
            memcpy(&sec, l->sections[i] + j * sizeof sec, sizeof sec);
            if (!(sec.flags & (S_ATTR_PURE_INSTRUCTIONS | S_ATTR_SOME_INSTRUCTIONS))) continue;
            if (sec.addr < s->vmaddr || sec.addr % 4 != 0 ||
                sec.offset < s->fileoff || sec.size > s->filesize ||
                sec.offset - s->fileoff > s->filesize - sec.size ||
                sec.addr - s->vmaddr != sec.offset - s->fileoff) {
                ik_log("bad section %.16s\n", sec.sectname);
                return false;
            }
            for (uint64_t off = 0; off + 4 <= sec.size; off += 4) {
                uint32_t insn;
                memcpy(&insn, file + sec.offset + off, 4);
                bool tsd = (insn & ~0x1Fu) == MRS_TPIDRRO && (insn & 0x1F) != 31;
                if (insn != SVC_80 && !tsd) continue;
                if (rw) {
                    uint8_t *site = rw + (sec.addr - l->lo) + off;
                    uint8_t *stub = rw + stubs_off + n * STUB_SIZE;
                    // Branch offsets match in both views since the layout is identical.
                    if (tsd) write_tsd_stub(stub, site + 4, insn & 0x1F);
                    else write_stub(stub, site + 4);
                    uint32_t branch = enc_b(site, stub);
                    memcpy(site, &branch, 4);
                }
                n++;
            }
        }
    }
    *sites = n;
    return true;
}

void ik_unload(ik_image *image) {
    if (image->rw) munmap(image->rw, image->size);
    if (image->rx) munmap(image->rx, image->size);
    memset(image, 0, sizeof *image);
}

static size_t round_up(size_t v, size_t page) { return (v + page - 1) & ~(page - 1); }

static bool map_image(const uint8_t *file, const layout_t *l, size_t page, ik_image *image) {
    size_t sites = 0, patched = 0;
    if (!for_each_svc(file, l, NULL, 0, &sites)) return false;

    size_t span = round_up((size_t)(l->hi - l->lo), page);
    size_t total = span + round_up(sites * STUB_SIZE, page);
    if (total > MAX_SPAN) { ik_log("image too large\n"); return false; }

    void *rx = mmap(NULL, total, PROT_READ | PROT_EXEC, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (rx == MAP_FAILED) { ik_log("mmap failed: %s\n", strerror(errno)); return false; }
    image->rx = rx;
    image->size = total;

    vm_address_t alias = 0;
    vm_prot_t cur = 0, max = 0;
    kern_return_t kr = vm_remap(mach_task_self(), &alias, total, 0, VM_FLAGS_ANYWHERE,
                                mach_task_self(), (vm_address_t)rx, FALSE,
                                &cur, &max, VM_INHERIT_NONE);
    if (kr != KERN_SUCCESS) { ik_log("vm_remap failed: %d\n", kr); return false; }
    image->rw = (uint8_t *)alias;
    if (mprotect(image->rw, total, PROT_READ | PROT_WRITE) != 0) {
        ik_log("alias mprotect failed: %s\n", strerror(errno));
        return false;
    }

    // Anonymous memory starts zeroed, which covers bss.
    for (size_t i = 0; i < l->count; i++)
        memcpy(image->rw + (l->seg[i].vmaddr - l->lo), file + l->seg[i].fileoff, (size_t)l->seg[i].filesize);
    if (!for_each_svc(file, l, image->rw, span, &patched) || patched != sites) return false;

    // Data is addressed relative to pc, so it must be writable in the RX view.
    for (size_t i = 0; i < l->count; i++) {
        const struct segment_command_64 *s = &l->seg[i];
        if (!(s->initprot & VM_PROT_WRITE) || !s->vmsize) continue;
        if (mprotect(image->rx + (s->vmaddr - l->lo), round_up((size_t)s->vmsize, page),
                     PROT_READ | PROT_WRITE) != 0) {
            ik_log("data mprotect failed: %s\n", strerror(errno));
            return false;
        }
    }
    // Flush only code: a flush faults in every page it covers.
    for (size_t i = 0; i < l->count; i++)
        if (l->seg[i].initprot & VM_PROT_EXECUTE)
            sys_icache_invalidate(image->rx + (l->seg[i].vmaddr - l->lo), (size_t)l->seg[i].filesize);
    if (total > span) sys_icache_invalidate(image->rx + span, total - span);
    image->entry = image->rx + (l->entry - l->lo);
    image->header = image->rx + (l->text - l->lo);
    ik_log("loaded %zu segments, patched %zu svc sites\n", l->count, patched); // includes thread pointer reads
    return true;
}

// Narrows a universal file to its arm64 slice, preferring arm64e.
static void pick_slice(const uint8_t **data, size_t *len) {
    struct fat_header fh;
    if (*len < sizeof fh) return;
    memcpy(&fh, *data, sizeof fh);
    if (OSSwapBigToHostInt32(fh.magic) != FAT_MAGIC) return;
    uint32_t count = OSSwapBigToHostInt32(fh.nfat_arch);
    const uint8_t *chosen = NULL;
    size_t chosen_len = 0;
    for (uint32_t i = 0; i < count && sizeof fh + (i + 1) * sizeof(struct fat_arch) <= *len; i++) {
        struct fat_arch a;
        memcpy(&a, *data + sizeof fh + i * sizeof a, sizeof a);
        uint32_t off = OSSwapBigToHostInt32(a.offset), size = OSSwapBigToHostInt32(a.size);
        if (OSSwapBigToHostInt32(a.cputype) != CPU_TYPE_ARM64 || off > *len || size > *len - off) continue;
        bool e = (OSSwapBigToHostInt32(a.cpusubtype) & 0xFF) == 2;
        if (!chosen || e) { chosen = *data + off; chosen_len = size; }
    }
    if (chosen) { *data = chosen; *len = chosen_len; }
}

bool ik_load(const char *path, ik_image *image, bool dynamic_ok) {
    memset(image, 0, sizeof *image);
    size_t len = 0, page = (size_t)getpagesize();
    uint8_t *file = read_file(path, &len);
    if (!file) return false;
    layout_t layout;
    const uint8_t *slice = file;
    pick_slice(&slice, &len);
    bool ok = parse(slice, len, page, dynamic_ok, &layout) && map_image(slice, &layout, page, image);
    free(file);
    if (!ok) ik_unload(image);
    return ok;
}
