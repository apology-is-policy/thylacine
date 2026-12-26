---- MODULE srv_drain ----
(***************************************************************************)
(* A server's answers are always read (docs/SRV-DRAIN-DESIGN.md; finding   *)
(* (hd)).                                                                  *)
(*                                                                         *)
(* A 9P service writes its answers into a ring that the kernel's 9P client *)
(* reads. The client has no reader of its own: a caller that waits for an  *)
(* answer reads for all, and when nobody waits nobody reads. The service's *)
(* write waits for room without a limit, and a service that answers from   *)
(* one thread then stands still for every client it has.                   *)
(*                                                                         *)
(* THE RULE. While a server waits for room in a connection that the        *)
(* kernel's client reads, somebody reads it. The server raises `starved`   *)
(* in the hold in which it found the ring full, and walks a global list;   *)
(* the poll pump thread hooks that list, looks for starved sessions, reads *)
(* for each while the reader's role is free, and hooks the role or the     *)
(* stream when there is nothing for it to do. The flag stands only over    *)
(* bytes: it goes up over a full ring and falls with the last byte read,   *)
(* by whomever, or with the connection. So one wait buys a whole ring, and *)
(* a thread that finds the flag down over a free role lets the session go  *)
(* instead of parking over it. The code's list is the thread's own         *)
(* generation count: read at the top of a pass (hook), moved by the bell   *)
(* (walk), compared by the park (lflag).                                   *)
(*                                                                         *)
(* The actors: one server thread; the pump thread; Callers, each a         *)
(* synchronous call that may be killed inside; asynchronous requests, for  *)
(* which nobody reads. An answer in `todo` and `ring` carries its owner: a *)
(* caller, "a" (asynchronous) or "o" (an orphan: its caller was killed, or *)
(* it is the answer to that caller's flush).                               *)
(*                                                                         *)
(* A frame is two halves, <<owner, 1>> and <<owner, 2>>. The ring may end  *)
(* inside one, and whoever reads the first half leaves it with the client  *)
(* for the next reader.                                                    *)
(*                                                                         *)
(* References: `base` is the user's (files open on the session), an        *)
(* asynchronous request holds one, the pump thread holds one from its look *)
(* to its release. At zero the session is doomed, then freed, and freeing  *)
(* hangs the connection up.                                                *)
(*                                                                         *)
(* The connection's end comes in two steps: its state, which sends a       *)
(* second teardown home at once, and then the end of the ring with the     *)
(* mark. The first may be the service's own close, and the client may die  *)
(* between the two, of a frame that is none. A dead client's hook is on no *)
(* list, so whoever takes the mark down rings the bell too.                *)
(*                                                                         *)
(* A session is looked for only once it is registered. Its server may have *)
(* asked before, over frames that stand behind the attach's own answer, so *)
(* the registration rings for a mark that is up.                           *)
(*                                                                         *)
(* NOT HERE: how a departing reader picks its heir beyond "a waiting       *)
(* caller" (loom_role.tla); the sleeper's own recheck, taken as right      *)
(* (tsleep.tla); callers stopped by job control, which for the reading are *)
(* callers that are gone; the grace, a delay before walk1.                 *)
(***************************************************************************)
EXTENDS Naturals, Sequences, FiniteSets

CONSTANTS Callers, CAP, MAX_REQ, MAX_INTR,
          BUGGY_NOBODY_DRAINS,    \* today's kernel: no thread looks at the flag
          BUGGY_WALK_FIRST,       \* the server walks the list, then raises the flag
          BUGGY_LOOK_FIRST,       \* the thread looks, then hooks the list
          BUGGY_THREAD_CLEARS,    \* the thread takes the flag down when it looks
          BUGGY_NO_ROLE_HOOK,     \* a held role is not hooked
          BUGGY_PARKS_OVER_EMPTY, \* the thread parks over a ring it has emptied
          BUGGY_CHECKS_FIRST,     \* it asks whether it is done there before it hooks
          BUGGY_FALLS_AT_END,     \* the flag falls when the server's write ends
          BUGGY_REF_AT_ZERO,      \* the look takes a reference on a doomed session
          BUGGY_SILENT_TEARDOWN,  \* a teardown takes the mark down and rings nobody
          BUGGY_SILENT_LINK       \* a session registered with its mark up rings nobody

NONE == "none"
Owners == Callers \cup {"a", "o"}
Halves == Owners \X {1, 2}

VARIABLES
    spc,       \* the server: idle, write, ask, walk1, flag1, sleep, rest
    nintr,     \* how often its wait was interrupted
    todo, half,  \* the answers owed; the half of the first that goes next
    ring, starved, eof,
    cst,       \* cst[c]: "out" or "in"
    role, des, \* the reader, and the caller designated to be the next
    nreq,
    base, doomed, freed,
    reg, dead, tear,   \* registered; the client died; the connection: up, torn, down
    tpc,       \* the thread: hook, look, pump, hookc, park, release
    lhook, lflag, got, place, cflag

wvars == <<spc, nintr, half>>
dvars == <<reg, dead, tear>>
svars == <<wvars, dvars>>
tvars == <<tpc, lhook, got, place>>
vars == <<spc, nintr, todo, half, ring, starved, eof, cst, role, des, nreq,
          base, doomed, freed, reg, dead, tear, tpc, lhook, lflag, got, place, cflag>>

Async == ~dead /\      \* its death answers every request
         \/ \E i \in 1..Len(todo) : todo[i] = "a"
         \/ \E i \in 1..Len(ring) : ring[i] = <<"a", 2>>
Refs0(b, g) == ~b /\ ~Async /\ ~g
Full == Len(ring) >= CAP
Waiting(c, st) == st[c] = "in"

TypeOK ==
    /\ spc \in {"idle", "write", "ask", "walk1", "flag1", "sleep", "rest"}
    /\ nintr \in 0..MAX_INTR
    /\ todo \in Seq(Owners) /\ half \in {1, 2}
    /\ ring \in Seq(Halves) /\ Len(ring) <= CAP
    /\ starved \in BOOLEAN /\ eof \in BOOLEAN
    /\ cst \in [Callers -> {"out", "in"}]
    /\ role \in Callers \cup {NONE} /\ des \in Callers \cup {NONE}
    /\ nreq \in 0..(2 * MAX_REQ)
    /\ base \in BOOLEAN /\ doomed \in BOOLEAN /\ freed \in BOOLEAN
    /\ reg \in BOOLEAN /\ dead \in BOOLEAN /\ tear \in {"up", "torn", "down"}
    /\ tpc \in {"hook", "look", "pump", "hookc", "park", "release"}
    /\ lhook \in BOOLEAN /\ lflag \in BOOLEAN /\ got \in BOOLEAN
    /\ place \in {NONE, "role", "ready"} /\ cflag \in BOOLEAN

Init ==
    /\ spc = "idle" /\ nintr = 0
    /\ todo = <<>> /\ half = 1 /\ ring = <<>> /\ starved = FALSE /\ eof = FALSE
    /\ cst = [c \in Callers |-> "out"] /\ role = NONE /\ des = NONE /\ nreq = 0
    /\ base = TRUE /\ doomed = FALSE /\ freed = FALSE
    /\ reg = FALSE /\ dead = FALSE /\ tear = "up"
    /\ tpc = "hook" /\ lhook = FALSE /\ lflag = FALSE
    /\ got = FALSE /\ place = NONE /\ cflag = FALSE

------------------------------------------------------------------------------
(* The beginning and the end of a session, but for its references.          *)

Rung(silent) == lflag \/ (lhook /\ starved /\ ~silent)

Unasked ==               \* frames behind the attach's answer, which nobody asked for
    /\ ~reg /\ nreq < MAX_REQ
    /\ todo' = Append(todo, "o") /\ nreq' = nreq + 1
    /\ UNCHANGED <<svars, ring, starved, eof, cst, role, des, base, doomed, freed, tvars, lflag, cflag>>

Link ==
    /\ ~reg /\ reg' = TRUE /\ lflag' = Rung(BUGGY_SILENT_LINK)
    /\ UNCHANGED <<wvars, dead, tear, todo, ring, starved, eof, cst, role, des, nreq, base, doomed, freed, tvars, cflag>>

Close ==                 \* the service's program closes its end: the state first
    /\ reg /\ tear = "up" /\ tear' = "torn"
    /\ UNCHANGED <<wvars, reg, dead, todo, ring, starved, eof, cst, role, des, nreq, base, doomed, freed, tvars, lflag, cflag>>

Latch ==                 \* then the ring's end and the mark, in one hold
    /\ tear = "torn" /\ tear' = "down"
    /\ eof' = TRUE /\ starved' = FALSE /\ lflag' = Rung(BUGGY_SILENT_TEARDOWN)
    /\ cflag' = (cflag \/ place = "ready")
    /\ UNCHANGED <<wvars, reg, dead, todo, ring, cst, role, des, nreq, base, doomed, freed, tvars>>

\* A whole teardown, or none where another is on its way.
TearDown ==
    IF tear = "up" THEN tear' = "down" /\ eof' = TRUE /\ starved' = FALSE /\ lflag' = Rung(BUGGY_SILENT_TEARDOWN)
    ELSE UNCHANGED <<tear, eof, starved, lflag>>

\* The client dies: every call ends, the role is free, the connection is hung up.
Dies ==
    /\ dead' = TRUE /\ cst' = [c \in Callers |-> "out"] /\ role' = NONE /\ des' = NONE
    /\ TearDown
    /\ UNCHANGED <<wvars, reg, todo, ring, nreq, base, doomed, freed>>

CallerDies(c, why) ==
    /\ role = c /\ ~dead /\ why /\ Dies
    /\ cflag' = (cflag \/ place = "role" \/ (tear = "up" /\ place = "ready"))
    /\ UNCHANGED tvars

ThreadDies(why) ==       \* it goes on to hook, for it made no progress
    /\ tpc = "pump" /\ got /\ ~dead /\ role = NONE /\ why /\ Dies
    /\ tpc' = "hookc" /\ UNCHANGED <<lhook, got, place, cflag>>

BadFrame == Len(ring) > 0
AtEnd    == eof /\ ring = <<>>

------------------------------------------------------------------------------
(* The callers. A departing reader designates a caller that waits, or       *)
(* wakes whoever hooked the role.                                          *)

HandOff(st, d) ==        \* the role is free now; d = the designee so far
    LET heirs == {w \in Callers : Waiting(w, st)} IN
    IF heirs = {} THEN /\ des' = NONE
                       /\ cflag' = (cflag \/ place = "role")
    ELSE /\ des' \in heirs
         /\ UNCHANGED cflag

SubmitSync(c) ==
    /\ reg /\ base /\ ~eof /\ ~dead /\ cst[c] = "out" /\ nreq < MAX_REQ
    /\ cst' = [cst EXCEPT ![c] = "in"]
    /\ role' = IF role = NONE THEN c ELSE role
    /\ todo' = Append(todo, c)
    /\ nreq' = nreq + 1
    /\ UNCHANGED <<svars, ring, starved, eof, des, base, doomed, freed, tvars, lflag, cflag>>

SubmitAsync ==
    /\ reg /\ base /\ ~eof /\ ~dead /\ nreq < MAX_REQ
    /\ todo' = Append(todo, "a")
    /\ nreq' = nreq + 1
    /\ UNCHANGED <<svars, ring, starved, eof, cst, role, des, base, doomed, freed, tvars, lflag, cflag>>

Elect(c) ==              \* the designee wakes
    /\ des = c /\ des' = NONE
    /\ role' = IF role = NONE THEN c ELSE role
    /\ UNCHANGED <<svars, todo, ring, starved, eof, cst, nreq, base, doomed, freed, tvars, lflag, cflag>>

\* The flag after the first half in the ring was read.
Fell == starved /\ Len(ring) > 1

\* Whose frame the first half in the ring completes; NONE: it completes none.
Whole == IF Head(ring)[2] = 2 THEN Head(ring)[1] ELSE NONE

ReadOne(c) ==            \* the reader takes what is there; a whole frame goes to its owner
    /\ role = c /\ Len(ring) > 0
    /\ LET x  == Whole
           st == IF x \in Callers THEN [cst EXCEPT ![x] = "out"] ELSE cst IN
       /\ ring' = Tail(ring) /\ starved' = Fell
       /\ cst' = st
       /\ IF x = c THEN role' = NONE /\ HandOff(st, des)
          ELSE /\ UNCHANGED <<role, cflag>>
               /\ des' = IF x # NONE /\ des = x THEN NONE ELSE des
    /\ UNCHANGED <<svars, todo, eof, nreq, base, doomed, freed, tvars, lflag>>

OrphanedRing(c) ==
    [i \in 1..Len(ring) |-> IF ring[i][1] = c THEN <<"o", ring[i][2]>> ELSE ring[i]]
Orphaned(s, c) == [i \in 1..Len(s) |-> IF s[i] = c THEN "o" ELSE s[i]]

Kill(c) ==               \* killed inside: a flush goes out, nobody waits for either answer
    /\ cst[c] = "in"
    /\ LET st == [cst EXCEPT ![c] = "out"] IN
       /\ cst' = st
       /\ ring' = OrphanedRing(c)
       /\ todo' = Append(Orphaned(todo, c), "o")
       /\ IF role = c THEN role' = NONE /\ HandOff(st, des)
          ELSE /\ UNCHANGED role
               /\ IF des = c THEN HandOff(st, NONE) ELSE UNCHANGED <<des, cflag>>
    /\ nreq' = nreq + 1
    /\ UNCHANGED <<svars, starved, eof, base, doomed, freed, tvars, lflag>>

Leave ==                 \* the last file of the session is closed
    /\ reg /\ base /\ \A c \in Callers : cst[c] = "out"
    /\ base' = FALSE
    /\ UNCHANGED <<svars, todo, ring, starved, eof, cst, role, des, nreq, doomed, freed, tvars, lflag, cflag>>

Doom ==
    /\ ~doomed /\ Refs0(base, got) /\ doomed' = TRUE
    /\ UNCHANGED <<svars, todo, ring, starved, eof, cst, role, des, nreq, base, freed, tvars, lflag, cflag>>

Destroy ==               \* off the registry, hung up, freed
    /\ doomed /\ ~freed /\ freed' = TRUE /\ TearDown
    /\ UNCHANGED <<wvars, reg, dead, todo, ring, cst, role, des, nreq, base, doomed, tvars, cflag>>

------------------------------------------------------------------------------
(* The server.                                                             *)

SUnch == UNCHANGED <<dvars, nintr, eof, cst, role, des, nreq, base, doomed, freed, tvars>>

STake ==
    /\ spc = "idle" /\ Len(todo) > 0 /\ spc' = "write"
    /\ UNCHANGED <<half, todo, ring, starved, lflag, cflag>> /\ SUnch

SWrite ==
    /\ spc = "write"
    /\ \/ /\ eof /\ spc' = "idle" /\ todo' = <<>> /\ half' = 1
          /\ UNCHANGED <<ring, starved, cflag>>
       \/ /\ ~eof /\ ~Full
          /\ ring' = Append(ring, <<Head(todo), half>>)
          /\ cflag' = (cflag \/ place = "ready")
          /\ IF half = 1 THEN half' = 2 /\ UNCHANGED <<spc, todo, starved>>
             ELSE /\ half' = 1 /\ todo' = Tail(todo) /\ spc' = "idle"
                  /\ starved' = (starved /\ ~BUGGY_FALLS_AT_END)
       \/ /\ ~eof /\ Full /\ spc' = IF starved THEN "sleep" ELSE "ask"
          /\ UNCHANGED <<todo, half, ring, starved, cflag>>
    /\ UNCHANGED lflag /\ SUnch

SAsk ==                  \* the grace is over; one hold of the ring's lock
    /\ spc = "ask"
    /\ IF ~Full \/ eof THEN spc' = "write" /\ UNCHANGED starved
       ELSE spc' = "walk1" /\ starved' = ~BUGGY_WALK_FIRST
    /\ UNCHANGED <<half, todo, ring, lflag, cflag>> /\ SUnch

SWalk1 ==
    /\ spc = "walk1" /\ lflag' = (lflag \/ lhook)
    /\ spc' = IF BUGGY_WALK_FIRST THEN "flag1" ELSE "sleep"
    /\ UNCHANGED <<half, todo, ring, starved, cflag>> /\ SUnch

SFlag1 ==                \* only BUGGY_WALK_FIRST comes here
    /\ spc = "flag1" /\ starved' = (Full /\ ~eof) /\ spc' = "sleep"
    /\ UNCHANGED <<half, todo, ring, lflag, cflag>> /\ SUnch

SWake ==
    /\ spc = "sleep" /\ (~Full \/ eof) /\ spc' = "write"
    /\ UNCHANGED <<half, todo, ring, starved, lflag, cflag>> /\ SUnch

SIntr ==                 \* a note, or the server thread's death
    /\ spc \in {"sleep", "ask"} /\ nintr < MAX_INTR
    /\ nintr' = nintr + 1 /\ spc' = "rest"
    /\ UNCHANGED <<dvars, half, todo, ring, starved, eof, cst, role, des, nreq, base, doomed, freed, tvars, lflag, cflag>>

SResume ==               \* it may write the rest, and may never do so
    /\ spc = "rest" /\ spc' = IF Len(todo) > 0 THEN "write" ELSE "idle"
    /\ UNCHANGED <<half, todo, ring, starved, lflag, cflag>> /\ SUnch

------------------------------------------------------------------------------
(* The pump thread. Its flags are cleared where it hooks, off every list.  *)

ListHook == lhook' = TRUE /\ lflag' = FALSE

Look ==
    LET sees == /\ ~BUGGY_NOBODY_DRAINS /\ reg /\ starved /\ ~freed
                /\ (BUGGY_REF_AT_ZERO \/ (~doomed /\ ~Refs0(base, FALSE))) IN
    /\ got' = sees
    /\ doomed' = (doomed \/ (sees /\ Refs0(base, FALSE)))
    /\ starved' = IF sees /\ BUGGY_THREAD_CLEARS THEN FALSE ELSE starved

THook ==
    /\ tpc = "hook" /\ tpc' = "look"
    /\ IF BUGGY_LOOK_FIRST THEN Look /\ UNCHANGED <<lhook, lflag>>
       ELSE ListHook /\ UNCHANGED <<got, doomed, starved>>
    /\ UNCHANGED <<svars, todo, ring, eof, cst, role, des, nreq, base, freed, place, cflag>>

TLook ==
    /\ tpc = "look" /\ tpc' = "pump"
    /\ IF BUGGY_LOOK_FIRST THEN ListHook /\ UNCHANGED <<got, doomed, starved>>
       ELSE Look /\ UNCHANGED <<lhook, lflag>>
    /\ UNCHANGED <<svars, todo, ring, eof, cst, role, des, nreq, base, freed, place, cflag>>

TPump ==                 \* what is there, if the role is free; half a frame is progress here
    /\ tpc = "pump" /\ ~(got /\ ~dead /\ role = NONE /\ AtEnd)
    /\ IF got /\ ~dead /\ role = NONE /\ Len(ring) > 0
       THEN LET x == Whole IN
            /\ ring' = Tail(ring) /\ starved' = Fell
            /\ cst' = IF x \in Callers THEN [cst EXCEPT ![x] = "out"] ELSE cst
            /\ des' = IF x # NONE /\ des = x THEN NONE ELSE des
            /\ tpc' = "release"
       ELSE /\ tpc' = IF BUGGY_CHECKS_FIRST /\ got /\ ~starved THEN "release" ELSE "hookc"
            /\ UNCHANGED <<ring, starved, cst, des>>
    /\ UNCHANGED <<svars, todo, eof, role, nreq, base, doomed, freed, lhook, lflag, got, place, cflag>>

THookC ==
    /\ tpc = "hookc" /\ cflag' = FALSE
    /\ IF ~got THEN tpc' = "park" /\ place' = NONE
       ELSE IF dead              \* no list takes the hook: the mark, or the bell
            THEN tpc' = (IF starved THEN "park" ELSE "release") /\ place' = NONE
       ELSE IF role # NONE
            THEN tpc' = "park" /\ place' = IF BUGGY_NO_ROLE_HOOK THEN NONE ELSE "role"
       ELSE IF Len(ring) > 0 \/ eof THEN tpc' = "release" /\ place' = NONE
       ELSE /\ place' = "ready"      \* and with the hook in place, whether it is done here
            /\ tpc' = IF starved \/ BUGGY_PARKS_OVER_EMPTY \/ BUGGY_CHECKS_FIRST THEN "park" ELSE "release"
    /\ UNCHANGED <<svars, todo, ring, starved, eof, cst, role, des, nreq, base, doomed, freed, lhook, lflag, got>>

TPark ==
    /\ tpc = "park" /\ (lflag \/ cflag) /\ tpc' = "release"
    /\ UNCHANGED <<svars, todo, ring, starved, eof, cst, role, des, nreq, base, doomed, freed, lhook, lflag, got, place, cflag>>

TRelease ==
    /\ tpc = "release" /\ tpc' = "hook"
    /\ lhook' = FALSE /\ got' = FALSE /\ place' = NONE
    /\ UNCHANGED <<svars, todo, ring, starved, eof, cst, role, des, nreq, base, doomed, freed, lflag, cflag>>

------------------------------------------------------------------------------
Server == STake \/ SWrite \/ SAsk \/ SWalk1 \/ SFlag1 \/ SWake
Thread == THook \/ TLook \/ TPump \/ THookC \/ TPark \/ TRelease \/ ThreadDies(AtEnd)

Next ==
    \/ \E c \in Callers : \/ SubmitSync(c) \/ Elect(c) \/ ReadOne(c) \/ Kill(c)
                          \/ CallerDies(c, BadFrame) \/ CallerDies(c, AtEnd)
    \/ ThreadDies(BadFrame) \/ Unasked \/ Link \/ Close \/ Latch
    \/ SubmitAsync \/ Leave \/ Doom \/ Destroy
    \/ Server \/ SIntr \/ SResume \/ Thread

Spec == Init /\ [][Next]_vars

\* Nobody has to submit, be killed, leave, close, send what is no frame, interrupt
\* or go on after a rest.
Spec_Live ==
    /\ Spec
    /\ WF_vars(Server) /\ WF_vars(Thread) /\ WF_vars(Doom) /\ WF_vars(Destroy)
    /\ WF_vars(Link) /\ WF_vars(Latch)
    /\ \A c \in Callers : WF_vars(Elect(c)) /\ WF_vars(ReadOne(c)) /\ WF_vars(CallerDies(c, AtEnd))

------------------------------------------------------------------------------
\* The server sleeps at a full ring, no reader is there or named, the session
\* is not on its way out, and the thread sleeps with nothing to wake it.
NoStrand ==
    ~ /\ reg /\ tear = "up"
      /\ spc = "sleep" /\ Full /\ ~eof /\ role = NONE /\ des = NONE
      /\ ~doomed /\ ~Refs0(base, got)
      /\ tpc = "park" /\ ~lflag /\ ~cflag

\* The thread touches no session that is freed, or going to be.
NoStale == got => ~doomed

\* The flag stands only over bytes, so an empty ring means the thread is done.
MarkTrue == starved => Len(ring) > 0

Invariants == TypeOK /\ NoStrand /\ NoStale /\ MarkTrue

\* A server that waits for room goes on.
Goes == (spc = "sleep") ~> (spc # "sleep")

\* One wait buys the whole ring: once asked for, it is read to its end.
Buys == starved ~> (ring = <<>> \/ eof)

\* A session that nobody uses is torn down: the thread does not keep it.
Gone == (~base /\ ~Async) ~> freed
====
