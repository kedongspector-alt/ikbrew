// SPDX-License-Identifier: GPL-3.0-or-later
// Asks for the names of methods whose names are known from the runtime, and of functions
// in a library that this program has not loaded.
#import <Foundation/Foundation.h>
#import <objc/runtime.h>
#include <dlfcn.h>
#include <mach/mach_time.h>
#include <uuid/uuid.h>
#include "names.h"

typedef struct { // from dyld's dyld_priv.h
    uint64_t version, unslid, text_size;
    uuid_t uuid;
    const char *path;
    uint64_t text_offset;
} text_info;

static int failures;

static void check(Class cls, SEL selector, bool of_class) {
    Method method = of_class ? class_getClassMethod(cls, selector) : class_getInstanceMethod(cls, selector);
    const uint64_t code = (uint64_t)method_getImplementation(method) & 0x7FFFFFFFFFull;
    Dl_info info = { 0 };
    char name[240] = "", want[240];
    snprintf(want, sizeof want, "%c[%s %s]", of_class ? '+' : '-', class_getName(cls), sel_getName(selector));
    const bool known = dladdr((void *)code, &info) && ik_method_name(code, info.dli_fbase, name, sizeof name);
    if (known && strcmp(name, want) == 0) return;
    printf("names: FAILED %s is \"%s\"\n", want, name);
    failures++;
}

int main(void) {
    @autoreleasepool {
        [NSUserDefaults.standardUserDefaults objectForKey:@"any"]; // a class in use
        check(NSUserDefaults.class, @selector(objectForKey:), false);
        check(NSUserDefaults.class, @selector(standardUserDefaults), true);
        check(NSBundle.class, @selector(bundleIdentifier), false);
        check(NSURLComponents.class, @selector(componentsWithString:), true); // probably not in use
        check(NSString.class, @selector(stringByAppendingPathComponent:), false); // from a category

        size_t size = 0;
        const uint8_t *(*range)(size_t *) = dlsym(RTLD_DEFAULT, "_dyld_get_shared_cache_range");
        bool (*uuid_of)(uuid_t) = dlsym(RTLD_DEFAULT, "_dyld_get_shared_cache_uuid");
        int (*iterate)(const uuid_t, void (^)(const text_info *)) = dlsym(RTLD_DEFAULT, "dyld_shared_cache_iterate_text");
        const uint8_t *cache = range ? range(&size) : NULL;
        uuid_t uuid;
        __block const uint8_t *image = NULL;
        __block uint64_t length = 0;
        if (cache && uuid_of && iterate && uuid_of(uuid))
            iterate(uuid, ^(const text_info *info) {
                if (!strstr(info->path, "/MapKit.framework/") || image) return;
                image = cache + info->text_offset;
                length = info->text_size;
            });
        if (image) {
            int asked = 0, methods = 0, behind = 0;
            const uint64_t began = mach_absolute_time();
            for (uint64_t at = length / 8; at < length / 2 && asked < 100; at += length / 400) {
                Dl_info info = { 0 };
                char name[240] = "";
                if (!dladdr(image + at, &info) || info.dli_fbase != image) continue;
                asked++;
                if (!ik_method_name((uint64_t)info.dli_saddr, image, name, sizeof name)) continue;
                if (strncmp(name, "after ", 6) == 0) behind++; else methods++;
                if (asked % 25 == 1) printf("names: %s for %s\n", name, info.dli_sname ?: "?");
            }
            mach_timebase_info_data_t base;
            mach_timebase_info(&base);
            printf("names: of %d functions in a library not loaded, %d are methods and %d come behind one; %.1f ms each\n", asked,
                   methods, behind, (double)(mach_absolute_time() - began) * base.numer / base.denom / 1e6 / (asked ?: 1));
            if (asked < 20 || methods < asked / 5) failures++;
        } else { printf("names: the library to try was not found\n"); failures++; }
        printf("names: %s\n", failures ? "FAILED" : "ok");
    }
    return failures != 0;
}
