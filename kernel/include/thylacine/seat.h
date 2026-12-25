// Trusted graphical seat ABI. Authority is boot-stamped, never a caller-supplied
// role or CAP_HW_CREATE. All state is serialized by g_proc_table_lock.
#ifndef THYLACINE_SEAT_H
#define THYLACINE_SEAT_H
#include <thylacine/types.h>
struct Proc;
struct poll_waiter;
#define SEAT_FRAME_MAX 512u
#define SEAT_NORMAL 0u
#define SEAT_QUIESCING 1u
#define SEAT_EXCLUSIVE 2u
#define SEAT_RESTORING 3u
#define SEAT_FAILED 4u
#define SEAT_STATUS 1u
#define SEAT_INPUT 2u
#define SEAT_ACK 3u
#define SEAT_FRAME 4u
#define SEAT_KEY 5u
#define SEAT_RESTORED 6u
#define SEAT_FAIL 7u
#define SEAT_QUERY 8u
#define SEAT_VISIBLE 9u
#define SEAT_MASK 10u
#define SEAT_GRANT 11u
#define SEAT_CLIENT 12u
// The service renews a takeover's deadline while its GPU engine is alive and still
// retiring work ahead of the trusted paint: a backlog delays the SAK, it does not
// fail it. QUIESCING only, never past SEAT_QUIESCE_LIMIT_NS from the chord.
#define SEAT_RENEW 13u
#define SEAT_QUIESCE_NS 5000000000ull
// The backend abandons a GPU chain outstanding 30 s; one more window covers a
// takeover that starts over just before that.
#define SEAT_QUIESCE_LIMIT_NS 35000000000ull
// SEAT_QUERY's reply carries the console episode's medium in `code`. Every other
// reply that carries a status carries the mask length there.
#define SEAT_MEDIUM_NONE 0u
#define SEAT_MEDIUM_SERIAL 1u
#define SEAT_MEDIUM_GRAPHICAL 2u
_Static_assert(SEAT_MEDIUM_NONE == 0u && SEAT_MEDIUM_SERIAL == 1u && SEAT_MEDIUM_GRAPHICAL == 2u,
               "the medium values are ABI: Rust endpoint.rs pins the same three");
// The reserved attention gesture, in evdev key codes: either Control, either
// Alt, and one of the keys below. Two final keys because Delete is absent
// from compact and laptop keyboards; both are scanned here, below every
// compositor, so neither can be intercepted or synthesized by a client.
#define SEAT_KEY_LEFTCTRL   29u
#define SEAT_KEY_RIGHTCTRL  97u
#define SEAT_KEY_LEFTALT    56u
#define SEAT_KEY_RIGHTALT  100u
#define SEAT_KEY_DELETE    111u
#define SEAT_KEY_F10        68u
// Fixed byte envelope. The kernel snapshots input before taking its lock and
// copies output after release. No userspace pointers are stored in seat state.
struct seat_message {
    u64 generation;
    u64 sequence;
    u32 phase;
    u32 length;
    u32 code;
    u32 value;
    u8 data[SEAT_FRAME_MAX];
};
_Static_assert(sizeof(struct seat_message) == 544, "seat ABI");
// Volatile stores also prevent secret scrubbing from being optimized away.
static inline void seat_zero(void *dst, u64 n) {
    volatile u8 *p = (volatile u8 *)dst;
    for (u64 i = 0; i < n; i++) p[i] = 0;
}
static inline void seat_copy(void *dst, const void *src, u64 n) {
    volatile u8 *d = (volatile u8 *)dst;
    const u8 *s = (const u8 *)src;
    for (u64 i = 0; i < n; i++) d[i] = s[i];
}
int proc_set_seat_service(struct Proc *p);
int proc_set_seat_client(struct Proc *p);
bool proc_is_seat_service(struct Proc *p);
// The one server that offers shares it did not make is the seat's compositor: it
// hands a client the host object that the seat service, which holds the device,
// shared for it. The service's stripes when `server` is that compositor's, else 0.
u64 proc_seat_relayed_stripes(u64 server);
bool proc_is_seat_manager(struct Proc *p);
void proc_mark_seat_manager(struct Proc *p);
int proc_seat_op(struct Proc *p, u32 op, struct seat_message *msg);
// The poll of /dev/seat, for the service alone (POLLNVAL to anyone else): POLLIN
// while SEAT_STATUS or SEAT_CLIENT would tell it something it has not been told,
// the phase's deadline included, which only those calls apply.
short proc_seat_poll(struct Proc *p, short events, struct poll_waiter *pw);
#endif
