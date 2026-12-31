# How confined processes talk: hyphae, waterholes, and handing them over

Status: RATIFIED by the operator on 2026-12-22, in seventeen votes (section 1). Sections 4 to
10 are built, and of section 11 the native library and Pouch. WebKit's part is written, and
nothing builds it before WebCore is ported (B-5).
Owner: leda. Work item: Boosty B-4 (`docs/browser-status.md`), handoff 067.
Base: `main` at `b21eef8f1`, 2026-12-22.

Boosty is WebKit split into confined processes. They must send each other
messages, share memory, and hand each other further channels. No ordinary
Thylacine program can do the last two today. This document designs one small
mechanism for all three, for any program and not only the browser.

## 1. Decisions

Voted by the operator on 2026-12-22:

| # | Question | Decision |
|---|---|---|
| 1 | O-3: generalise Weft's sharing, or build Mycelium | The **first piece of Mycelium**: channels, memory objects and one way to hand them over. Weft is not touched. Naming, and moving existing services over, come later |
| 2 | How a handle travels | It is **offered** on a channel, then **claimed** by the receiver. The number that names the offer travels in an ordinary message |
| 3 | I-4 and ARCH section 18 | A handle crosses between processes **only at birth, or by offer and claim**. No call can put a handle into another process. 9P stays the way to publish a service |
| 4 | A second user in this arc | A **confined image decoder**: `view`'s decoding, with only its input and one channel |
| 5 | System calls | Four, one number each, and one flag on `SYS_BURROW_MAP_FILE` |
| 13 | Hyphae sent into each other | Allowed. They cannot leak, because an offer ends with its maker (6.2). The first version refused them |
| 6, 11 | The text of I-4 | As written in section 7, as one invariant. Vote 11 corrected the first text after review |
| 7 | How a confined child gets an empty namespace | It is **born** with it: a new tail on the spawn record |
| 8 | Names | A channel is a **hypha** and a memory object is a **waterhole**, in the kernel and the architecture. In the library they are `Channel` and `Memory` |
| 9, 11 | When an unclaimed offer ends | When it is claimed or dropped, when the process that made it closes its end or exits, or when the receiving end closes (6.1) |
| 10, 12 | The interim limit | A process pays in full for what it holds, up to 128 MiB or its own page budget, whichever is less (section 9) |
| 14 | What a child without a root may not do | Run code from a file, start child processes, print on the system console. Threads inside it still work (10.2) |
| 15 | Such a child when its parent ends | It is killed (10.2) |
| 16 | `gallery` | Uses the same confined decoder as `view` (10.1) |
| 17 | "Do not wait" on a hypha's end | Belongs to each handle, not to the open file (section 4) |
| 18 | Sessions with a file server | Refused to a child without a root (10.2) |
| 19 | What a Loom ring takes | Only files of a 9P server, for every program (LOOM.md 8.2a) |
| 20 | `SCM_RIGHTS` in Pouch | Left out (section 11) |
| 21 | A file as the starting point of an open | `ENOTDIR`, for every program (section 10) |
| 22 | `SYS_PIPE` without memory | `ENOMEM`, for every program. Pouch answers `ENFILE`, as Linux does |
| 23 | A terminal in a child without a root | It may read and write it, not control it (10.2) |

Voted on 2026-12-31 (`dec-2026-12-31-confined-root-and-union-mount`): a child can be started with a root
and confined all the same (section 10), and a union is mounted whole (ARCH 9.5).

A hypha is one thread of a mycelium, and connects two ends. A waterhole is where
different animals share the same water. "Channel" was already taken several times over
here: an open 9P file, a pane's channel, a kill channel. The plural is hyphae.

## 2. The shape

**A hypha** is a pair of open files, its two ends. Each end can be read and
written. Message boundaries are kept, and each end learns when the other is
gone. It has no name anywhere: whoever holds an end can use it, nobody else can
find it.

**A waterhole** is an open file that is a block of memory. Its size is set
once and never changes. It can never be executed. Whether a holder may write is
a right of the handle, so one process can hold it read-write and another
read-only.

**Offer and claim** move them. The sender offers up to 256 open files on its end
of a hypha and gets one number for the group. It puts the number in a message.
The receiver claims the number from its own end, saying what it is willing to
accept, and gets the files. If anything is not as the receiver said, the claim
fails and nothing has changed.

Because all of these are open files (Spoors), everything that works on open files
works on them: `read`, `write`, `poll`, `close`, `dup`, close-on-exec, and passing
them to a child at spawn. ARCH 10.1 already says shared memory is a file backed by
anonymous memory; this builds it.

### Which one to use

- If others should be able to **find** it, serve it over 9P under a name.
- If two parties are **already connected**, use a hypha.

This keeps 9P the one way to publish something. Mycelium's later pieces put a
hypha under a name; nothing here has to be undone for that.

## 3. Why this shape

### 3.1 The heritage

Plan 9's `pipe` is two-way and keeps write boundaries, and a read ends at the end
of a write [pipe(2)]. Our `SYS_PIPE` is one-way with no boundaries, so the hypha
is closer to the original than what we have.

Plan 9 passes open files through `/srv`: one process posts a descriptor under a
name, another opens the name [srv(3)]. That is offer and claim, with a global name
in place of a private number. It has two properties we do not want: the opener
gets the poster's own access mode, so rights cannot be narrowed, and the name is
visible to everyone who can see `/srv`.

### 3.2 Current systems

| System | What it does | What we take | What we avoid |
|---|---|---|---|
| Fuchsia (Zircon) | Messages carry up to 64 handles; rights live on the handle; memory is a VMO | Rights on the handle, fixed size by default | A full queue raises an exception in the *writer*, which its documentation does not expect the program to handle |
| Mach | Port rights inside messages | Nothing directly; it refuses loops when the message is sent, which 6.2 shows we need not | Unclear ownership after a failed send |
| Linux | `SCM_RIGHTS`, `memfd` | Nothing directly; Pouch presents this shape to ported code | A garbage collector for sockets sent into each other; descriptors silently dropped; descriptors nobody asked for |
| seL4 | Nothing is queued; the receiver names where a capability lands | The receiver decides | Partial delivery without an error |
| Genode | The client pays for memory the server allocates | The payer is explicit | Destroying memory under the process that mapped it |

### 3.3 Why the receiver claims

Linux added `SO_PASSRIGHTS` because a process could be sent a descriptor it did not
want, and closing it could block. It also closes descriptors that do not
fit the receiver's buffer and only sets a flag. Neither can happen when the receiver
asks.

It also keeps a hypha an ordinary file. Handles inside messages need their own
send and receive calls, which `cat`, a language runtime or a 9P library would not
use.

The price is two more system calls for each message that hands something over, and
one new state: a message has arrived but its claim fails. The receiver handles it
as it would any bad message, and drops the offer.

### 3.4 Why not Weft's gate

Weft shares memory between a driver and its client for a network flow. Opening
its gate to every program was the earlier leaning. Three things speak against it:

- It carries memory only. A hypha's end would need a second mechanism, and that
  second mechanism would carry memory too.
- Its gate is there because its table has 64 slots for the whole machine
  (audit finding Weft-7 F1). An offer lives in the hypha it was made on, so there is
  no table for anyone to fill, and no gate is needed.
- It is audited network code with a model of its own. Leaving it alone costs
  nothing.

On 2026-06-20 the operator rejected handing a Burrow handle to a Weft client
(`docs/NET-THROUGHPUT.md`, "grant is the share"). That stands. A flow's ring must die
with the flow, and a handle would outlive it. A waterhole is the opposite case:
data that one process gives another, with no flow to outlive.

## 4. The hypha

`SYS_HYPHA(flags, queue_bytes)` returns two ends, as `SYS_PIPE` does.

| Property | Rule |
|---|---|
| Largest message | 32 KiB, or half the queue when the queue is smaller than 64 KiB. `fstat` reports it as the block size. A longer write fails with `EMSGSIZE` and sends nothing |
| Queue | Fixed at creation, for each direction: 4 KiB to 256 KiB, 64 KiB if 0 is asked. All its memory exists from the start, so the queue itself never runs out. It comes out of the memory pool for programs, not out of what the kernel keeps for itself |
| Write | The whole message or nothing. A full queue blocks, or answers `EAGAIN` through a handle that does not wait. A message over 4 KiB passes through a kernel buffer, as for every read and write: 512 KiB in use at once are counted to each process, and what is over that comes out of the memory pool. If neither has room, the call fails with `ENOMEM` and nothing is sent |
| Read | At most one message. If the buffer is smaller, the next read continues with the rest: nothing is cut off and two messages are never joined. Without a kernel buffer the read fails with `ENOMEM` and takes nothing: other files answer with a short read there, which a reader would take for the end of a message. `fstat`'s length is what is left of the first message, so a reader can size its buffer |
| Empty message | Not sent; the write returns 0. A read of 0 bytes therefore always means the other end is gone |
| Other end closed | The reader first gets every message already sent, then 0. A writer gets `EPIPE` and the `pipe` note, as on a pipe |
| Closing | An end closes when the last handle to it does, in whatever process, and at once: a call another thread has in it ends with `EBADF`, and the queue the end read from is freed |
| Not waiting | `SYS_SET_NONBLOCK` on an end sets it for that **handle** only. A duplicate and a `fork`'s child start with a copy; a handle that comes from a spawn or a claim starts waiting. Every other file keeps the Unix rule, where all who share an open file share the flag |
| Poll | Readable: a message or the end. Writable: the largest message would fit, or the other end is closed, which a write then says at once. Hang-up: the other end is closed |
| Death | A process that dies closes its ends. A blocked call in a dying process returns (I-9), and a caught note ends a wait as it does on a pipe |
| Identity | None. An end can be handed on, so the kernel does not say who is at the other side. Whoever made the hypha knows what it is for |

Two processes that both block in a write and never read will wait for each other.
No limit avoids that. Code that sends in both directions uses handles that do not
wait, as WebKit does.

The flag differs from Unix because the holders differ. After a claim, the process that
offered an end can still hold it too (section 6). With one flag for the open file it could
turn the flag off, and the claimer's next read would wait for ever (vote 17).

The missing identity is intended. The chrome makes a hypha for one tab and gives
one end to the network process, saying which tab it is. From then on the hypha
is the identity, as with seL4's badges. A program that needs the kernel to say who
is connecting uses a `/srv` service, which does that and forbids handing the
connection on for the same reason (section 12 names the one gap in that).

### 4.1 Signals and semaphores

There is no semaphore object. A signal is a one-byte message on a small hypha:

- Signals sent before anyone waits are kept and counted, as with `eventfd`.
- If the queue is full, hundreds of signals are waiting (819 in the smallest one),
  and the sender may ignore `EAGAIN`.
- If the other side dies, the waiter wakes and reads 0. An `eventfd` cannot do that,
  and WebKit has an open note asking for it.

WebKit's `Semaphore` maps onto this: each side has an end, signals by writing and
waits by reading. The side that made the semaphore keeps both ends. It hands the other
one to each new client, and in some places it also signals its own waiting thread (a
stream's work queue and the audio proxy do), which only a write at the other end can do.
So the maker signals through both. The signal that nobody waits for stays in its queue
until that is full, and is then dropped. A waiter at the other side still sees the maker
die. For WebKit's `Event` and `Signal` the ends are split, so that a wait ends when the
signal is destroyed.

A count kept in shared memory was rejected for this use. Any holder can write any
value into it, so a compromised page could make the chrome miss a wake-up.

### 4.2 The shared futex

Waiting on a word in shared memory (`torpor`) is keyed by address space and address,
so two processes that map the same page cannot wake each other. This is a real bug
today for Linux programs that fork with shared memory (OPEN-BUGS, confirmed by
reading), and waterholes would give native programs the same trap.

It is fixed in the same stage as the waterhole. The key for a shared page becomes
the memory and the offset inside it, so two processes meet on a word wherever each has
mapped it. The memory is named by a number that is never used again. A sleeping waiter
holds nothing: if it held the memory itself, a process could close and unmap 128 MiB,
stop being counted for it, and keep it alive with one sleeping thread. Private memory
and copied pages keep today's key, and so does a Weft ring, which is in use before it
is shared: its key would change under a thread already asleep on it.

## 5. The waterhole

`SYS_WATERHOLE(size, flags)` returns a read-write file.

- **Size is set once**: at creation, or by the first truncate if created with 0.
  After that it cannot change, so a peer can never make memory disappear under a
  reader. At most 128 MiB, which is what one process may hold (section 9). The
  truncate is refused with `EBUSY` while another process holds the file too, because
  that process would then hold memory it was never counted for.
- **All pages exist from the start**, zeroed. A page that is missing would have to be
  found when the *receiver* touches it. A hostile sender could use up its own limit
  first, and the receiver would be the one to crash.
- **Mapping does all the work.** It counts the object, and builds the page tables for
  the whole range, before it returns. Creating and mapping can fail; touching cannot.
  Our other shared memory does not promise this: it charges whoever touches a page
  first, and can need a page table at that moment (`arch/arm64/fault.c`,
  `user_table_alloc`).
- **Its own Burrow type.** `ANON` is one contiguous block, rounded up to a power of two,
  so a 1920x1200 picture of 8.8 MiB would take 16. `ANON_SHARED` charges on touch. The new type has
  scattered pages, all present, and no payer record.
- **Never executable.** The device is not on the `may_back_exec` list, and mapping
  with X is refused (I-12).
- **Read-only is a right of the handle** (I-6). A handle without the write right
  cannot write the file, cannot map it writable, and cannot raise a mapping to
  writable later. A mapping stays as it was made, as every mapping of shared memory
  does today: `SYS_BURROW_PROTECT` refuses it, and it is unmapped whole. To change it,
  map again. The object has no name, so there is nothing to reopen.
- **Its page tables last as long as the mapping.** An unmap of a long range takes the
  entries out in pieces, ahead of the step that takes the range (ARCH 6.5), and leaves
  one in each table, which keeps the table. A page that is touched in between, or after
  an unmap that was refused, comes back into the table that is there. So a touch needs
  no memory even then.
- **Mapping** uses `SYS_BURROW_MAP_FILE` with a new flag, `BURROW_MAP_SHARED`. The flag
  is required for a waterhole and refused for every other file.
- `read` and `write` at an offset also work, for programs that do not want to map it.
  The plain calls use the file's cursor, which all holders share: moving it asks for no
  right, so a holder that may only read can choose where another's plain write lands.
  Programs that do not trust each other use offsets. `Memory` in the library has nothing else.
- It is data, not part of a program's image. Mapping one does not join the holders'
  debug authority and does not block elevation (I-39), as a Weft ring does not today.
- `fork` in a process that has one mapped is refused, as it is for a Weft ring today.
  Pouch has no `fork`, so this affects no ported program.

Read-only does not mean unchanging. A receiver with a read-only view can still see
the sender write. The rule for hostile peers is in section 8. A one-way "freeze" can
be added later without changing anything here.

## 6. Offer and claim

`SYS_OFFER` lists up to 256 handles, each with the rights to pass on, and returns a
number. The sender keeps its own handles.

`SYS_CLAIM` takes a group by its number, or drops it. 6.4 has both calls in full.

| Rule | Detail |
|---|---|
| Who may offer | A holder of the end, for handles that have `RIGHT_TRANSFER` |
| What may be offered | Only files whose device allows it. At first: hypha ends and waterholes. Every other device is refused by default |
| Who may claim | A holder of the **other** end. The number means nothing anywhere else, so it is no secret |
| Rights | Offered at most what the sender holds, claimed at most what was offered (I-6) |
| Accepting | For each file the receiver states the kinds, the largest size and the least rights it accepts. On a mismatch the claim fails, reports what is there, and nothing has changed |
| All or nothing | A group is claimed whole. Table slots and limits are reserved first; if one fails, nothing has moved |
| Dropping | Either side can drop an unclaimed offer: the sender if its message could not be sent, the receiver if it does not want it. Closing your end drops everything you offered on it |
| Once | A number is claimed once and never used again on that hypha. An end can have several holders, in one process or more; if two claim at once, one gets the group and the other an error |
| Limit | 1024 files unclaimed for each direction, and 65536 over all that one process has offered. Beyond either the offer fails with `EAGAIN`. Their size is bounded by what the sender may hold (section 9); the second number bounds the kernel's records of them, which are not counted: about 5 MiB at most |
| Order | An offer is claimable from the moment `SYS_OFFER` returns, so a number in a message is good unless the offer has ended |

**A claimed end can have other holders.** The sender keeps its own handles, and nothing tells
the receiver whether it closed them. Until it does, it can read messages that were meant for
the receiver, and send, offer and claim there. It cannot make the receiver's calls wait
(section 4). Whoever hands over an end is trusted with what passes through it, as is
whoever holds the other end. A receiver that does not want that makes the hypha itself and
offers one end of it.

### 6.1 When an offer ends

A waiting offer ends in exactly one of these ways:

- a holder of the other end claims it;
- either side drops it;
- the process that made it closes its last handle to its end, or exits;
- the receiving end closes for the last time.

So closing an end takes back whatever was offered on it and not yet claimed. Without that,
a chrome that closed its end to a bad tab would go on paying for offers it could no longer
reach. At exit, a process's offers end before its parent can see that it has exited, so a
parent that waits for a child never finds one still waiting.

Messages already sent stay readable, so a receiver can meet a message whose claim fails.
It has to handle a failed claim in any case. A sender keeps its end open until its offer
was taken. The usual way is to read that end until the other side answers or closes.

The other answer, letting offers outlive the sender, is friendlier: write and exit. It
was the first draft's choice, and it fails on the question of who pays. After the exit
no living process holds the memory. One process can keep a thousand receiving ends,
have short-lived children fill each and exit, and only the machine's own reserve would
stop it (corona's review). Two ways to pay for it were considered:

- **Count it on the sender's account**, and refuse new offers when the account is full.
  Accounts are shared. Today every login session shares one, so a single program could stop
  all others from offering anything. With an account for each session, a compromised tab
  could still do it to its own chrome.
- **Count it on the receiver.** It would be charged for something it did not ask for,
  which claiming exists to prevent.

Starting strict keeps the choice open. When accounts enforce limits (MM-2), offers can
be allowed to outlive their sender, and no program that waits will notice. The other
direction would break programs. Weft's shares already end with their owner.

### 6.2 Hyphae sent into each other

If end A waits inside hypha B, and an end of B waits inside A, nobody can claim
either. Linux keeps such loops alive and collects them with a garbage collector,
which has been exploited in the wild (CVE-2021-0920).

Here a loop is allowed and cannot last. Every waiting offer belongs to a living
process that holds its own end (6.1). When that process closes the end or exits, its
offers end, and whatever they held is released. Until then the process pays for them
and can drop them.

`specs/mycelium.tla` checks this: with that rule alone nothing is ever left behind, in
states where two processes have offered two hyphae into each other. The first version of
this design also refused loops when the offer was made: an end could wait in one
place only, a chain could not be longer than 8, and one lock guarded all of it. The
operator removed that (vote 13), because the model shows it adds nothing.

**It has to come back if offers may ever outlive their maker** (6.1, with MM-2). The same
model shows both halves: without either rule a loop leaks, and with the loop rule alone
nothing leaks but nobody living pays.

What the limit of 8 did protect was the kernel's stack (corona's review). Releasing an end
drops the offers waiting at it, and one of those can hold the last reference to another
end. A program can build such a chain as long as its limit allows. Therefore:

- Release works from a **list, never by recursion**: the offers are unhooked under the
  hypha's lock and released one by one outside it.
- The maker's **count, and later its account, stays until the last of those releases** has
  given its pages back. If another thread finishes the list, it holds its own reference.

### 6.3 Which devices may ever be allowed

A device may opt in only if **both** of these hold:

1. **Its last close never waits for another process.** Whoever drops the last reference
   runs the close, and that can be an innocent receiver.
2. **The open file reaches nothing but itself.** After it has crossed, it must not lead to
   anything the receiver could not otherwise reach, or outlive an authority it was
   opened under.

Hypha ends and waterholes pass both. A file served over 9P fails both. Closing one sends
a message to its server. A directory would let a confined receiver walk from it, outside
its own root (I-28), and a file opened under a legate would outlive the legate's scope in
another process (I-25). Moving the 9P close off the closing process would therefore not be
enough to admit them.

Letting another device opt in is a change to an audit-trigger surface.

### 6.4 The two calls

Both calls take the caller's own end. Offering is sending, so that handle needs the write
right; claiming is receiving, so it needs the read right.

`SYS_OFFER(end, files, count, flags)` returns the number, which is positive. `files` is an
array of `count` entries, 1 to 256:

| Field | Meaning |
|---|---|
| `fd` (32 bits) | A handle of the caller's, with `RIGHT_TRANSFER`. One file may be listed twice |
| `rights` (32 bits) | What the other side may have: no more than that handle has, and not nothing |

`flags` is 0. A number is used once on a hypha, whichever end made the offer.

`SYS_CLAIM(end, number, files, count, flags)` returns 0. `count` is the size of the group, which
the message said. `flags` may be close-on-exec for all of them. An entry says what the
receiver accepts, and is overwritten:

| Field | In | Out |
|---|---|---|
| `kinds` (32 bits) | The kinds accepted: hypha end, waterhole, or both | The kind it is |
| `rights` (32 bits) | The rights wanted | The rights offered |
| `size` (64 bits) | The largest size accepted | The size it is |
| `fd` (32 bits) | 0 | The new handle, or -1 |
| reserved (32 bits) | 0 | 0 |

- **The receiver gets the rights it asked for, exactly.** They are the least it accepts, so
  the claim fails if one of them was not offered. A receiver that will only read asks for
  read, and does not hold a write right it would have to think about.
- The size is what a holder is counted for (section 9): a waterhole's own, or the queue
  that an end reads from.
- **On a mismatch** the answer is `EINVAL`, and every entry says what is there, with an `fd`
  of -1. The offer still waits. A wrong `count` is `ERANGE`, and nothing is written.
- If the array cannot be written after the claim has succeeded, because another thread
  unmapped it in between, the new handles are closed and the answer is `EFAULT`. The group
  is gone. Only a program that does this to itself can see it.

**Dropping** is `SYS_CLAIM` with `CLAIM_DROP` alone in `flags`, no `files` and a `count` of 0. The
receiving side needs the read right on its end, as for a claim. The process that made the
offer names it on its own end and needs the write right; another holder of that end cannot.

| Error | From | When |
|---|---|---|
| `EBADF` | both | The end is no handle of a hypha end, or lacks the right; a listed `fd` is no handle |
| `EACCES` | offer | A listed handle lacks `RIGHT_TRANSFER`, or a right that is to be passed on |
| `EOPNOTSUPP` | offer | A listed file's device may not be offered |
| `EINVAL` | both | A bad count, flag, right or kind; a waterhole that has no size yet; a mismatch |
| `EPIPE` | offer | The other end is closed. No `pipe` note is sent: nobody writes by accident here |
| `EAGAIN` | offer | Too many files wait, in this direction or over all that the process offered |
| `ENOENT` | both | No such offer: it was claimed, dropped or has ended, or never was |
| `EMFILE`, `ENOMEM` | claim | No room in the handle table, or in what the process may hold. The offer still waits |
| `ENOMEM` | both | No memory for the kernel's own record |

## 7. The rule in the architecture

The new text of I-4 (vote 11), replacing "Handles transfer between processes only via 9P
sessions":

> A handle crosses between processes only (a) at birth, when spawn or fork gives it to a
> child, or (b) by offer and claim: a process offers it on a connection it holds, and a
> holder of the other end claims it. No call places a handle in another process's table.
> Only devices that opt in may be offered; hardware, Loom and account handles never are
> (I-5). A waiting offer holds exactly one reference, released exactly once: by a claim, by
> a drop, when the process that made it closes its end or exits, or when the receiving end
> closes. No set of waiting offers keeps itself alive.

Changes that follow:

- The same rule stood in VISION (its own I-4), NOVEL (angle 2, which called it
  "non-negotiable", and the Mycelium entry) and COMPARISON. They change with it.
- ARCH 18.1's "subordination invariant" becomes the rule in section 2: 9P publishes,
  hyphae connect parties that already met. 18.6 (a handle on a `Twrite`), never
  built, is replaced by offer and claim. The table in 18.2 says a waterhole is a
  Spoor; `KObj_Burrow` handles stay internal to the kernel.
- ARCH 6.5 and 11.3, "Tier 2" memory: the waterhole is what Tier 2 becomes.
- ARCH 10.1's "no separate IPC mechanism" is reworded to match.
- `specs/handles.tla`: `HandleTransferVia9P`, a direct copy with nothing in between, is
  replaced by offer, claim and drop with a waiting state.

## 8. A hostile peer

The content process is assumed to be compromised. What it can do through a hypha:

| Attempt | Result |
|---|---|
| Fill the queue | Its own writes stop. The queue belongs to this hypha alone, so no other tab is affected |
| Never read | The chrome's writes answer `EAGAIN`. The chrome decides when to give up on the tab |
| Send wrong lengths or nonsense | The kernel keeps message boundaries; the content is the receiver's to check, as today |
| Offer things nobody wants | They count against the sender until dropped. The receiver holds and pays for nothing it did not claim |
| Use up what the chrome may hold (section 9) | Only as far as the chrome claims, and WebKit's connection claims a message's files when a thread of the chrome receives the message (section 11). What the chrome keeps after that, a tab's pictures for example, is the chrome's to count (section 12) |
| Send faster than the chrome receives | The chrome stops reading that tab's queue at 16 MiB. A message that has begun is read to its end, so one tab can have 144 MiB there. Past 256 MiB for all tabs together the others wait too, and a tab that began a message and stopped is cut off (section 11) |
| Ask without end and never read the answers | The chrome stops reading that tab's queue when 16 MiB of answers wait for it. A few requests may bring many large answers, so past 64 MiB for the tabs that have read nothing for ten seconds the largest of them ends, and past 512 MiB for all together the one for which more than its own 16 MiB have waited for the longest time, in both cases until the rest is within the limit (section 11) |
| Send a message that is not allowed | The chrome's client is told, and the connection ends, also when it is the message's receiver who refuses it, or a reply's handler, or the function that gets the value of a promise on the thread that it names, and when a reply cannot be decoded. Nothing more is read then, and nothing after that message is received. When a receiver has refused it, what came before it and still waits for another thread goes as well |
| Offer something else than it says | The claim fails, because the receiver states kind, size and rights |
| Write to memory given read-only | Refused in every path: write, map, raising a mapping |
| Change shared memory after it was checked | **Possible.** A receiver copies what it is going to interpret before checking it, as WebKit's decoder does. Pixels that are only shown need no copy |
| Shrink memory being read | Impossible, the size is fixed |
| Keep a handle to an end it handed over | Possible, and the receiver cannot see it (section 6). It can read and send there. It cannot decide whether the receiver's calls wait |
| Move the cursor of shared memory | Possible for every holder. Calls with an offset do not use it |
| Hand over memory that faults when touched | Impossible: all pages exist, and mapping builds the page tables |
| Keep the chrome's memory for ever | It can keep what it was given until it exits or is killed. Killing it releases everything. One `kill` is enough for a process that was started with no root (10.2); another one can hold its end up at a file server that does not answer, until a second `kill` |
| Send hyphae into each other | Allowed and harmless: they end when the sender closes or exits, and count against it until then |
| Build a long chain of them, to exhaust the kernel's stack when it is released | Release works from a list (6.2) |
| Die halfway | The messages already sent are readable, then 0. A message is never half there. Offers not yet claimed have ended, and claiming one fails |

### Taking authority back

Closing an end stops the hypha at once in both directions: nothing more can be sent,
offered or claimed by the other side, and what this side had offered is withdrawn. It
does not take back what was already claimed.
Memory that a process has mapped stays mapped until it unmaps it or exits (I-7).
Tearing it away would crash an honest process that is reading it, which is Genode's
weakness here. To be sure, kill the process; the chrome is its parent and can. A content process
is started with no root, so the first `kill` ends it (10.2).

## 9. Who pays

The long-term model is `docs/SHARED-MEMORY-ACCOUNTING.md`: allocation (A) and retention
(R) are charged apart, on accounts. Accounts exist but only observe (MM-1); limits come
with MM-2. Until then a limit per process does the work (I-32).

**The rule: a process pays for the whole of an object for as long as it holds it. It
holds an object while it has a handle to it or an unclaimed offer of it.**

| Point | Detail |
|---|---|
| What counts | A waterhole: its size. An end of a hypha: the queue that end reads from. An open union directory: what it keeps open of each member for its listings (240 bytes a member, in whole pages) |
| How often | Once for each object and process, however many handles and offers it has |
| When | Before the memory is allocated, for a waterhole and for both ends of a hypha. Otherwise many threads could each allocate the limit and only then be refused |
| Limit | 128 MiB held by one process, or its own `page_budget` if that is smaller. The default budget is the whole memory pool, so ordinary programs see 128 MiB; without this rule a helper given 16 MiB could hold 128, and so could each of its children. Trusted system processes are exempt, as from the other limits |
| Where the count lives | On the process, beside its handle table. Not on the address space, because `exec` replaces that and keeps the handles |
| Offering | Costs nothing extra while the sender keeps its handle. If it closes the handle, the offer keeps the object counted |
| Claiming | The receiver is counted first, then the sender is released. If the receiver has no room the claim fails and nothing has moved |
| A child at birth | Is counted for what it is given. If that does not fit, the spawn fails. The files are in its table before anything can reach the child, so there is no moment when nobody is counted for them |
| Mapping | Counts the whole object against the shared-in limit, for each mapping: the process's page budget. Without it, a helper given 16 MiB could map, close and make again without end. The count is separate from the one for handles, because that limit also covers display surfaces: held handles must not be able to stop a program from showing its windows |
| Closing an end | Withdraws what the process offered on it (6.1), so nobody pays for an offer they can no longer take back |
| Exit | Everything the process holds or has offered is released |
| What keeps an object without a handle | Almost nothing. Its memory goes with its last handle or offer, not with its last reference, so a mount or a ring that still refers to the file holds no memory that nobody is counted for. A listing of a union directory in flight keeps the members until it ends, and its call is counted for them. An open that the kernel makes for itself, and that no table will name (a socket's files under `/net`, a program), keeps no members at all |

So every byte is counted against at least one living process at every moment: a holder,
an offerer, or one that has it mapped. There is no payer who can die and leave memory
behind, and no payer record. The creator is not special: once it has let go, it stops
paying and the holders go on.

A page budget of N pages therefore bounds four counts, each at N: what the process holds, what
it has mapped, the memory of its own address space, and what its system calls hold while they
sleep. The last is the kernel's side of a transfer longer than 4 KiB, once the 512 KiB that every
process has for that are in use, the arrays of a poll of more than 64 files, the arguments and the
program header of a spawn or an exec, the records of an offer or a claim of more than 8 files, and
what a path walk keeps for a symlink or for a union of more than 16 members, and what the members of a
union cost while it is opened or listed. It is counted by
itself because a process that has used up its memory must still be able to read, write and close.
Past it a call is refused as it is with the memory pool full: a message is not sent or received
(`ENOMEM`, and the queue is as it was), a file is read or written in smaller pieces.

`exec` adds a fifth while it lasts: the new image is built in an address space of its own, with the
same budget. A process builds one at a time, as on Linux; its other threads wait their turn. Until
2026-12-24 each thread could build one at once, asleep on a file server that never answers.

A child that means harm can use all five, so its parent has to reckon with five times the budget
it gave (four if it is confined, since it cannot `exec`), and 16 KiB of kernel stack for each thread
it allowed.

Some kernel memory is in none of these, under limits of its own. The 4096 handles of a
process (1024 for a Linux program) bound its pipes, 8 KiB each from the user pool, and the kernel's
record of a Loom ring, one or two pages: together at most 32 MiB. Each thread has a kernel stack of
16 KiB. A 9P session has its buffers and tables: ARCH 21.10 and 21.12 have those. A thread that waits
for a file server's answer, or for room to ask, adds nothing to them (ARCH 21.13). A ring's operations, held
back or under way, are made with the ring and counted with it. That count is on the address
space, so a ring kept across `exec` is no longer counted (an open bug; a confined child cannot
`exec`).

Four smaller things are held for a call and counted nowhere, because the threads, the children or
the ring already bound them: 2.5 KiB for each thread that walks several names on a file server at
once; up to 128 KiB for a thread in a poll of 1024 files that are all a file server's readiness
files; 510 bytes for each directory operation of a ring; and the arguments of a child that has not
taken them over yet, up to 64 KiB for each child.

The price is that shared memory is counted several times. Two processes that share one
4K picture of 32 MiB each pay 32. That is deliberate, and it is what R means in the accounting
document.

**What 128 MiB is enough for.** A 1280x800 picture is about 4 MiB. A 4K picture is just under
32 MiB, so a chrome can hold four of them. That is enough for B-5, which draws
without a screen. A 4K browser with several tabs needs MM-2, or a larger number here.

**With MM-2** the count moves from the process to its account: the same rule, with R in
place of the limit. The memory of a queue is `CLASS_META`. One function adds and one
removes, so nothing else changes. Programs are promised only this: "refused, and nothing
changed".

This follows corona's review of the first draft (2026-12-22), which found that charging
on touch would crash a receiver, that counting every handle made large objects
impossible to offer, and that a count on the address space is lost at `exec`. A second
review found the offer nobody could take back and the budget nobody counted. Each was
checked in the code.

## 10. A child that can name nothing

Vote 4 needs a process with only its input and a hypha, and the browser needs the
same. Today every child is born with a copy of its parent's namespace. `viv` works
around it by moving *itself* into a new root before it spawns.

The spawn record gets a new optional tail, `SPAWN_EXT_ROOT` (vote 7). It names a directory
the spawner holds open, or none.

- The child is born with that directory as its root. Mounts that cannot be reached
  from it are dropped, by the rule `SYS_CHROOT` already has (ARCH 9.6.10).
- With "none", the child has no root and every lookup by path fails. The callers of
  `territory_root_ref` that resolve a path already refused a missing root, but with
  four different answers (-1, `EINVAL`, `EBADF`, `EIO`); they are all `ENOENT` now.
- Either way it stands at "/". The spawner's working directory is a name in the
  spawner's tree and means nothing in another.
- With "none", there are five more things it may not do, and it ends with its parent
  (10.2).
- With a directory and `SPAWN_ROOT_CONFINED`, the child has that directory as its root and is
  confined all the same: the six rules of 10.2 hold for it from before its first instruction, for
  good. This is the birth for a program that needs a tree and nothing beside it. If the directory is
  a union, the child has the whole union. A child of "none" that takes a directory it was handed as
  its root comes under the same rules, but its table of mounts was empty when it did, and a union is
  looked up in the table of whoever walks it: such a child finds the first member alone.
- The program itself is looked up in the spawner's namespace, before the child exists.
- It needs no permission: the child can only end up with less than the spawner has. The kernel
  copies the handle and looks nothing up, so it asks for no search permission on the directory,
  and a mount on that directory stays a mount, for the child to cross.

A confined process can still reach what needs no name, and one with a root also what that root
holds. This is the list of what needs no name, made by reading every system call (audit rounds 1 to 3
each found something missing):

- **The files it was given**, as far as their rights go. To change a file's mode, group or
  times it needs the write right here, though a process that is not confined does not: that one could
  open the file by its name anyway, and to this one it was given for reading. It cannot get the same file again with
  more rights: only a directory can be the starting point of an open (vote 21), and it cannot give the
  file a name to open it by, neither by mounting it nor by a hard link in a directory it has (a Loom
  `LINK` asks for the write right on the file here, and not that of an `O_PATH` handle). `SYS_WEFT_MAP`, whose mapping can be read and
  written, asks for both rights here. Two kinds of handle give more than they seem to. A **directory** can become its
  root (`SYS_CHROOT` asks only for the read right), and then it creates, renames and removes
  there with the user's full authority: a directory given to such a child is that directory given
  whole. And a handle opened with **`O_PATH`** always has the write right, so the child can change that
  file's mode. Give it a file opened for reading instead.
- **What a file shares with everybody who holds it.** The child can read the path the file was
  opened by. It can move the shared cursor, and set "do not wait" on every file except a hypha,
  where that belongs to each holder (section 4). With the read right it can take a read lock, which
  keeps writers out. The lock belongs to the open file and not to the child: it goes when the last
  handle to that file is closed, so a parent that keeps its own handle keeps the lock after the child
  has gone. It can also have the file's server write everything to disk (`fsync`). To be safe from all of
  that, give it a waterhole with a copy, as `view` does.
- **A terminal it was given**, to read and to write, but not to control (10.2). `Command` hands on
  the parent's three standard files when nothing else is said, so say something else.
- **Things of its own**: threads, memory, hyphae, waterholes, pipes and Loom rings (which take
  only files of a 9P server, LOOM.md 8.2a), within its limits, and accounts below its own to divide them.
- **The capabilities it was given**, and one that was granted to it by name
  (`SYS_CAP_USE`).
- **A little about other processes.** `SYS_GETPPID` answers its parent's number, and
  `SYS_GETPGID` and `SYS_GETSID` answer for any number, so it can tell which exist. It can signal
  none of them, because `SYS_POSTNOTE` asks for the parent. `SYS_ACCOUNT` tells what its
  own account uses, which today is every login session's.
- **A process group or a session of its own.**
- **What it is and when it is**: its user and group numbers, the clock, and the notes that
  others send it.

`mycelium-probe` runs at every boot. It asks a confined child for eleven things, and a plain
one, which must reach them all: a path, a relative path, the environment, a program, a child, a second
thread, shared and private memory over its budget, the system console, a capability, and a
session with a file server. Neither may write or pass on the memory it was given for reading,
nor open a file again that it was given.

**What comes with a root.** The child keeps the mounts that can be reached from its root (ARCH 9.6.10),
and that rule goes by the device and not by the directory. So its table can hold mounts of the
spawner's that no path from its root leads to. Four things follow, and the spawner has to see to them:

- **A confined child with a root is given no other directory**, neither at birth nor by an offer later. From a
  directory on the same device a walk would cross those mounts. The root itself is named in the spawn
  record and is no handle of the child's.
- **What a mount covers in that tree is the child's to see.** It may unmount, as everybody may in a
  namespace of their own. Mount over empty directories only, or over what the child may read.
- **What it may create there is decided by the modes of the directories alone.** A root does not carry
  the rights of the handle it was made from.
- **What a name in that tree does, the child can do.** The rules of 10.2 are asked where a call is made. A tree with
  `/dev/pts` in it holds the control file of every terminal, which anybody may write, and one with `/proc` in it
  the control files of the user's processes. Give the child neither. A `/srv` in the tree is less: the child
  can open no service there that speaks 9P (10.2).

Plan 9 has this as `rfork(RFCNAMEG)`: the child starts with a clean name space, and
builds a new one by mounting an open file it was given. Fuchsia gives a new
process only the names its creator lists.

The alternative was that the child drops its own root as its first act. That needs no
kernel change and would be enough for a decoder we wrote. But the parent cannot be sure it
happened, and `docs/BROWSER-DESIGN.md` 8.3 promises confinement by construction and not
by the child's good behaviour.

### 10.1 The decoder

`view` used to open the picture, decode it, connect to Halcyon and place the result,
all in one process with the user's whole namespace. It is two now, and `gallery`, which
shows a picture on a surface of its own, uses the same second one (vote 16):

- **`view`** or **`gallery`** reads the picture, starts the decoder, checks what comes back,
  and shows it (`usr/view/src/confined.rs` is that half, for both). It looks at the first eight bytes, to tell a picture from a text for `cat`, and
  interprets nothing else.
- **`view-decode`** is born with no root, no capabilities, an empty environment and one
  thread. It holds the picture and one end of a hypha, and is told the most pixels it may
  decode. It sends one message, the size
  and the number of an offered waterhole with the pixels, or the reason why there are
  none. Then it reads its end, because its offer ends with it (6.1).

Four details that matter when a picture takes the decoder over:

- **It gets a copy of the picture and not the user's file.** `view` puts what it read into
  a waterhole and hands that over for reading. An open file of a 9P server would let
  the decoder send requests to that server. It also serves standard input alike.
- **The environment is part of what a child can read**, and `HALCYON_PLACE` holds the
  address of the pane. A child without a root still has it on its stack, so it has to be
  cleared.
- **Everything it says is checked.** The size must be one that `view` accepts, the claim
  states that size as the largest, and the waterhole must have exactly it. The pixels are
  copied out, because the decoder could still write them. A reason is
  cut to 200 bytes of printable ASCII before a terminal sees it.
- **It is ended, not asked to end.** `view` waits at most 20 seconds for the answer, and
  afterwards sends the decoder `kill` and reaps it. One `kill` is enough (10.2).

It is started with a page budget that covers the largest draw of a decoder within the pixel
limit: 144 MiB for `view`'s 3 Mi pixels, 432 for `gallery`'s 12. The commands and what they
print do not change, so `lantern` and the shell notice nothing. This is an amendment to
HALCYON 14.7 (I-47): the decode moves one process further from the user's files.

If `view` itself is killed during a decode, the decoder is killed with it (10.2).

### 10.2 What it may not do

Six rules hold for a child that is started confined: with no root, or with
`SPAWN_ROOT_CONFINED`. Votes 14, 15, 18 and 23 chose the
strict side of each: it can be loosened later without breaking a program, and the other
direction could not.

| Rule | Without it |
|---|---|
| It cannot run code from a file | See below |
| It cannot start child processes: `rfork` answers `EACCES`. `SYS_SPAWN_FULL_ARGV` looks its program up first, so without a root that is `ENOENT`, and `EACCES` for a program that is there in the child's root. The older spawn calls answer -1, as they do to everything | It could make copies of itself, each with a budget of its own, and signal them; ending it would not end them |
| It cannot print with `SYS_PUTS`, which answers `EACCES` | That call needs no handle and writes on the system console, which can be the user's terminal: escape sequences, or a false password prompt. The program that started the decoder checks its messages for that very reason |
| It cannot start a session with a file server: `SYS_ATTACH_9P` and `SYS_ATTACH_9P_SRV` answer `EACCES`, and so does an open of a service in `/srv` that speaks 9P | It could be that server itself, over two pipes. The kernel keeps what it has read from a server, up to 128 MiB for a session, for everybody who uses it, so no budget counts that; and the server decides which files may be kept |
| It cannot control a terminal: `SYS_TTY_ACQUIRE`, `SYS_TTY_SET_FG` and `SYS_TTY_CONT` answer `EACCES`, and a Linux program's `TCSETS` answers `EPERM` | It is in its parent's session, and gets the parent's terminal when nothing else is said. It could take the foreground from the shell, and set stopped jobs going |
| It is killed when its parent ends, by the rule that already ends a held child (`docs/DEBUG-FS-DESIGN.md`, "The orphan rule") | A decoder that a picture took over would stay, connected to nothing, with its memory and its share of the processor |

**Ended, it goes at once.** When a process exits, the kernel closes its files, and that can wait
for a file server: to write what was still buffered, or to give up a lock. Normally a first `kill`
lets that wait go on, and only a second one ends it (ARCH 7.9.1 part B). A confined child
could use this to stay, with a lock on a file it was given whose server has stopped
answering. So for such a child the first `kill`, and the end of its parent, end the wait too. What
was left to do goes to a kernel thread, so buffered bytes still arrive if the server is an honest
one, and a lock is still given up. Both may happen after `wait` has returned. An exit of its own stays
orderly, and there they happen before.

**When they begin.** The kernel marks the child confined before anything can reach it, and
nothing takes the mark off. A mark that the child set as its first act would come too late:
its parent could be killed in between, and the child would outlive it.

**Code from a file.** A file may be mapped as code, or run, when its device serves real files and no mount in
the caller's namespace marks it `noexec` (ARCH 6.5). A child without a root has no mounts,
so nothing marks anything for it; one with a root keeps the marks of the mounts it keeps, and could
take them off by unmounting. The decoder is handed exactly the file an attacker chose:
once taken over, it could map that picture as code and run it, though the user's
namespace may forbid it. A later mount or root would not help, because the child
makes those itself.

So a process confined this way is refused every file as code, for good, whatever it mounts or
makes its root later. The program it was given runs, and `CAP_JIT` still
means what it meant. A program that needs an interpreter or a loadable library does not start
confined, for the interpreter is a file that becomes code; give it a root and no confinement.

Unmounting still lifts a `noexec` mark for a process that is not confined. That is
documented (`territory.h`) and unchanged: there the mark is a default and not a lock.

### 10.3 The tail

`SPAWN_EXT_ROOT` is bit 4 of `ext_flags`. Its tail is 8 bytes, after the lower ones:

| Field | Meaning |
|---|---|
| `root_fd` (32 bits) | A directory of the spawner's, open for reading, or a handle opened to walk from (`O_PATH`); 0 with `SPAWN_ROOT_NONE`. The child's root is a new, unopened file for the same directory, because a 9P server refuses to walk from an opened one. If the directory is a union, it is the whole union |
| `root_flags` (32 bits) | `SPAWN_ROOT_NONE` (bit 0), `SPAWN_ROOT_CONFINED` (bit 1), or 0 |

All refusals come before a child exists:

| Error | When |
|---|---|
| `EBADF` | No such handle, no read right, or not a file |
| `ENOTDIR` | It is not a directory |
| `EINVAL` | A `root_fd` together with `SPAWN_ROOT_NONE`; both flags at once, for "none" is confined already and each state has one form; or `SPAWN_EXT_CWD` as well |
| The server's own, or `ENOMEM`, `EIO` | The directory's server would not give the new file, or there was no memory for it |
| -1 | An unknown flag, as for every tail |

A kernel from before `SPAWN_ROOT_CONFINED` answers -1 to it, by that last rule. A program that needs the
confinement therefore never gets the other birth by mistake, and it must not try again without the flag.

A working directory in the new tree could be allowed later. Today `SPAWN_EXT_CWD` is resolved
in the spawner's namespace, so with another root it would name the wrong place.

A spawn also refuses, with `EOPNOTSUPP`, to pass on a `/srv` connection, as `dup` and
`fork` do: the service would see the parent while the child speaks.

## 11. The layers above

**Native** (`libthyla-rs`): `Channel` and `Memory` types; `send_with` and `receive_with` a list of
handles, which do the offer, the message and the claim, and drop the offer if the
message cannot be sent.

**Pouch**, so that ported programs find what they expect:

| Call | How |
|---|---|
| `socketpair(AF_UNIX, SOCK_STREAM or SOCK_SEQPACKET)` | A hypha, whose ends are plain descriptors: `read`, `write` and `poll` need nothing, and a child that inherits one can use it. The type is the size of the queues, 32 or 64 KiB, which `fstat` shows to every holder. `shutdown` is refused, because an end closes whole. Two things differ from Linux: a child's descriptor starts waiting (section 4: "do not wait" is each handle's own), and a short `read` on a packet end leaves the rest for the next call |
| `sendmsg`, `recvmsg` | On such a pair, without `SCM_RIGHTS` (below) |
| `pipe`, `pipe2` | As before. `EMFILE` for a full table, `ENFILE` when there is no memory for a pipe (vote 22) |
| `memfd_create`, one `ftruncate`, `mmap(MAP_SHARED)` | A waterhole. A second size change fails |
| Process-shared mutexes and semaphores | Work in a waterhole, on section 4.2's key |

**`SCM_RIGHTS` is left out** (vote 20): a `sendmsg` with it answers `EOPNOTSUPP`. Libc alone
cannot build it. With the offer's number in a small header in each message, a plain `read` returns the
header, a short read leaves a rest without one, and a child that inherited the end does not know it
is there. A mark in the kernel's own message would work, but nobody would use it yet. It could pass only
memory and hyphae (6.3), and the ports that want it, such as `sshd`, `nginx` and `tmux`, pass
ordinary files or terminals, and need `fork` or a socket with a name as well. WebKit goes straight to the
native calls. A port that does need it can call offer and claim itself.

**WebKit**: `Connection`, `SharedMemory` and `Semaphore` go straight to the native calls,
under WebKit's platform layer, without the Pouch header. Unlike WebKit's Unix port,
ours really makes a read-only handle read-only.

A connection reads and writes without waiting, on its own queue's thread, and that queue's
run loop waits with `poll` until the end is ready. It has no thread that sleeps in a read.
Closing its descriptor would not end such a read as long as somebody else holds the same
end, and a hostile sender can keep a duplicate of the end that it gave away.

A message that is too long for the queue's largest one goes in parts, one after the other. WebKit's
Unix port puts it in shared memory. Here that would count against the sender until the other
side takes it (section 9), and a tab that never does would use up what the network process may hold for
all the others. The queue belongs to one connection, and a sender that finds it full waits. So a file is
offered only for what a program shares itself.

WebKit closes a connection right after it has sent something, and expects that to arrive. So a
connection first sends what it was given before. If it has ever offered a file it then says that it
is closing, because by 6.1 its offers end with it, and throws away what still comes in until the
other side has closed as well. Nobody waits for any of this. It ends after ten seconds, whatever the
other side does, and at most 32 connections of a process are in this state: one more closes the oldest.

**Files wait at the cost of the side that is trusted less.** What a process claims counts against it, so
the files of one tab could leave no room for another's. The side that made a connection, for a tab the
chrome, has many connections and trusts none of them. It claims the files of a message when one of its
threads receives the message, and until then they count against the tab that sent them. The other side
has one connection to a process that it trusts, and claims at once, up to 256 files and 32 MiB that none of
its threads has received. The rest it claims later like the chrome, and reads on: a thread there may wait for
a reply that is behind those files, be the only one that would give room back, and need room for a file that
comes with the reply. When a message goes that nobody received, the chrome drops its offer, which needs no
room: 1024 unclaimed files are the limit for one direction (section 6), and a tab that reaches it waits with
all that it has to send after them.

**Bodies are limited twice.** The chrome reads a tab's queue until 16 MiB have arrived that none of
its threads has received yet. The rest stays in the queue, and the tab waits. This limit is off while a
thread of the chrome waits for a message or a reply, because that may be behind the others, or need one of
them to be received first. It is off too when the tab has closed its end: no more than a queue is left, and
whoever waits has to learn of the end. So there is a second limit, 256 MiB for all connections of the
process together. A message that is still arriving counts, and so does the room for its attachments. The
smallest message counts as 1 KiB, because the call that will receive it stays in the thread's list after
the connection has ended, and then counts no more: that leaves 16 MiB at most.

Past the second limit the connections wait until something is received. That the sum is too large is no fault
of the one that has the most: it may be one honest picture, and two hostile tabs could have arranged the
rest. Two cases need more:

- *Less than 16 MiB of it is complete.* Then receiving would give little back, and the message that began
  first is read on, by itself. One that is not finished ten seconds after it began, without the time that it
  was held up here, is in the way, and its connection ends.
- *The thread waits for something that may be behind all this.* It cannot wait for the others, so the
  connection that has the most ends.

What a connection holds goes at once when it is ended for a limit, or when the chrome invalidates it, whatever the
threads that would have received its messages are doing: also what a work queue was given and has not
received, and a reply that is on its way to its handler or waits there. Only the reply to a thread that handles another
request inside its wait stays until the thread comes back to it. When the tab has closed, or has broken a rule, all
that it sent before is still received, as anywhere else, and counts until then. Otherwise tabs that send much and exit,
one after another, would get round the limit. If the chrome invalidates the connection after that, only what other
threads than its own were given is still received, and a reply for its own when nothing else was dropped.

What an invalidated connection had still to send is another matter. It goes out, as said above, also when the
chrome meanwhile finds no room for a file that came over it. Only when the tab has broken a rule, or too much waits to
be sent (below), does it go at once as well.

So 400 MiB of messages can be here at most: the 256, the 16, and one message of 128; and less than one
more for each connection, which looks at the sum when it has grown by that. Buffers grow by
doubling, and several may do so before each is asked again, so as much as 256 MiB more can be reserved
without having been written.

A stream to a GPU process is made by the tab, which then has these limits. B-5 decides whether there is
such a process, and it would need them on its own side. A stream whose message is lost there ends on both
sides, but only the tab is told. Whoever keeps the other end finds out when the tab gives the stream up; B-5 has to
say whether that is soon enough.

**So are answers that nobody reads.** What the chrome has to send waits in the chrome when the tab's queue is
full, and almost every message can make it answer. When 16 MiB wait to be sent to a tab, the chrome reads
that tab's queue no further, and the tab waits as above. This limit is off too while a thread of the chrome
waits. The other side of a connection always reads on, so the two do not wait for each other (one case
remains, below).

That stops the requests, but not what they have asked for already: one may bring any number of answers, and
large ones. A tab that does nothing wrong always reads, however much it was given at once. So two limits hold for all
connections of a process together:

- *Past 64 MiB for tabs that have taken nothing for ten seconds* the one of them ends that holds the most, and
  the next one until the rest is within the limit. What waits for a tab that reads does not count here. Nor does one that has not sent anything yet, nor taken anything out of a
  queue that was full: it may still be starting, on a slow disk with ten others.
- *Past 512 MiB for all of them* there is no time to see who reads. Of the tabs for which more than their own 16 MiB
  wait, the one ends for which that has been so for the longest time, and when there is none, the one that holds the
  most. The next one follows until the rest is within the limit, because an answer of 128 MiB may be far more than the
  first one gives back. So 512 MiB wait at most, one message more for each thread that sends, and
  less than 256 KiB for each connection.

The second rule does not ask who took something last. A hostile tab that holds nearly all of it and takes a little
every millisecond would look better than an honest one that was busy for five, and would have the others ended one
after another. Nor does it ask first who holds the most: that may be a tab that was sent something large a moment ago.
The chrome looks when what waits for one connection passes another 256 KiB, and again every ten seconds while a tab's queue
is full. A message
counts with the pages that it takes. A file counts 256 KiB, because it is a descriptor of the chrome until
it is offered, of which a process may hold 4096: half of them can wait here at most, and those of one message more for
each thread that sends, 254.
Its size counts for the first
limit and for the 16 MiB of one connection. For the second it does not, since the chrome holds a file once and may
be sending it to every tab, and section 9 bounds what it holds. What waits for a connection to be opened does not
count: its other side has no part in it.

**A claim that finds no room** (`EMFILE`, `ENOMEM`) has changed nothing, and is made again after 4 ms. No
later message overtakes this one, and neither does the end. A thread with a run loop does other work
meanwhile, which may be what gives room back, and the connection ends after ten seconds of attempts. What
the thread does elsewhere for longer does not count. This is so for a synchronous message too, unless the
thread waits for a reply itself.

A reply may have a handler with a thread of its own, or be a promise that names the thread. When that is the one that
receives the connection's messages, the reply has its turn there, after the messages before it and before those after
it. On any other thread it is handled at once. WebKit keeps no order there, and the thread that would receive the
messages may itself be waiting for this very reply, in a way that the connection cannot see. A promise's turn is that
of its delivery: WTF's `NativePromise` asks the connection first, and the connection may deliver later. So no handler
runs inside a promise, one that a message before it has disconnected stays disconnected, and a handler that runs the
loop for a promise behind it gets it. When one of the messages before a reply was lost, its handler is told that there
is no reply, and so it is when an invalidation has dropped messages, since they may have been before it.

A thread that sleeps while it waits for a message, or a work queue's, may be the one that would give room
back, so it tries for one second. While another thread is handling a message that has files, it tries for ten:
those files go when that is done. Otherwise one tab's message that takes the chrome a second would end
another tab's connection. A connection that stood still for ever would tell nobody. The thread that reads a
connection never sleeps for room. It handles a reply itself only for a promise that names no thread: one that is turned
into a promise of another type, or one of several that are asked together. When there is no room for that reply's files
the connection ends. Such a reply has no turn, so what follows from it may overtake a message that waits for room.

**A message that is too large is refused when it is sent.** The limits are 128 MiB and 254 attachments, the
same in both directions. A process may pass on what another has sent it, with something added, and its
connection shall not end for that. The caller gets an error, as for a message that cannot be encoded. A
reply that is too large does end the connection, because whoever waits for it would never be told. So does
one that a stream sends beside its buffer, because the buffer already has the mark that stands for it.

A message that cannot be sent, or whose claim is refused, is the end of its connection: what was sent
before it arrives, and nothing after it does, a reply neither. A process can die at any moment, so every receiver
copes with a stream that stops early. None copes with one that has a gap, and the messages after
a gap can look like an attack. (WebKit's Unix port drops such a message and goes on.)

What remains, and is accepted:

- A thread that sleeps on a semaphore until a message has been handled is not seen as waiting.
  WebKit's streams wait in this way, on connections of their own.
- A side that waits without a time limit for a reply behind more than 1280 files waits for ever, and so does the
  other: 256 are claimed early, 1024 may wait unclaimed in one direction, and the next message cannot be sent
  before one of them is received. A body needs no file, so nothing in WebKit comes near. The 256 are for the whole
  process, and it has one connection to the process that it trusts.
- A thread that sleeps for room stands still for up to a second, or ten while other threads handle messages
  with files, once for each process that offers more than the chrome can take. The main thread sleeps only
  while it waits for a reply itself, or when it asks a promise that names no thread and whose reply is there already.
- An honest tab can end for what waits to be sent when the chrome has given it more than 16 MiB at once, 512 MiB
  wait in all, and no other tab has been past its 16 MiB for longer; or when it was stopped for ten seconds, by a
  debugger for example, and it holds the most of more than 64 MiB that wait for tabs which stand still. When the chrome
  itself was stopped for that long, all tabs look as if they stood still, until it has written to them. More than 2048
  files that wait at once are such an amount too, also when the other side reads as fast as it can. The same holds
  for any other process whose connection the chrome made, the network process too, and then every tab loses its network.
- Hostile tabs that take a little now and then can keep 512 MiB of the chrome's memory for as long as they like.
- A tab that closes gives its last files ten seconds to be received. After that they are gone, and
  the chrome sees the connection end at that message.
- One process may have 65536 unclaimed files over all its connections (section 6). The chrome makes far
  fewer. But the files that it has offered to tabs which never claim them do count, and at the limit it
  waits to send files to anybody, which looks as if that tab did not read. When to give up on such a tab is the chrome's to decide (section 8).

**9P over a hypha** is not part of B-4. The kernel's 9P client accepts only pipes
today, and uses four pipe-specific hooks that the hypha would have to provide. It
is the natural next step, because it would let a parent give a confined child a file
tree with no `/srv`.

## 12. Order of work and proof

| Stage | What | Proof |
|---|---|---|
| 1 | Scripture commit: this document, I-4, ARCH 6.5, 10.1 and 18, HALCYON 14.7 | the votes |
| 2 | Models: `handles.tla` with offers; `mycelium.tla` for offers, their end and their cost; `hypha.tla` for the queue and its wake-ups | each rule has a broken variant that fails |
| 3 | Kernel: the hypha | suite; the wake-up model |
| 4 | Kernel: the waterhole, shared mapping, shared futex key | suite; `burrow.tla`, `torpor.tla` and their broken variants |
| 5 | Kernel: offer and claim; spawn with a root | suite |
| 6 | Audit of 3 to 5, before any merge | no P0, P1 or P2 open |
| 7 | `view` split; Pouch; the device witness | below |
| 8 | WebKit's backend | its own API tests for connections, shared memory and events; what must wait for B-5 is listed with the reason |

**The witness on the device, as a gate leg:** two processes with no root exchange
messages and a bitmap in shared memory, and one hands the other a hypha which then
works.

**Every refusal has a test that was seen failing once:** offering without the transfer
right; offering a device that has not opted in; claiming from the wrong end, twice, or
after a drop; claiming with the wrong kind, too large, or too few rights; writing, mapping
or raising a read-only object; mapping one executable; changing the size twice; using an
end after the other is closed; a peer that dies while the other waits; a loop of one and
of two, each ended by a close and by an exit; a chain of hyphae as long as the limit allows,
closed from one end and ended by its maker's exit; an offer whose sender closes its end, and one whose sender exits, seen by a
parent that waited; two holders claiming one number at once; a map that runs out of memory
partway, with the count, the mapping and the tables all given back; holding across `exec`; touching every page of a
waterhole in a process whose own page limit is used up; each limit, at the limit and one
past it.

**Stage 8 before WebKit is built.** The backend runs on Linux with WebKit's own tests of
connections, events and streams, over a stand-in for the four calls, plain and under the address,
undefined-behaviour and thread sanitizers; planted faults show that the tests notice. WebKit builds those
tests for Apple's systems alone. One of them cannot hold here: it wants an end that dies
unopened to go unnoticed. Its tests of shared memory check two Mach calls that other systems answer
with "not supported", so ours take their place. What waits for B-5:

| What | Why it waits |
|---|---|
| The same tests on the device, between two processes | They need the test program, which links WebCore. The stand-in has the calls' rules but not the kernel's locks, limits and exits |
| A process that sends files and exits | Its offers end with it (6.1). WebKit's helper processes close their connection and leave at once. They have to wait, for a limited time, until it is closed |
| A program that gives more than 2048 files at once | A file is a descriptor of its sender until the connection's thread has offered it, and a process has 4096. WebKit's own test gives 2004, which is just within. A page that draws thousands of new pictures could give more to a GPU process. If there is one, the thread that sends should offer the files itself, which needs no order |
| Starting a process with its end of a connection and no root | WebKit's launcher does not exist here yet |
| Descriptors and threads | A connection has a thread and three descriptors, its end and the two of its run loop's wake-up pipe; a process has 4096 of these, and as many threads. One of WebKit's tests keeps 800 connections open at once, which fits by these numbers and has not run here |
| What the chrome keeps of each tab | The messages are limited until they are received. Whether a picture, a buffer or a channel is kept after that, only the feature that keeps it knows. The chrome needs an allowance for each tab, and ends the tab that goes past it. The same holds for memory that it shares with a tab and the tab does not take |
| A full handle table | Making or opening a connection then fails and says so. WebKit stops the process when it cannot make a thread or a semaphore, on every system. The chrome needs a limit on tabs that keeps it away from there |
| Very large messages | A message has at most 128 MiB, and takes no more memory than twice what has arrived of it |

One defect in the same code is fixed on the way: spawn lets a parent pass a `/srv` connection
to a child, which `dup` and fork refuse and `specs/handles.tla` says cannot happen (OPEN-BUGS
2026-12-22). Spawn will ask the same predicate.

Files touched and their audit rows: `kernel/handle.c`, `kernel/syscall.c`,
`kernel/burrow.c`, `kernel/torpor.c`, `kernel/territory.c`, and two new devices.
`kernel/weft.c` and `kernel/srvconn.c` are not touched. Corona is told before
`burrow.c` is.

## 13. What was considered and left out

- **Handles inside messages**: voted against, section 3.3.
- **All of Mycelium now**: the browser would wait for a naming design and for five
  services to move. Nothing here closes that road.
- **A 9P extension carrying handles** (ARCH 18.6): one side of every connection would
  have to be a 9P server, and every message a request and a reply.
- **Taking memory back from a process that mapped it**: section 8.
- **Freezing a waterhole**, growing one, and offering `/srv` connections or 9P files:
  possible later, not needed by any user in this arc.

## Sources

The Plan 9, Fuchsia (messages, limits, mapping) and Linux pages were read again for this
document on 2026-12-22. Mach, seL4 and Genode are cited from the survey of the same day.

Heritage: [pipe(2)](https://9p.io/magic/man2html/2/pipe), [srv(3)](https://9p.io/magic/man2html/3/srv),
[fork(2)](https://9p.io/magic/man2html/2/fork).
Fuchsia: [channel_write](https://fuchsia.dev/reference/syscalls/channel_write),
[IPC limits](https://fuchsia.dev/fuchsia-src/concepts/kernel/ipc_limits),
[vmar_map](https://fuchsia.dev/reference/syscalls/vmar_map).
Linux: [unix(7)](https://man7.org/linux/man-pages/man7/unix.7.html),
[SO_PASSRIGHTS](https://github.com/torvalds/linux/commit/77cbe1a6d8730a07f99f9263c2d5f2304cf5e830),
[CVE-2021-0920](https://projectzero.google/2022/08/the-quantum-state-of-linux-kernel.html).
Mach: [mach_msg](https://github.com/apple-oss-distributions/xnu/blob/main/osfmk/man/mach_msg.html).
seL4: [manual, IPC](https://github.com/seL4/seL4/blob/master/manual/parts/ipc.tex).
Genode: [inter-component communication](https://genode.org/documentation/genode-foundations/26.05/architecture/Inter-component_communication.html).
