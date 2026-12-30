// SPDX-License-Identifier: GPL-3.0-or-later
// Follows made-up messages between two processes, 10 (Brew) and 20 (a helper),
// whose names for the same port differ, and checks who is taken for the sender.
#include "shared.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>

static int failures;
#define CHECK(what, got, want) do { long long g = (long long)(got), w = (long long)(want); \
    if (g != w) { failures++; printf("FAILED %s: %lld, not %lld\n", what, g, w); } } while (0)

static sh_state *s;

static void *traffic(void *context) {
    int me = *(int *)context;
    for (uint32_t i = 0; i < 20000; i++) {
        sh_message out = { .to = 0x5000 + (uint32_t)me, .id = i, .size = 40 };
        sh_send(s, me, 2000 + me, &out);
        int from = sh_receive(s, me, &out);
        if (from != 2000 + me) {
            printf("FAILED traffic of %d: message %u from %d\n", me, i, from);
            __atomic_add_fetch(&failures, 1, __ATOMIC_RELAXED);
            break;
        }
    }
    return NULL;
}

int main(void) {
    s = calloc(1, sizeof *s);
    if (!s) return 1;
    sh_enter(s, 10);
    sh_enter(s, 20);
    sh_enter(s, 20);
    CHECK("family", s->family[2], 0);
    CHECK("stranger", sh_is_family(s, 30), false);

    uint32_t stamp[8] = { 9, 501, 501, 501, 501, 20, 7, 77 }, got[8] = { 0 };
    sh_set_token(s, 20, stamp);
    CHECK("token", sh_token(s, 20, got), true);
    CHECK("its session", got[6], 7);
    CHECK("its version", got[7], 77);
    CHECK("token not told", sh_token(s, 10, got), false);
    CHECK("token of a stranger", sh_token(s, 30, got), false);

    // One process: names are the same on both ends.
    sh_message local = { .to = 0x103, .reply = 0x203, .id = 1, .size = 100 };
    sh_send(s, 10, 1022, &local);
    CHECK("local", sh_receive(s, 10, &(sh_message){ .to = 0x103, .reply = 0x303, .reply_once = true, .id = 1, .size = 100 }), 1022);
    sh_send(s, 10, 1, &(sh_message){ .to = 0x303, .id = 2, .size = 50 });
    CHECK("local answer", sh_receive(s, 10, &(sh_message){ .to = 0x203, .id = 2, .size = 50 }), 1);

    // launchd's port, 0x503 in Brew, is 0x903 in the helper.
    sh_set_identity(s, 20, 0x903, sh_identity(s, 10, 0x503));
    // notifyd checks in; the answer brings the right to receive on its service port.
    sh_send(s, 20, 1094, &(sh_message){ .to = 0x903, .reply = 0xa03, .id = 0x400000ce, .size = 168 });
    CHECK("check in", sh_receive(s, 10, &(sh_message){ .to = 0x503, .reply = 0x603, .reply_once = true, .id = 0x400000ce, .size = 168 }), 1094);
    sh_send(s, 10, 1, &(sh_message){ .to = 0x603, .id = 0x20000000, .size = 72, .count = 1, .ports = { 0x703 } });
    CHECK("its answer", sh_receive(s, 20, &(sh_message){ .to = 0xa03, .id = 0x20000000, .size = 72, .count = 1, .ports = { 0xb03 } }), 1);
    CHECK("a used right is forgotten", sh_knows(s, 10, 0x603), false);

    // Two clients in Brew write to that port at once, with the same kind of message.
    sh_send(s, 10, 1068, &(sh_message){ .to = 0x703, .reply = 0xc03, .id = 1023, .size = 24 });
    sh_send(s, 10, 1033, &(sh_message){ .to = 0x703, .reply = 0xd03, .id = 1023, .size = 24 });
    CHECK("first client", sh_receive(s, 20, &(sh_message){ .to = 0xb03, .reply = 0xe03, .reply_once = true, .id = 1023, .size = 24 }), 1068);
    CHECK("second client", sh_receive(s, 20, &(sh_message){ .to = 0xb03, .reply = 0xf03, .reply_once = true, .id = 1023, .size = 24 }), 1033);
    // The answers go out in the other order, one with a port of the helper's own.
    sh_send(s, 20, 1094, &(sh_message){ .to = 0xf03, .id = 1123, .size = 48, .count = 2, .ports = { 0, 0x1103 } });
    sh_send(s, 20, 1094, &(sh_message){ .to = 0xe03, .id = 1123, .size = 48 });
    CHECK("answer to the second", sh_receive(s, 10, &(sh_message){ .to = 0xd03, .id = 1123, .size = 48, .count = 2, .ports = { 0, 0x1203 } }), 1094);
    CHECK("answer to the first", sh_receive(s, 10, &(sh_message){ .to = 0xc03, .id = 1123, .size = 48 }), 1094);
    sh_send(s, 10, 1033, &(sh_message){ .to = 0x1203, .id = 7, .size = 30 });
    CHECK("the helper's own port", sh_receive(s, 20, &(sh_message){ .to = 0x1103, .id = 7, .size = 32 }), 1033);

    // Two threads of one program ask launchd the same at once, and iOS lets the second one
    // through first. The first answer then goes to the thread whose question was noted second.
    for (int round = 0; round < 3; round++) {
        sh_send(s, 10, 1058, &(sh_message){ .to = 0x503, .reply = 0x2103, .id = 0x400000cf, .size = 208 });
        sh_send(s, 10, 1058, &(sh_message){ .to = 0x503, .reply = 0x2203, .id = 0x400000cf, .size = 208 });
        CHECK("asks first", sh_receive(s, 10, &(sh_message){ .to = 0x503, .reply = 0x2303, .reply_once = true, .id = 0x400000cf, .size = 208, .real = 10 }), 1058);
        sh_send(s, 10, 1, &(sh_message){ .to = 0x2303, .id = 0x20000000, .size = 108 });
        CHECK("an answer from elsewhere", sh_receive(s, 10, &(sh_message){ .to = 0x2203, .id = 0x20000000, .size = 108, .real = 99 }), 0);
        CHECK("answer to the overtaker", sh_receive(s, 10, &(sh_message){ .to = 0x2203, .id = 0x20000000, .size = 108, .real = 10 }), 1);
        CHECK("asks second", sh_receive(s, 10, &(sh_message){ .to = 0x503, .reply = 0x2403, .reply_once = true, .id = 0x400000cf, .size = 208, .real = 10 }), 1058);
        sh_send(s, 10, 1, &(sh_message){ .to = 0x2403, .id = 0x20000000, .size = 108 });
        CHECK("answer to the overtaken", sh_receive(s, 10, &(sh_message){ .to = 0x2103, .id = 0x20000000, .size = 108, .real = 10 }), 1);
    }
    CHECK("no more answers", sh_receive(s, 10, &(sh_message){ .to = 0x2103, .id = 0x20000000, .size = 108, .real = 10 }), 0);
    // Programs in two processes do so: iOS tells which process each message is from.
    sh_send(s, 10, 1068, &(sh_message){ .to = 0x703, .id = 6, .size = 24 });
    sh_send(s, 20, 1094, &(sh_message){ .to = 0xb03, .id = 6, .size = 24 });
    CHECK("the helper's came first", sh_receive(s, 20, &(sh_message){ .to = 0xb03, .id = 6, .size = 24, .real = 20 }), 1094);
    CHECK("then Brew's", sh_receive(s, 20, &(sh_message){ .to = 0xb03, .id = 6, .size = 24, .real = 10 }), 1068);

    // A failed send, a message nobody noted, a name used again for something else.
    sh_forget(s, sh_send(s, 10, 1068, &(sh_message){ .to = 0x703, .id = 5, .size = 24 }));
    CHECK("not sent", sh_receive(s, 20, &(sh_message){ .to = 0xb03, .id = 5, .size = 24 }), 0);
    sh_send(s, 10, 1022, &(sh_message){ .to = 0x503, .id = 9, .size = 24, .count = 1, .ports = { 0x1203 } });
    CHECK("home again", sh_receive(s, 10, &(sh_message){ .to = 0x503, .id = 9, .size = 24, .count = 1, .ports = { 0x1203 } }), 1022);
    CHECK("still the helper's", sh_identity(s, 10, 0x1203), sh_identity(s, 20, 0x1103));

    sh_member *m = sh_add_member(s, 1094);
    m->uid = 33;
    CHECK("member", sh_member_with(s, 1094)->uid, 33);
    CHECK("no member", sh_member_with(s, 1095) == NULL, true);

    // A slow receiver: thousands of other messages come and go before it looks, and
    // more than there is room for go to iOS and are never seen again.
    sh_send(s, 10, 1068, &(sh_message){ .to = 0x703, .id = 77, .size = 24 });
    sh_send(s, 10, 1033, &(sh_message){ .to = 0x703, .id = 77, .size = 24 });
    for (uint32_t i = 0; i < 10000; i++) {
        sh_send(s, 10, 1, &(sh_message){ .to = 0x503, .id = 78, .size = 24 });
        sh_receive(s, 10, &(sh_message){ .to = 0x503, .id = 78, .size = 24 });
    }
    CHECK("slow, first", sh_receive(s, 20, &(sh_message){ .to = 0xb03, .id = 77, .size = 24 }), 1068);
    CHECK("slow, second", sh_receive(s, 20, &(sh_message){ .to = 0xb03, .id = 77, .size = 24 }), 1033);
    for (uint32_t i = 0; i < 10000; i++) sh_send(s, 10, 1022, &(sh_message){ .to = 0x9903, .id = i, .size = 24 });
    sh_send(s, 10, 1022, &(sh_message){ .to = 0x503, .id = 79, .size = 24 });
    CHECK("when full", sh_receive(s, 10, &(sh_message){ .to = 0x503, .id = 79, .size = 24 }), 1022);

    // Programs that write to iOS's log fill every place again and again. A message that waits
    // for a busy program meanwhile keeps its sender, and so do as many as fit in its queue.
    for (uint32_t i = 0; i < 1000; i++) sh_send(s, 10, i % 2 ? 1022 : 1033, &(sh_message){ .to = 0x703, .id = 80, .size = 24 });
    for (uint32_t i = 0; i < 200000; i++)
        sh_send(s, 10, 1068, &(sh_message){ .to = 0xa0003 + 0x100 * (i % 7 ? 0 : i % 12), .id = 0x10000000, .size = 500 });
    for (uint32_t i = 0; i < 1000; i++) {
        const int from = sh_receive(s, 20, &(sh_message){ .to = 0xb03, .id = 80, .size = 24, .real = 10 });
        if (from == (i % 2 ? 1022 : 1033)) continue;
        CHECK("behind a flood", from, i % 2 ? 1022 : 1033);
        break;
    }
    int used = 0;
    for (int i = 0; i < SH_NOTES; i++) {
        used += s->waiting[i] != 0;
        if (s->waiting[i] && i >= (int)s->top) { CHECK("a note above the top", i, 0); break; }
        if (!s->waiting[i] && i < (int)s->first_free) { CHECK("a free place before the first", i, 0); break; }
    }
    CHECK("places in use", used > SH_QUEUE && used <= SH_NOTES, true);

    // More names than there is room for: the newest survive, and the one in use.
    uint64_t service = sh_identity(s, 20, 0xb03);
    for (uint32_t i = 1; i <= 100000; i++) {
        sh_set_identity(s, 20, 0x100000 + i, i);
        if (i % 1000 == 0) sh_identity(s, 20, 0xb03);
    }
    CHECK("the newest name", sh_identity(s, 20, 0x100000 + 100000), 100000);
    CHECK("a name in use", sh_identity(s, 20, 0xb03), service);
    CHECK("which is launchd's to give", service, sh_identity(s, 10, 0x703));

    pthread_t threads[4];
    int who[4] = { 11, 12, 13, 14 };
    for (int i = 0; i < 4; i++) pthread_create(&threads[i], NULL, traffic, &who[i]);
    for (int i = 0; i < 4; i++) pthread_join(threads[i], NULL);

    // A process that ends while it holds the lock must not stop the others for good.
    s->lock = 1;
    sh_enter(s, 40);
    CHECK("after a lost lock", sh_is_family(s, 40), true);

    printf("shared bookkeeping: %s\n", failures ? "FAILED" : "ok");
    return failures != 0;
}
