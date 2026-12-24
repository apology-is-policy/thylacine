-------------------------- MODULE torpor_key --------------------------
(* What a futex word is, when spaces share the memory it lies in (kernel/torpor.c
   torpor_key_of, burrow_futex_key; docs/BROWSER-IPC-DESIGN.md section 5).

   torpor.tla has one bucket and takes it as given that a wake and a wait on one word
   meet there. This is that premise: the key, over memories that are made, mapped at
   any address of any space, unmapped, closed and freed, and whose addresses in the
   kernel are used again.

   A word is TRUTH here: an offset in one memory, whichever incarnation it is, or an
   address in one space. The kernel cannot compare that. It compares KEY.

     KeyIsTheWord  a sleeper and an address now mapped have one key exactly when they
                   are one word: no wake is lost and none goes to a stranger
     Counted       memory that exists is somebody's: an open file, or a mapping. A
                   sleeper is nobody that pays

   A space outlives the waits of its threads, so a space's name is not reused under a
   sleeper and is a constant here. A program that maps something else at the word while
   a thread waits there has lost that wait, as on Linux: the invariant is about what is
   mapped now. *)
EXTENDS Naturals, FiniteSets

CONSTANTS
    Spaces, Vas, Waiters,
    Addrs,      \* where the kernel puts a memory's descriptor; used again
    MaxId,      \* how many memories are made
    KEY,        \* "id" (the code) | "space" | "addr" | "id_no_offset"
    HOLD        \* a sleeper holds a reference to the memory

VARIABLES
    mem,        \* mem[a]: 0, or the id of the memory now at a
    open,       \* open[a]: its file has a descriptor
    map,        \* map[s][v]: Private, or <<a, offset>>
    nextId,
    wt          \* wt[w]: Awake, or [key, truth, at] of its sleep

vars == <<mem, open, map, nextId, wt>>
Private == <<>>
Awake   == [key |-> <<>>, truth |-> <<>>, at |-> 0]
Offsets == {0, 1}

Truth(s, v) == IF map[s][v] = Private THEN <<"space", s, v>>
               ELSE <<"memory", mem[map[s][v][1]], map[s][v][2]>>

Key(s, v) ==
    IF map[s][v] = Private \/ KEY = "space" THEN <<"space", s, v>>
    ELSE LET a == map[s][v][1]  off == map[s][v][2]
         IN CASE KEY = "id"           -> <<"memory", mem[a], off>>
              [] KEY = "id_no_offset" -> <<"memory", mem[a], 0>>
              [] KEY = "addr"         -> <<"memory", a, off>>

Mapped(m, a) == \E s \in Spaces, v \in Vas: m[s][v] # Private /\ m[s][v][1] = a
Asleep(w)    == wt[w] # Awake
Held(t, a)   == HOLD /\ \E w \in Waiters: t[w] # Awake /\ t[w].at = a

\* The memories left once the last thing that keeps each has gone.
Swept(o, m, t) == [a \in Addrs |-> IF o[a] \/ Mapped(m, a) \/ Held(t, a) THEN mem[a] ELSE 0]

Init ==
    /\ mem = [a \in Addrs |-> 0] /\ open = [a \in Addrs |-> FALSE]
    /\ map = [s \in Spaces |-> [v \in Vas |-> Private]]
    /\ nextId = 1 /\ wt = [w \in Waiters |-> Awake]

Create(a) ==
    /\ mem[a] = 0 /\ nextId <= MaxId
    /\ mem' = [mem EXCEPT ![a] = nextId] /\ open' = [open EXCEPT ![a] = TRUE]
    /\ nextId' = nextId + 1 /\ UNCHANGED <<map, wt>>

Map(s, v, a, off) ==
    /\ open[a] /\ map[s][v] = Private
    /\ map' = [map EXCEPT ![s][v] = <<a, off>>]
    /\ UNCHANGED <<mem, open, nextId, wt>>

Unmap(s, v) ==
    /\ map[s][v] # Private
    /\ map' = [map EXCEPT ![s][v] = Private]
    /\ mem' = Swept(open, map', wt)
    /\ UNCHANGED <<open, nextId, wt>>

Close(a) ==
    /\ open[a]
    /\ open' = [open EXCEPT ![a] = FALSE]
    /\ mem' = Swept(open', map, wt)
    /\ UNCHANGED <<map, nextId, wt>>

Wait(w, s, v) ==
    /\ ~Asleep(w)
    /\ wt' = [wt EXCEPT ![w] = [key |-> Key(s, v), truth |-> Truth(s, v),
                                at |-> IF map[s][v] = Private THEN 0 ELSE map[s][v][1]]]
    /\ UNCHANGED <<mem, open, map, nextId>>

\* A wake of everyone with the key, and a sleep that ends by itself.
Wake(s, v) ==
    /\ \E w \in Waiters: Asleep(w) /\ wt[w].key = Key(s, v)
    /\ wt' = [w \in Waiters |-> IF Asleep(w) /\ wt[w].key = Key(s, v) THEN Awake ELSE wt[w]]
    /\ mem' = Swept(open, map, wt')
    /\ UNCHANGED <<open, map, nextId>>

TimeOut(w) ==
    /\ Asleep(w)
    /\ wt' = [wt EXCEPT ![w] = Awake]
    /\ mem' = Swept(open, map, wt')
    /\ UNCHANGED <<open, map, nextId>>

Next ==
    \/ \E a \in Addrs: Create(a) \/ Close(a)
    \/ \E s \in Spaces, v \in Vas:
        \/ Unmap(s, v) \/ Wake(s, v)
        \/ \E a \in Addrs, off \in Offsets: Map(s, v, a, off)
        \/ \E w \in Waiters: Wait(w, s, v)
    \/ \E w \in Waiters: TimeOut(w)

Spec == Init /\ [][Next]_vars

TypeOK ==
    /\ mem \in [Addrs -> 0..MaxId] /\ open \in [Addrs -> BOOLEAN]
    /\ nextId \in 1..(MaxId + 1)
    /\ \A a \in Addrs: (open[a] \/ Mapped(map, a)) => mem[a] # 0

KeyIsTheWord == \A w \in Waiters, s \in Spaces, v \in Vas:
    Asleep(w) => (wt[w].key = Key(s, v) <=> wt[w].truth = Truth(s, v))

Counted == \A a \in Addrs: mem[a] # 0 => open[a] \/ Mapped(map, a)

\* Red on purpose: the clean cfg reaches a sleeper whose memory is gone and whose
\* address holds another, which is what an id is for.
NeverReused == \A w \in Waiters, a \in Addrs:
    (Asleep(w) /\ wt[w].at = a /\ mem[a] # 0) => wt[w].truth[2] = mem[a]
=============================================================================
