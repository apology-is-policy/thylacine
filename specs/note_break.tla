----------------------------- MODULE note_break -----------------------------
(* A thread that is to be cancelled looks at a flag and then waits; the note that tells it
   may come between the two. SYS_NOTED's third answer, NINTR (operator vote 233): the
   interrupted code's next system call does not wait. kernel/notes.c: notes_noted_break,
   notes_break_enter, notes_handler_mask_enter, notes_noted_restore, thread_wait_breaks,
   notes_call_unwound_eintr; the C library: __syscall_cp_c and its handler of `threadint`.

   One thread goes once through one cancellation point whose wait nothing but a note ends
   (DATA adds what it waits for), and then makes one plain call. Another thread sets the
   flag and posts `int`; `Usrs` other notes come at any time, and their handler makes one
   call of its own. A note is delivered at any EL0 instruction, one handler at a time; both
   rows say SA_RESTART. One action is one step in EL0, or one call's entry, or its tail. *)
EXTENDS Naturals, FiniteSets
CONSTANTS Usrs, DATA,
          NCONT_ONLY,        \* the handler knows no third answer
          SPENT_ON_HANDLER,  \* another handler's own call uses the promise up
          FORGOTTEN,         \* another handler's delivery drops it
          REISSUED,          \* a call that must not wait is issued again for another note
          NOT_CLEARED        \* the library leaves the flag up behind its call
VARIABLES pc, cancel, posted, pend, usrs, brk, sav, hand, called, res, wrong
vars == <<pc, cancel, posted, pend, usrs, brk, sav, hand, called, res, wrong>>

Pcs   == {"idle", "cp", "looked", "waits", "returned", "cpoff", "plain", "done", "cancelled"}
El0   == {"idle", "cp", "looked", "returned", "cpoff", "plain"}
InCp  == {"cp", "looked", "returned"}       \* the library's own word: self->cp is set
Brks  == {"no", "next", "now"}
Enter(b) == IF b = "next" THEN "now" ELSE "no"      \* every call's entry

TypeOK == /\ pc \in Pcs /\ cancel \in BOOLEAN /\ posted \in BOOLEAN
          /\ pend \subseteq {"int", "usr"} /\ usrs \in 0..Usrs
          /\ brk \in Brks /\ sav \in BOOLEAN /\ hand \in {"none", "int", "usr"}
          /\ called \in BOOLEAN /\ res \in {"none", "eintr", "ok"}
          /\ wrong \subseteq {"handler", "plain"}

Init == /\ pc = "idle" /\ cancel = FALSE /\ posted = FALSE /\ pend = {} /\ usrs = Usrs
        /\ brk = "no" /\ sav = FALSE /\ hand = "none" /\ called = FALSE /\ res = "none"
        /\ wrong = {}

-----------------------------------------------------------------------------
\* Delivery (both arms go through notes_handler_mask_enter), here with the note and the
\* place it comes back to, so that a call's tail can use it too.
Handle(n, back, b) ==
    /\ hand' = n /\ called' = FALSE /\ pc' = back
    /\ pend' = pend \ {n}
    /\ sav' = (b = "next" /\ ~FORGOTTEN /\ ~SPENT_ON_HANDLER)
    /\ brk' = IF SPENT_ON_HANDLER THEN b ELSE "no"

Deliver == /\ hand = "none" /\ pc \in El0
           /\ \E n \in pend : Handle(n, pc, brk)
           /\ UNCHANGED <<cancel, posted, usrs, res, wrong>>

\* The usr handler's own call: it may wait.
HandlerCalls == /\ hand = "usr" /\ ~called
                /\ called' = TRUE /\ brk' = Enter(brk)
                /\ wrong' = IF Enter(brk) = "now" THEN wrong \cup {"handler"} ELSE wrong
                /\ UNCHANGED <<pc, cancel, posted, pend, usrs, sav, hand, res>>

Answers == /\ hand = "int" \/ (hand = "usr" /\ called)
           /\ brk' = IF hand = "int" /\ cancel /\ pc \in InCp /\ ~NCONT_ONLY THEN "next"
                     ELSE IF sav THEN "next"
                     ELSE IF SPENT_ON_HANDLER THEN Enter(brk) ELSE "no"
           /\ hand' = "none" /\ sav' = FALSE
           /\ UNCHANGED <<pc, cancel, posted, pend, usrs, called, res, wrong>>

-----------------------------------------------------------------------------
\* The thread, when no handler runs in it.
Begin == /\ hand = "none" /\ pc = "idle" /\ pc' = "cp"
         /\ UNCHANGED <<cancel, posted, pend, usrs, brk, sav, hand, called, res, wrong>>
Look  == /\ hand = "none" /\ pc = "cp"
         /\ pc' = IF cancel THEN "cancelled" ELSE "looked"
         /\ UNCHANGED <<cancel, posted, pend, usrs, brk, sav, hand, called, res, wrong>>
Svc   == /\ hand = "none" /\ pc = "looked" /\ pc' = "waits" /\ brk' = Enter(brk)
         /\ UNCHANGED <<cancel, posted, pend, usrs, sav, hand, called, res, wrong>>

\* In the wait. A promised call answers at once and is not issued again, whichever note is
\* there; else a note unwinds it, the call is set back over its svc, and the handler runs.
Breaks == /\ pc = "waits" /\ brk = "now" /\ ~(REISSUED /\ pend # {})
          /\ pc' = "returned" /\ res' = "eintr"
          /\ UNCHANGED <<cancel, posted, pend, usrs, brk, sav, hand, called, wrong>>
Unwinds == /\ pc = "waits" /\ (brk # "now" \/ REISSUED)
           /\ \E n \in pend : Handle(n, "looked", "no")
           /\ UNCHANGED <<cancel, posted, usrs, res, wrong>>
Data  == /\ DATA /\ pc = "waits"                    \* data wins over a note, and over a promise
         /\ pc' = "returned" /\ res' = "ok"
         /\ UNCHANGED <<cancel, posted, pend, usrs, brk, sav, hand, called, wrong>>

\* Behind the call: cancelled if it was for that; else the library's word goes, and, with
\* the flag up, a call that never waits uses up a promise that came too late.
Return == /\ hand = "none" /\ pc = "returned"
          /\ pc' = IF res = "eintr" /\ cancel THEN "cancelled" ELSE "cpoff"
          /\ UNCHANGED <<cancel, posted, pend, usrs, brk, sav, hand, called, res, wrong>>
Clear == /\ hand = "none" /\ pc = "cpoff" /\ pc' = "plain"
         /\ brk' = IF cancel /\ ~NOT_CLEARED THEN Enter(brk) ELSE brk
         /\ UNCHANGED <<cancel, posted, pend, usrs, sav, hand, called, res, wrong>>
Plain == /\ hand = "none" /\ pc = "plain" /\ pc' = "done" /\ brk' = Enter(brk)
         /\ wrong' = IF Enter(brk) = "now" THEN wrong \cup {"plain"} ELSE wrong
         /\ UNCHANGED <<cancel, posted, pend, usrs, sav, hand, called, res>>

-----------------------------------------------------------------------------
\* pthread_cancel: the flag, then the note.
Flag == /\ ~cancel /\ cancel' = TRUE
        /\ UNCHANGED <<pc, posted, pend, usrs, brk, sav, hand, called, res, wrong>>
Post == /\ cancel /\ ~posted /\ posted' = TRUE /\ pend' = pend \cup {"int"}
        /\ UNCHANGED <<pc, cancel, usrs, brk, sav, hand, called, res, wrong>>
Usr  == /\ usrs > 0 /\ usrs' = usrs - 1 /\ pend' = pend \cup {"usr"}
        /\ UNCHANGED <<pc, cancel, posted, brk, sav, hand, called, res, wrong>>

Thread == Begin \/ Look \/ Svc \/ Breaks \/ Unwinds \/ Return \/ Clear \/ Plain
Next   == Thread \/ Deliver \/ HandlerCalls \/ Answers \/ Data \/ Flag \/ Post \/ Usr
Spec   == /\ Init /\ [][Next]_vars
          /\ WF_vars(Thread) /\ WF_vars(HandlerCalls) /\ WF_vars(Answers) /\ WF_vars(Deliver)
          /\ WF_vars(Post)

-----------------------------------------------------------------------------
\* Whoever is cancelled does not wait for ever.
Ends == cancel ~> (pc \in {"cancelled", "done"})
\* A handler of another note, and the program's next plain call, wait as they always did.
HandlerWaits == "handler" \notin wrong
PlainWaits   == "plain" \notin wrong
\* Nobody is told EINTR who is not being cancelled.
OnlyIfCancelled == res = "eintr" => cancel
=============================================================================
