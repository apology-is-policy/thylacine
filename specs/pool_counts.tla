---------------------------- MODULE pool_counts ----------------------------
(***************************************************************************)
(* What the pool's two counts say while pages come and go (mm/phys.c).     *)
(*                                                                         *)
(* Every page of a user is charged to the pool. Of those, a cache's are    *)
(* spare: it gives them back when asked, so they are in nobody's way. Two  *)
(* go by the difference. Somebody who was refused asks whether a give-back *)
(* can help at all, and is told no if what is left without the spare pages *)
(* is too little. A look at the pool tells a program what it may still     *)
(* have. How the look's level is told is pressure.tla's.                   *)
(*                                                                         *)
(* Both counts are one word. A cache's page moves both halves in one step. *)
(*                                                                         *)
(* WHAT THIS PINS                                                          *)
(*                                                                         *)
(*   NotRefused          nobody is told no who had room without the spare  *)
(*                       pages at every moment since he asked.             *)
(*   NoMoreThanThereIs   the difference is never less than what programs   *)
(*                       have, so a look never promises a page too many.   *)
(*                                                                         *)
(* THE BUG                                                                 *)
(*                                                                         *)
(*   BUGGY_TWO_WORDS     each count has a word of its own, and a page is   *)
(*                       between them for a moment: counted as spare and   *)
(*                       not charged yet on its way in, charged and no     *)
(*                       longer spare on its way out. Whoever is told no   *)
(*                       waits for the give-backs under way and asks once  *)
(*                       more. That is not enough: another page can be     *)
(*                       there by then. A look is one page too high while  *)
(*                       a page comes in. Even one who reads both words in *)
(*                       one step is wrong, as here.                       *)
(***************************************************************************)
EXTENDS Naturals, FiniteSets

CONSTANTS
    POOL,           \* its size
    MOVERS,         \* sessions and files that end, read, and give back; and programs
    MOVES,          \* how often, together
    ASKS,           \* how many questions
    BUGGY_TWO_WORDS

VARIABLES
    charged, spare, \* the word
    had,            \* what programs have: neither a cache's nor on its way from one
    m,              \* each mover: "idle", or between two words "in" or "out"
    moves,
    a,              \* who was refused: "idle", "waits", "again", "yes" or "no"
    on,             \* the give-backs that he waits for
    could,          \* he had room without the spare pages, from his question on
    asks

vars == <<charged, spare, had, m, moves, a, on, could, asks>>

Taken == IF charged > spare THEN charged - spare ELSE 0
Fits  == Taken + 1 <= POOL
Room(n) == n + 1 <= POOL

Init ==
    /\ charged = 0 /\ spare = 0 /\ had = 0 /\ moves = 0
    /\ m = [i \in MOVERS |-> "idle"]
    /\ a = "idle" /\ on = {} /\ could = TRUE /\ asks = 0

\* What programs have changes, and with it whether he who asks still has room.
Has(n) == had' = n /\ could' = (could /\ Room(n))

(***************************************************************************)
(* A program's page: pool_charge and pool_uncharge.                        *)
(***************************************************************************)
Program(i) ==
    /\ m[i] = "idle" /\ moves < MOVES /\ moves' = moves + 1
    /\ \/ charged < POOL /\ charged' = charged + 1 /\ Has(had + 1)
       \/ had > 0 /\ charged' = charged - 1 /\ Has(had - 1)
    /\ UNCHANGED <<spare, m, a, on, asks>>

(***************************************************************************)
(* capacity_spare_moved: an image gets its first user or loses its last.   *)
(***************************************************************************)
\* Under BUGGY_TWO_WORDS: counted as spare and not charged yet, so nobody's to give or to use.
Coming == Cardinality({i \in MOVERS : m[i] = "in"})

Image(i) ==
    /\ m[i] = "idle" /\ moves < MOVES /\ moves' = moves + 1
    /\ \/ \E n \in 1..had   : spare' = spare + n /\ Has(had - n)
       \/ \E n \in 1..spare : n + Coming <= spare /\ spare' = spare - n /\ Has(had + n)
    /\ UNCHANGED <<charged, m, a, on, asks>>

(***************************************************************************)
(* A cache's page comes (alloc_user_cache_page) or goes, in a give-back's  *)
(* step (capacity_step_begin).                                             *)
(***************************************************************************)
Cache(i) ==
    /\ m[i] = "idle" /\ moves < MOVES /\ moves' = moves + 1
    /\ \/ /\ charged < POOL
          /\ spare' = spare + 1
          /\ IF BUGGY_TWO_WORDS THEN m' = [m EXCEPT ![i] = "in"] /\ UNCHANGED charged
             ELSE charged' = charged + 1 /\ UNCHANGED m
       \/ /\ spare > Coming
          /\ spare' = spare - 1
          /\ IF BUGGY_TWO_WORDS THEN m' = [m EXCEPT ![i] = "out"] /\ UNCHANGED charged
             ELSE charged' = charged - 1 /\ UNCHANGED m
    /\ UNCHANGED <<had, a, on, could, asks>>

\* The other word. A page for which there is no room any more is counted off again.
Second(i) ==
    /\ m[i] # "idle" /\ m' = [m EXCEPT ![i] = "idle"]
    /\ IF m[i] = "out" THEN charged' = charged - 1 /\ UNCHANGED spare
       ELSE IF charged < POOL THEN charged' = charged + 1 /\ UNCHANGED spare
       ELSE spare' = spare - 1 /\ UNCHANGED charged
    /\ on' = on \ {i}
    /\ UNCHANGED <<had, moves, a, could, asks>>

(***************************************************************************)
(* give_back_helps.                                                        *)
(***************************************************************************)
Ask ==
    /\ a \in {"idle", "yes", "no"} /\ asks < ASKS /\ asks' = asks + 1
    /\ could' = Room(had)
    /\ a' = IF Fits THEN "yes" ELSE IF BUGGY_TWO_WORDS THEN "waits" ELSE "no"
    /\ on' = IF a' = "waits" THEN {i \in MOVERS : m[i] = "out"} ELSE {}
    /\ UNCHANGED <<charged, spare, had, m, moves>>

\* Under BUGGY_TWO_WORDS: behind the give-backs that were under way (steps_under_way_end).
Again ==
    /\ a = "waits" /\ on = {}
    /\ a' = IF Fits THEN "yes" ELSE "no"
    /\ UNCHANGED <<charged, spare, had, m, moves, on, could, asks>>

Next == Ask \/ Again \/ \E i \in MOVERS : Program(i) \/ Image(i) \/ Cache(i) \/ Second(i)

Spec == Init /\ [][Next]_vars

TypeOk ==
    /\ charged \in 0..POOL /\ spare \in 0..(POOL + 1) /\ had \in 0..POOL
    /\ m \in [MOVERS -> {"idle", "in", "out"}] /\ a \in {"idle", "waits", "yes", "no"} /\ on \subseteq MOVERS

\* Said of the moment of the answer: what comes after it changes `could`, not the answer.
NotRefused == ~(a = "no" /\ could)
NoMoreThanThereIs == Taken >= had

\* Red on purpose: a full pool, half of it spare, in which he who asks was told yes.
Reached == ~(a = "yes" /\ charged = POOL /\ spare > 0 /\ asks = ASKS)
=============================================================================
