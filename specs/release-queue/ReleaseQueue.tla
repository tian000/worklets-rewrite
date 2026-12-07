---------------------------- MODULE ReleaseQueue ----------------------------
(***************************************************************************)
(* Cross-runtime handle release queue with wake coalescing (P1 & P3).      *)
(*                                                                         *)
(* Any thread may push a release item for a target runtime. The queue      *)
(* coalesces wakes so at most one wake callback is scheduled at a time.    *)
(* Draining copies items out under the lock, releases the lock, processes  *)
(* them on the owner thread, then re-checks the queue in DrainComplete.    *)
(*                                                                         *)
(* States: "Idle" | "WakeScheduled" | "Draining" | "Closed".               *)
(*                                                                         *)
(* Expected result: TLC finds no violation.                                *)
(***************************************************************************)
EXTENDS Naturals

CONSTANT MaxPushes

VARIABLES
  state,      \* "Idle" | "WakeScheduled" | "Draining" | "Closed"
  pending,    \* number of queued release items not yet taken by a drain
  inBatch,    \* number of items currently being processed outside the lock
  wakes,      \* pending wake callbacks posted to owner thread (0 or 1)
  pushes      \* bounded total push calls

vars == <<state, pending, inBatch, wakes, pushes>>

Init ==
  /\ state = "Idle"
  /\ pending = 0
  /\ inBatch = 0
  /\ wakes = 0
  /\ pushes = 0

\* Push a release item from any thread. Atomic under queue lock.
Push ==
  /\ pushes < MaxPushes
  /\ pushes' = pushes + 1
  /\ IF state = "Closed"
       THEN UNCHANGED <<state, pending, inBatch, wakes>>
       ELSE /\ pending' = pending + 1
            /\ IF state = "Idle"
                 THEN /\ state' = "WakeScheduled"
                      /\ wakes' = wakes + 1
                 ELSE UNCHANGED <<state, wakes>>
            /\ UNCHANGED inBatch

\* Owner thread receives wake, takes all pending items under lock, transitions to Draining.
DrainStart ==
  /\ state = "WakeScheduled"
  /\ wakes = 1
  /\ wakes' = 0
  /\ inBatch' = pending
  /\ pending' = 0
  /\ state' = "Draining"
  /\ UNCHANGED pushes

\* Owner thread finishes processing batch outside lock, then re-checks under lock.
DrainComplete ==
  /\ state = "Draining"
  /\ inBatch' = 0
  /\ IF pending > 0
       THEN /\ state' = "WakeScheduled"
            /\ wakes' = 1
       ELSE /\ state' = "Idle"
            /\ wakes' = 0
  /\ UNCHANGED <<pending, pushes>>

\* A wake arrives after Close (or drain finishes after Close): no-op cleanup.
DropStaleWake ==
  /\ state = "Closed"
  /\ wakes > 0
  /\ wakes' = 0
  /\ UNCHANGED <<state, pending, inBatch, pushes>>

FinishClosedBatch ==
  /\ state = "Closed"
  /\ inBatch > 0
  /\ inBatch' = 0
  /\ UNCHANGED <<state, pending, wakes, pushes>>

\* Runtime is destroyed: discard all pending releases and close the queue.
Close ==
  /\ state # "Closed"
  /\ state' = "Closed"
  /\ pending' = 0
  /\ UNCHANGED <<inBatch, wakes, pushes>>

Done ==
  /\ state = "Closed"
  /\ pending = 0
  /\ inBatch = 0
  /\ wakes = 0
  /\ UNCHANGED vars

Next ==
  \/ Push
  \/ DrainStart
  \/ DrainComplete
  \/ DropStaleWake
  \/ FinishClosedBatch
  \/ Close
  \/ Done

Fairness ==
  /\ WF_vars(DrainStart)
  /\ WF_vars(DrainComplete)
  /\ WF_vars(DropStaleWake)
  /\ WF_vars(FinishClosedBatch)

Spec == Init /\ [][Next]_vars /\ Fairness

TypeOK ==
  /\ state \in {"Idle", "WakeScheduled", "Draining", "Closed"}
  /\ pending \in 0..MaxPushes
  /\ inBatch \in 0..MaxPushes
  /\ wakes \in 0..1

\* Safety: no pushed item is ever stranded in Idle.
NoStrandedRelease ==
  (pending > 0 /\ state # "Closed") => (state \in {"WakeScheduled", "Draining"})

\* Safety: wake coalescing guarantees at most one wake in flight.
WakeCoalesced ==
  (state = "WakeScheduled") => (wakes = 1)

ClosedHasNoPending ==
  (state = "Closed") => (pending = 0)

LegalTransitions ==
  [][ \/ state' = state
      \/ <<state, state'>> \in {<<"Idle", "WakeScheduled">>,
                                <<"Idle", "Closed">>,
                                <<"WakeScheduled", "Draining">>,
                                <<"WakeScheduled", "Closed">>,
                                <<"Draining", "Idle">>,
                                <<"Draining", "WakeScheduled">>,
                                <<"Draining", "Closed">>} ]_state

\* Liveness: every pushed release is eventually drained or discarded on close.
AllReleasesHandled == (pending > 0) ~> (pending = 0)
=============================================================================
