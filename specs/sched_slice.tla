---- MODULE sched_slice ----
(***************************************************************************)
(* What a slice costs (ARCH 8.2, S29-482, I-8).                             *)
(*                                                                         *)
(* scheduler.tla assumes a fair choice among the runnable threads: its      *)
(* LatencyBound holds because strong fairness says every one is resumed.    *)
(* This module is about where that fairness comes from: one CPU, one band,  *)
(* and the rule that picks the thread whose slice was granted first.        *)
(*                                                                         *)
(* `order` lists the threads by the time of their last grant, oldest first, *)
(* which is all a key is for. `left` is what remains of a slice, in units   *)
(* of running. Every run costs at least one: the kernel charges by the      *)
(* clock, and between them the threads are charged for all the time there   *)
(* is. All of them sleep and wake whenever they like, as programs do, and   *)
(* the others exit and are born too; nothing is assumed of them. A waiter   *)
(* that wakes while a later grant runs waits for the end of that one first. *)
(*                                                                         *)
(* Abstracted: the other bands (a higher one may starve a lower one, 8.3),  *)
(* other CPUs (a key is a time, the same on every CPU, so a thread that     *)
(* comes from another has its place in the same order), and the switch      *)
(* itself (sched_oncpu, sched_alpha).                                      *)
(*                                                                         *)
(* kernel/sched.c: Grant is grant_slice; the charge in Sleep and Tick is    *)
(* charge; Sleep's grant is sched()'s block path; Born is ready_on's grant  *)
(* to a thread that has never run; Dispatch is pick_next.                   *)
(***************************************************************************)
EXTENDS Naturals, Sequences, FiniteSets

CONSTANTS
    Threads,
    Waiter,                    \* the one that must get the CPU whenever it is ready
    SLICE,                     \* units of running in a slice; two or more
    BUGGY_SWITCH_REFILLS,      \* a switch-in refills the slice (the kernel until 2026-12-25)
    BUGGY_SLEEP_REFILLS,       \* a used slice is refilled at a sleep, its key kept
    BUGGY_NEW_GOES_FIRST       \* a new thread's key is 0 (the kernel until 2026-12-25)

ASSUME /\ Waiter \in Threads
       /\ SLICE \in Nat /\ SLICE >= 2

VARIABLES order, left, st
vars == <<order, left, st>>

Others  == Threads \ {Waiter}
Running == {t \in Threads : st[t] = "running"}
N       == Cardinality(Threads)

Without(t) == SelectSeq(order, LAMBDA x : x /= t)

\* The place and the slice, together: the only way to get either.
Grant(t) ==
    /\ order' = Append(Without(t), t)
    /\ left' = [left EXCEPT ![t] = SLICE]

Init ==
    /\ order \in {s \in [1 .. N -> Threads] : \A i, j \in 1 .. N : i /= j => s[i] /= s[j]}
    /\ left = [t \in Threads |-> SLICE]
    /\ st = [t \in Threads |-> IF t = Waiter THEN "ready" ELSE "asleep"]

\* The ready thread whose slice was granted first.
First(t) ==
    /\ st[t] = "ready"
    /\ \E i \in 1 .. N : /\ order[i] = t
                         /\ \A j \in 1 .. (i - 1) : st[order[j]] /= "ready"

Dispatch ==
    /\ Running = {}
    /\ \E t \in Threads :
        /\ First(t)
        /\ st' = [st EXCEPT ![t] = "running"]
        /\ left' = [left EXCEPT ![t] = IF BUGGY_SWITCH_REFILLS THEN SLICE ELSE @]
    /\ UNCHANGED order

\* A thread runs a while and sleeps. With its slice used up it is granted the next
\* one now, behind every thread that waits.
Sleep(t) ==
    /\ st[t] = "running"
    /\ st' = [st EXCEPT ![t] = "asleep"]
    /\ IF left[t] > 1 THEN /\ left' = [left EXCEPT ![t] = @ - 1]
                           /\ UNCHANGED order
       ELSE IF BUGGY_SLEEP_REFILLS THEN /\ left' = [left EXCEPT ![t] = SLICE]
                                        /\ UNCHANGED order
       ELSE Grant(t)

\* It runs on. The tick that finds the slice used up ends it.
Tick(t) ==
    /\ st[t] = "running"
    /\ IF left[t] > 1 THEN /\ left' = [left EXCEPT ![t] = @ - 1]
                           /\ UNCHANGED <<order, st>>
       ELSE /\ st' = [st EXCEPT ![t] = "ready"]
            /\ Grant(t)

Exit(t) ==
    /\ t \in Others /\ st[t] = "running"
    /\ st' = [st EXCEPT ![t] = "unborn"]
    /\ UNCHANGED <<order, left>>

Wake(t) ==
    /\ st[t] = "asleep"
    /\ st' = [st EXCEPT ![t] = "ready"]
    /\ UNCHANGED <<order, left>>

\* A thread that has never run, queued for the first time.
Born(t) ==
    /\ st[t] = "unborn"
    /\ st' = [st EXCEPT ![t] = "ready"]
    /\ IF BUGGY_NEW_GOES_FIRST
       THEN /\ order' = <<t>> \o Without(t)
            /\ left' = [left EXCEPT ![t] = SLICE]
       ELSE Grant(t)

Cpu  == Dispatch \/ \E t \in Threads : Sleep(t) \/ Tick(t) \/ Exit(t)
Next == Cpu \/ \E t \in Threads : Wake(t) \/ Born(t)

\* The CPU goes on; nobody promises anything else, a fair choice least of all.
Spec == Init /\ [][Next]_vars /\ WF_vars(Cpu)

TypeOk ==
    /\ Len(order) = N /\ {order[i] : i \in 1 .. N} = Threads
    /\ left \in [Threads -> 1 .. SLICE]
    /\ st \in [Threads -> {"ready", "running", "asleep", "unborn"}]
    /\ st[Waiter] /= "unborn"
    /\ Cardinality(Running) <= 1

\* I-8, within a band.
WaiterRuns == st[Waiter] = "ready" ~> st[Waiter] = "running"
====
