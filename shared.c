// SPDX-License-Identifier: GPL-3.0-or-later
#include "shared.h"

#include <stdlib.h>
#include <string.h>
#include <time.h>

// The lock works between processes. One that is ended or paused while it holds it
// must not stop the others for good: if nobody has had a turn for two seconds, the
// lock is taken over. Waiting long is no reason, as long as the turns go on.
static void take(sh_state *s) {
    uint32_t seen = __atomic_load_n(&s->turn, __ATOMIC_RELAXED);
    struct timespec since, now;
    clock_gettime(CLOCK_MONOTONIC, &since);
    for (unsigned spins = 0;; spins++) {
        uint32_t open = 0;
        if (__atomic_compare_exchange_n(&s->lock, &open, 1, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) break;
        if (spins < 100) continue;
        nanosleep(&(struct timespec){ 0, 20000 }, NULL);
        clock_gettime(CLOCK_MONOTONIC, &now);
        uint32_t turn = __atomic_load_n(&s->turn, __ATOMIC_RELAXED);
        if (turn != seen) {
            seen = turn;
            since = now;
        } else if (now.tv_sec - since.tv_sec > 2 &&
                   __atomic_compare_exchange_n(&s->turn, &seen, seen + 1, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
            return; // only one of those waiting gets here
        }
    }
    __atomic_add_fetch(&s->turn, 1, __ATOMIC_RELAXED);
}
static void release(sh_state *s) { __atomic_store_n(&s->lock, 0, __ATOMIC_RELEASE); }

void sh_enter(sh_state *s, int me) {
    take(s);
    for (int i = 0; i < SH_FAMILY; i++) {
        if (s->family[i] == me) break;
        if (s->family[i]) continue;
        s->family[i] = me;
        break;
    }
    release(s);
}

void sh_set_token(sh_state *s, int me, const uint32_t token[8]) {
    take(s);
    for (int i = 0; i < SH_FAMILY; i++)
        if (me && s->family[i] == me) memcpy(s->token[i], token, sizeof s->token[i]);
    release(s);
}

bool sh_token(sh_state *s, int real, uint32_t token[8]) {
    bool known = false;
    take(s);
    for (int i = 0; i < SH_FAMILY && !known; i++) {
        if (!real || s->family[i] != real || !s->token[i][5]) continue;
        memcpy(token, s->token[i], sizeof s->token[i]);
        known = true;
    }
    release(s);
    return known;
}

bool sh_is_family(const sh_state *s, int real) {
    for (int i = 0; i < SH_FAMILY; i++)
        if (real && s->family[i] == real) return true;
    return false;
}

// ---- Names of ports.
static uint64_t key_of(int me, uint32_t name) { return (uint64_t)(uint32_t)me << 32 | name; }

static sh_name *set_of(sh_state *s, uint64_t key) {
    uint64_t mixed = key * 0x9E3779B97F4A7C15ull;
    return s->names[(mixed >> 40) % SH_SETS];
}

static sh_name *find(sh_state *s, uint64_t key) {
    sh_name *set = set_of(s, key);
    for (int i = 0; i < SH_WAYS; i++)
        if (set[i].key == key) return &set[i];
    return NULL;
}

static void put(sh_state *s, uint64_t key, uint64_t identity, bool once) {
    sh_name *known = find(s, key), *set = set_of(s, key);
    if (identity == key && !once) { // its own name says it all
        if (known) known->key = 0;
        return;
    }
    if (!known) {
        known = &set[0];
        for (int i = 0; i < SH_WAYS; i++) {
            if (!set[i].key) { known = &set[i]; break; }
            if ((int32_t)(set[i].age - known->age) < 0) known = &set[i]; // full: the one unused for longest goes
        }
    }
    *known = (sh_name){ key, identity, once, ++s->age };
}

// `spend`: a right for one message is gone once it has been used.
static uint64_t identity(sh_state *s, uint64_t key, bool spend) {
    sh_name *known = find(s, key);
    if (!known) return key;
    uint64_t found = known->identity;
    known->age = ++s->age; // in use, so it stays
    if (spend && known->once) known->key = 0;
    return found;
}

uint64_t sh_identity(sh_state *s, int me, uint32_t name) {
    take(s);
    uint64_t found = identity(s, key_of(me, name), false);
    release(s);
    return found;
}

void sh_set_identity(sh_state *s, int me, uint32_t name, uint64_t value) {
    take(s);
    put(s, key_of(me, name), value, false);
    release(s);
}

bool sh_knows(sh_state *s, int me, uint32_t name) {
    take(s);
    bool known = find(s, key_of(me, name)) != NULL;
    release(s);
    return known;
}

// ---- Messages.
// iOS may let two threads through in another order than they were noted in. When both send
// the same kind of message to one port, each note is then taken for the other's, and each
// answer is noted for the thread that did not ask. Here is which ports that may be true of.
static void may_be_swapped(sh_state *s, uint64_t one, uint64_t other) {
    if (!one || !other || one == other) return;
    for (int i = 0; i < SH_PAIRS; i++)
        if ((s->pairs[i].one == one && s->pairs[i].other == other) ||
            (s->pairs[i].one == other && s->pairs[i].other == one)) return;
    uint32_t at = s->next_pair++ % SH_PAIRS;
    s->pairs[at].one = one;
    s->pairs[at].other = other;
}

// The note of a message that was received on `port`: the one sent first.
static int note_for(const sh_state *s, uint64_t port, const sh_message *m) {
    int at = -1, near = -1; // near: all but the size, which iOS may change on the way
    for (int k = 0; k < (int)s->top; k++) {
        if (s->waiting[k] != port || s->notes[k].id != m->id || (m->real && s->notes[k].real != m->real)) continue;
        int *best = s->notes[k].size == m->size ? &at : &near;
        if (*best < 0 || (int32_t)(s->notes[k].order - s->notes[*best].order) < 0) *best = k;
    }
    return at < 0 ? near : at;
}

static void drop(sh_state *s, uint32_t at) {
    s->waiting[at] = 0;
    if (at < s->first_free) s->first_free = at;
    while (s->top && !s->waiting[s->top - 1]) s->top--;
}

static int by_age(const void *a, const void *b) {
    const uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
    return x < y ? -1 : x > y;
}

// All places are taken. Messages for iOS's own services are never seen to arrive and keep
// theirs: a program that writes to iOS's log does so thousands of times. Of the port most
// notes are for, those go that are too old to be waiting still. The others stay: one of
// them may be a message to a program that has not come to look for a while.
static void make_room(sh_state *s) {
    static uint32_t ages[SH_NOTES]; // too much for a guest's stack; only used with the lock held
    static uint16_t crowd[1024];
    memset(crowd, 0, sizeof crowd);
    uint32_t most = 0, lead = 0, count = 0;
    uint64_t port = 0;
#define CROWD(p) (uint32_t)(((p) * 0x9E3779B97F4A7C15ull) >> 54)
    for (uint32_t k = 0; k < s->top; k++)
        if (s->waiting[k] && ++crowd[CROWD(s->waiting[k])] > crowd[most]) most = CROWD(s->waiting[k]);
    for (uint32_t k = 0; k < s->top; k++) { // ports that share a place in `crowd`: the one with the majority
        if (!s->waiting[k] || CROWD(s->waiting[k]) != most) continue;
        if (!lead) port = s->waiting[k];
        if (s->waiting[k] == port) lead++; else lead--;
    }
#undef CROWD
    for (uint32_t k = 0; k < s->top; k++)
        if (s->waiting[k] == port) ages[count++] = s->sent - s->notes[k].order;
    if (!count) return;
    qsort(ages, count, sizeof ages[0], by_age);
    const uint32_t limit = count > SH_QUEUE ? ages[SH_QUEUE] : ages[count - 1]; // from this age on
    for (uint32_t k = s->top; k-- > 0;)
        if (s->waiting[k] == port && s->sent - s->notes[k].order >= limit) drop(s, k);
}

int sh_send(sh_state *s, int me, int pid, const sh_message *m) {
    take(s);
    uint32_t at = s->first_free;
    while (at < SH_NOTES && s->waiting[at]) at++;
    if (at == SH_NOTES) {
        make_room(s);
        for (at = s->first_free; at < SH_NOTES - 1 && s->waiting[at];) at++;
    }
    s->first_free = at + 1;
    if (at >= s->top) s->top = at + 1;
    sh_note *n = &s->notes[at];
    uint64_t port = identity(s, key_of(me, m->to), true);
    n->reply = m->reply ? identity(s, key_of(me, m->reply), m->reply_once) : 0;
    n->id = m->id;
    n->size = m->size;
    n->pid = pid;
    n->real = me;
    n->count = m->count < SH_PORTS ? m->count : SH_PORTS;
    for (uint32_t i = 0; i < n->count; i++) n->carried[i] = m->ports[i] ? identity(s, key_of(me, m->ports[i]), false) : 0;
    n->order = s->sent++;
    s->waiting[at] = port;
    release(s);
    return (int)at;
}

void sh_forget(sh_state *s, int note) {
    if (note < 0) return;
    take(s);
    drop(s, (uint32_t)note);
    release(s);
}

int sh_receive(sh_state *s, int me, const sh_message *m) {
    int pid = 0;
    take(s);
    uint64_t port = identity(s, key_of(me, m->to), false);
    int at = note_for(s, port, m);
    for (int i = 0; at < 0 && m->real && i < SH_PAIRS; i++) {
        if (s->pairs[i].one == port) at = note_for(s, s->pairs[i].other, m);
        else if (s->pairs[i].other == port) at = note_for(s, s->pairs[i].one, m);
    }
    if (at >= 0) {
        sh_note *found = &s->notes[at];
        pid = found->pid;
        drop(s, (uint32_t)at);
        for (int k = 0; found->reply && k < (int)s->top; k++)
            if (s->waiting[k] == port && s->notes[k].id == m->id) may_be_swapped(s, found->reply, s->notes[k].reply);
        if (m->reply && found->reply) put(s, key_of(me, m->reply), found->reply, m->reply_once);
        for (uint32_t i = 0; i < m->count && i < found->count; i++)
            if (m->ports[i] && found->carried[i]) put(s, key_of(me, m->ports[i]), found->carried[i], false);
    }
    release(s);
    return pid;
}

// ---- Programs.
sh_member *sh_member_with(sh_state *s, int pid) {
    int count = __atomic_load_n(&s->members, __ATOMIC_ACQUIRE);
    for (int i = 0; i < count && i < SH_MEMBERS; i++)
        if (s->member[i].pid == pid) return &s->member[i];
    return NULL;
}

// The caller fills it in before launchd or anyone else hears of the number.
sh_member *sh_add_member(sh_state *s, int pid) {
    take(s);
    sh_member *m = s->members < SH_MEMBERS ? &s->member[s->members] : NULL;
    if (m) {
        memset(m, 0, sizeof *m);
        m->pid = pid;
        __atomic_store_n(&s->members, s->members + 1, __ATOMIC_RELEASE);
    }
    release(s);
    return m;
}
