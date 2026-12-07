------------------------------- MODULE Lifecycle -------------------------------
(***************************************************************************)
(* A worker runtime's lifecycle as an explicit state machine: one          *)
(* `state` variable, changed only by transitions that each happen under    *)
(* the runtime's one lifecycle lock. "May I schedule?" and "enqueue" are   *)
(* one transition, so there is no window between the check and the act.    *)
(* (With separate flags, a schedule() that checked before a concurrent     *)
(* teardown() can start a thread after the runtime was destroyed.)         *)
(* This is the shape docs/PRINCIPLES.md asks for (P1); the C++ mirrors it  *)
(* with an enum class, a transition function that asserts legality, and    *)
(* derived predicates instead of flags.                                    *)
(*                                                                         *)
(*   Created --schedule--> Running --teardown--> Stopping --> Destroyed    *)
(*   Created --teardown (no thread)-----------------------> Destroyed      *)
(*                                                                         *)
(* Expected result: TLC finds no violation; every behaviour ends with the  *)
(* thread (if any) exited and the state Destroyed.                         *)
(***************************************************************************)
EXTENDS Naturals

CONSTANT MaxJobs

VARIABLES
  state,      \* "Created" | "Running" | "Stopping" | "Destroyed"
  thread,     \* "none" | "running" | "exited"
  jobs,
  schedules   \* schedule() calls made so far (bounded for the model)

vars == <<state, thread, jobs, schedules>>

Init == state = "Created" /\ thread = "none" /\ jobs = 0 /\ schedules = 0

\* schedule(): one transition. Accepted only in Created/Running; starts the
\* thread on first use. Rejected (job dropped) in any other state.
Schedule ==
  /\ schedules < MaxJobs
  /\ schedules' = schedules + 1
  /\ IF state \in {"Created", "Running"}
       THEN /\ jobs' = jobs + 1
            /\ state' = "Running"
            /\ thread' = IF thread = "none" THEN "running" ELSE thread
       ELSE UNCHANGED <<state, thread, jobs>>

\* teardown(): one transition. With a thread, the thread finishes the job
\* (Stopping); without one, the runtime is destroyed right here.
Teardown ==
  /\ state \in {"Created", "Running"}
  /\ jobs' = 0
  /\ state' = IF thread = "running" THEN "Stopping" ELSE "Destroyed"
  /\ UNCHANGED <<thread, schedules>>

\* The worker thread: run queued jobs while Running; in Stopping, destroy the
\* JS state and exit. It never sees a state it was not designed for.
WorkerRun ==
  /\ thread = "running" /\ state = "Running" /\ jobs > 0
  /\ jobs' = jobs - 1
  /\ UNCHANGED <<state, thread, schedules>>

WorkerStop ==
  /\ thread = "running" /\ state = "Stopping"
  /\ state' = "Destroyed" /\ thread' = "exited"
  /\ UNCHANGED <<jobs, schedules>>

\* Terminal: a destroyed runtime does nothing more (lets TLC tell termination from deadlock).
Done == state = "Destroyed" /\ thread # "running" /\ UNCHANGED vars

Next == Schedule \/ Teardown \/ WorkerRun \/ WorkerStop \/ Done

Spec == Init /\ [][Next]_vars /\ WF_vars(WorkerStop)

TypeOK ==
  /\ state \in {"Created", "Running", "Stopping", "Destroyed"}
  /\ thread \in {"none", "running", "exited"}
  /\ jobs \in 0..MaxJobs

\* Safety: a destroyed runtime has no running thread and no queued work.
NoOrphanThread == state = "Destroyed" => (thread # "running" /\ jobs = 0)

\* Legal transitions only (what the C++ transition function asserts).
LegalTransitions ==
  [][ \/ state' = state
      \/ <<state, state'>> \in {<<"Created", "Running">>, <<"Created", "Destroyed">>,
                                <<"Running", "Stopping">>, <<"Running", "Destroyed">>,
                                <<"Stopping", "Destroyed">>} ]_state

\* Liveness: once teardown starts, the runtime ends up destroyed.
TeardownCompletes == (state = "Stopping") ~> (state = "Destroyed")
=============================================================================
