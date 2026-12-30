// SPDX-License-Identifier: GPL-3.0-or-later
// What Brew and its helpers know together. It lies in memory all of them map, so
// it holds no pointers. Guest programs run in several of Brew's processes, but
// launchd must see one system: one set of process numbers, users and senders.
#pragma once
#include <stdbool.h>
#include <stdint.h>

#define SH_NOTES    16384
#define SH_QUEUE    1024 // iOS lets no more messages than this wait at a port
#define SH_SETS     2048 // names of ports, in sets of eight
#define SH_WAYS     8
#define SH_PORTS    8    // ports one message is followed with
#define SH_FAMILY   16
#define SH_MEMBERS  40
#define SH_STAND_INS 2000
#define SH_PERSONAS 16
#define SH_SIGNATURE 131072 // SpringBoard alone has 514 permissions, 99600 bytes with the rest
#define SH_PAIRS    64

#pragma pack(push, 4)
typedef struct { // struct kpersona_info, xnu's bsd/sys/persona.h
    uint32_t version, id;
    int32_t type;
    uint32_t group, group_count, groups[16], member;
    char name[256];
    uint32_t uid; // only from version 2 on
} persona_info;
#pragma pack(pop)
_Static_assert(sizeof(persona_info) == 348, "persona layout");

typedef struct {
    uint64_t reply, carried[SH_PORTS];
    uint32_t id, size, count, order; // order: which was sent first
    int32_t pid, real; // the guest, and the process of Brew's it is in
} sh_note;

typedef struct { uint64_t key, identity; uint32_t once, age; } sh_name;

typedef struct { // a guest program, whichever process it runs in
    int32_t pid, real, number, finished, exit_code;
    uint32_t uid, persona, persona_type, signature_size;
    char path[256];
    uint8_t signature[SH_SIGNATURE];
} sh_member;

typedef struct {
    uint32_t lock, turn, age; // turn: how often the lock was taken
    int32_t family[SH_FAMILY]; // iOS's numbers of Brew's own processes
    uint32_t token[SH_FAMILY][8]; // and how iOS stamps their messages; all 0 until known
    uint32_t first_free, top, sent; // notes from `top` on are free, and none is before first_free
    uint64_t waiting[SH_NOTES]; // the port of each note in use, 0 if free: quick to search
    sh_note notes[SH_NOTES];
    sh_name names[SH_SETS][SH_WAYS];
    struct { uint64_t one, other; } pairs[SH_PAIRS]; // ports whose answers may be noted for each other
    uint32_t next_pair;
    int32_t members, checked_in;
    char wanted[64]; // the service whose check-in counts; empty: anyone's
    sh_member member[SH_MEMBERS];
    int32_t stand_ins;
    int32_t stand_in_state[SH_STAND_INS];
    char stand_in_names[SH_STAND_INS][64];
    persona_info personas[SH_PERSONAS];
} sh_state;

// What a message says about itself, with port names as this process has them.
typedef struct {
    uint32_t to, reply; // to: where it is sent, or was received
    bool reply_once;    // the reply right is for one message only
    uint32_t id, size, count, ports[SH_PORTS];
    int32_t real;       // when received: the process that sent it, as iOS says; 0 if unknown
} sh_message;

void sh_enter(sh_state *s, int me); // joins the family
void sh_set_token(sh_state *s, int me, const uint32_t token[8]);
bool sh_token(sh_state *s, int real, uint32_t token[8]); // false if it is not known
bool sh_is_family(const sh_state *s, int real);

// Before a send by guest `pid`. Returns the note, for sh_forget should it fail.
int sh_send(sh_state *s, int me, int pid, const sh_message *m);
void sh_forget(sh_state *s, int note);
// After a receive: the guest that sent it, or 0. The ports in it are the
// sender's from then on, whatever they are called here.
int sh_receive(sh_state *s, int me, const sh_message *m);

// A port has another name in each process. Its identity is the first one known.
uint64_t sh_identity(sh_state *s, int me, uint32_t name);
void sh_set_identity(sh_state *s, int me, uint32_t name, uint64_t identity);
bool sh_knows(sh_state *s, int me, uint32_t name); // from a message, that is

sh_member *sh_member_with(sh_state *s, int pid);
sh_member *sh_add_member(sh_state *s, int pid);
