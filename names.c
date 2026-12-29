// SPDX-License-Identifier: GPL-3.0-or-later
// iOS's libraries have no names left for their own functions: a log says <redacted> for
// each. The methods of their classes still have theirs, as the Objective-C runtime needs
// them. So the class lists of a library say which method starts where.
//
// The layouts are those of Apple's objc4 (objc-runtime-new.h) and dyld (dyld_cache_format.h).
#include "names.h"

#include <dlfcn.h>
#include <mach-o/loader.h>
#include <mach/mach.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <uuid/uuid.h>

_Thread_local sigjmp_buf ik_way_out;
_Thread_local volatile sig_atomic_t ik_may_fault;

extern const void *_dyld_get_shared_cache_range(size_t *length);

#define PLAIN(p)      ((uint64_t)(p) & 0x0000007FFFFFFFFFull) // without signature and tags
#define OBJC_OPTS_AT  464  // in the cache's header: where the runtime's tables are
#define FAR           0x8000 // a function this far behind a method has nothing to do with it

typedef struct {
    uint64_t function, best; // looked for, and the last method that starts no later
    char selector[128], owner[96];
    bool of_class;
    const char *selectors;   // what the cache counts the names of its methods from
} search;

static uint64_t word(uint64_t at) { uint64_t value; memcpy(&value, (const void *)at, 8); return value; }
static uint32_t half(uint64_t at) { uint32_t value; memcpy(&value, (const void *)at, 4); return value; }

static const char *shared_selectors(void) {
    size_t size = 0;
    const uint8_t *cache = _dyld_get_shared_cache_range(&size);
    if (!cache) return NULL;
    const uint64_t tables = word((uint64_t)cache + OBJC_OPTS_AT); // version, flags, six offsets; the last one is it
    if (!tables || tables > size - 56) return NULL;
    const uint64_t base = word((uint64_t)cache + tables + 48);
    return base && base < size ? (const char *)cache + base : NULL;
}

static void look_at_methods(search *s, uint64_t list, const char *owner, bool of_class) {
    const uint32_t kind = half(list), count = half(list + 4), size = kind & 0xFFFC;
    const bool small = kind >> 31, shared = kind >> 30 & 1;
    if (size != (small ? 12 : 24) || count > 100000) return;
    for (uint32_t i = 0; i < count; i++) {
        const uint64_t at = list + 8 + (uint64_t)i * size;
        const uint64_t code = small ? at + 8 + (uint64_t)(int64_t)(int32_t)half(at + 8) : PLAIN(word(at + 16));
        if (code > s->function || code <= s->best) continue;
        const int64_t name = (int32_t)half(at);
        const char *selector = !small ? (const char *)PLAIN(word(at)) :
                               !shared ? (const char *)PLAIN(word(at + (uint64_t)name)) :
                               s->selectors ? s->selectors + name : "?";
        s->best = code;
        s->of_class = of_class;
        strlcpy(s->selector, selector, sizeof s->selector);
        strlcpy(s->owner, owner, sizeof s->owner);
    }
}

// A list of methods, or a list of such lists: the class's own and those of its categories.
static void look_at_lists(search *s, uint64_t lists, const char *owner, bool of_class) {
    const uint64_t at = PLAIN(lists) & ~7ull;
    if (!at) return;
    if (!(lists & 1)) { look_at_methods(s, at, owner, of_class); return; }
    const uint32_t count = half(at + 4);
    for (uint32_t i = 0; i < count && i < 4096; i++) {
        const uint64_t entry = at + 8 + 8ull * i;
        look_at_methods(s, entry + (uint64_t)((int64_t)word(entry) >> 16), owner, of_class);
    }
}

// What the compiler wrote down about a class. One in use has moved that a step or two away.
static uint64_t class_facts(uint64_t cls) {
    const uint64_t data = PLAIN(word(cls + 32)) & ~7ull;
    if (!data || !(half(data) >> 31)) return data;
    const uint64_t next = word(data + 8);
    return next & 1 ? PLAIN(word(PLAIN(next) & ~7ull)) & ~7ull : PLAIN(next) & ~7ull;
}

static const char *class_name(uint64_t cls) {
    const uint64_t facts = cls ? class_facts(cls) : 0;
    return facts ? (const char *)PLAIN(word(facts + 24)) : "?";
}

static void look_through(search *s, const struct mach_header_64 *image) {
    if (image->magic != MH_MAGIC_64) return;
    uint64_t moved = 0;
    for (int round = 0; round < 2; round++) { // first how far it was moved, then its lists
        const struct load_command *command = (const void *)(image + 1);
        for (uint32_t i = 0; i < image->ncmds; i++, command = (const void *)((const uint8_t *)command + command->cmdsize)) {
            if (command->cmd != LC_SEGMENT_64) continue;
            const struct segment_command_64 *segment = (const void *)command;
            if (!round) {
                if (strcmp(segment->segname, "__TEXT") == 0) moved = (uint64_t)image - segment->vmaddr;
                continue;
            }
            const struct section_64 *section = (const void *)(segment + 1);
            for (uint32_t n = 0; n < segment->nsects; n++, section++) {
                const bool classes = strncmp(section->sectname, "__objc_classlist", 16) == 0;
                const bool categories = strncmp(section->sectname, "__objc_catlist", 14) == 0;
                for (uint64_t at = section->addr + moved, end = at + section->size; (classes || categories) && at < end; at += 8) {
                    const uint64_t it = PLAIN(word(at)) & ~7ull;
                    if (!it) continue;
                    if (categories) { // name, class, methods, methods of the class
                        const char *owner = class_name(PLAIN(word(it + 8)) & ~7ull);
                        look_at_lists(s, word(it + 16), owner, false);
                        look_at_lists(s, word(it + 24), owner, true);
                        continue;
                    }
                    const uint64_t facts = class_facts(it), meta = PLAIN(word(it)) & ~7ull;
                    const uint64_t meta_facts = meta ? class_facts(meta) : 0;
                    if (!facts) continue;
                    const char *owner = (const char *)PLAIN(word(facts + 24));
                    look_at_lists(s, word(facts + 32), owner, false);
                    if (meta_facts) look_at_lists(s, word(meta_facts + 32), owner, true);
                }
            }
        }
    }
}

bool ik_method_name(uint64_t function, const void *image, char *to, size_t room) {
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    static struct { uint64_t function; char name[240]; } known[1024]; // the same ones come up again and again
    static search s;
    // In a crash the lock may be this thread's own: then the name is not worth the wait.
    if (!function || !image || pthread_mutex_trylock(&lock)) return false;
    const size_t slot = (size_t)(function >> 2) % 1024;
    if (known[slot].function != function) {
        memset(&s, 0, sizeof s);
        s.function = function;
        known[slot].function = 0;
        known[slot].name[0] = 0;
        ik_may_fault = 1;
        if (sigsetjmp(ik_way_out, 1) == 0) {
            s.selectors = shared_selectors();
            look_through(&s, image);
        }
        ik_may_fault = 0;
        if (s.best && function - s.best < FAR)
            snprintf(known[slot].name, sizeof known[slot].name, "%s%c[%s %s]", s.best == function ? "" : "after ",
                     s.of_class ? '+' : '-', s.owner, s.selector);
        known[slot].function = function;
    }
    strlcpy(to, known[slot].name, room);
    pthread_mutex_unlock(&lock);
    return to[0] != 0;
}

// ---- Notes about crashes. Apple's libraries keep a structure in a section of its own,
// __crash_info, for the reason of a crash: a version, a text, a signature, a backtrace, a
// second text. iOS copies it into crash reports; a guest's crash makes none, so it is read here.

typedef struct { // dyld's dyld_priv.h
    uint64_t version, unslid, text_size;
    uuid_t uuid;
    const char *path;
    uint64_t text_offset;
} text_info;

static bool guest_bytes(uint64_t from, void *to, size_t size) { // a page the guest never touched is not there
    vm_size_t got = 0;
    return vm_read_overwrite(mach_task_self(), (vm_address_t)from, size, (vm_address_t)to, &got) == KERN_SUCCESS && got == size;
}

static bool guest_text(uint64_t from, char *to, size_t room) {
    size_t n = 0;
    while (n + 1 < room && guest_bytes(from + n, to + n, 1) && to[n]) n++;
    to[n] = 0;
    return n > 0;
}

// Where the section is, counted from the start of the cache. 0: this library has none.
static uint64_t notes_at(const uint8_t *cache, const struct mach_header_64 *image) {
    uint64_t moved = 0, found = 0;
    const struct load_command *command = (const void *)(image + 1);
    if (image->magic != MH_MAGIC_64) return 0;
    for (uint32_t i = 0; i < image->ncmds; i++, command = (const void *)((const uint8_t *)command + command->cmdsize)) {
        if (command->cmd != LC_SEGMENT_64) continue;
        const struct segment_command_64 *segment = (const void *)command;
        if (strcmp(segment->segname, "__TEXT") == 0) moved = (uint64_t)image - segment->vmaddr;
        const struct section_64 *section = (const void *)(segment + 1);
        for (uint32_t n = 0; n < segment->nsects; n++)
            if (strncmp(section[n].sectname, "__crash_info", 16) == 0 && section[n].size >= 40) found = section[n].addr;
    }
    return found ? found + moved - (uint64_t)cache : 0;
}

void ik_crash_notes(uint64_t base, void (*tell)(const char *library, const char *text)) {
    int (*iterate)(const uuid_t, void (^)(const text_info *)) = dlsym(RTLD_DEFAULT, "dyld_shared_cache_iterate_text");
    bool (*uuid_of)(uuid_t) = dlsym(RTLD_DEFAULT, "_dyld_get_shared_cache_uuid");
    size_t size = 0;
    const uint8_t *cache = _dyld_get_shared_cache_range(&size);
    uuid_t uuid;
    if (!cache || !iterate || !uuid_of || !uuid_of(uuid)) return;
    iterate(uuid, ^(const text_info *info) {
        if (!info->text_offset && !strstr(info->path, "libobjc")) return;
        const uint64_t at = notes_at(cache, (const void *)(cache + info->text_offset));
        uint64_t notes[5];
        if (!at || at >= size || !guest_bytes(base + at, notes, sizeof notes)) return;
        const char *name = strrchr(info->path, '/');
        for (int i = 1; i < 5; i += 3) { // the first text, the second
            char text[900];
            if (PLAIN(notes[i]) && guest_text(PLAIN(notes[i]), text, sizeof text)) tell(name ? name + 1 : info->path, text);
        }
    });
}
