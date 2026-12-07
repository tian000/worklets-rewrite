--------------------------- MODULE RuntimeLifecycle ---------------------------
(***************************************************************************)
(* Unified lifecycle state machine for all three runtime variants:         *)
(* Worker (owns a dedicated thread), UI (platform main thread), and        *)
(* RN (React Native JS thread).                                            *)
(*                                                                         *)
(* One enum state: "Created" | "Running" | "Stopping" | "Destroyed".       *)
(* Derived predicates:                                                     *)
(*   IsAlive(s)     == s \in {"Created", "Running"}                        *)
(*   AcceptsJobs(s) == s \in {"Created", "Running"}                        *)
(*                                                                         *)
(* Check-then-act is a single atomic transition under the lifecycle lock:  *)
(*   - Worker Schedule in Created atomically starts the thread and         *)
(*     transitions Created -> Running.                                     *)
(*   - UI/RN Start transitions Created -> Running.                         *)
(*   - Abort or Teardown in Created transitions directly to Destroyed.     *)
(*   - Abort or Teardown in Running transitions to Stopping if a worker    *)
(*     thread is running or a host callback is in-flight; otherwise        *)
(*     directly to Destroyed.                                              *)
(*   - Worker/Host completion in Stopping transitions to Destroyed.        *)
(*                                                                         *)
(* Expected result: TLC finds no violation.                                *)
(***************************************************************************)
EXTENDS Naturals

CONSTANTS MaxJobs, Kinds

VARIABLES
  kind,       \* "Worker" | "UI" | "RN"
  state,      \* "Created" | "Running" | "Stopping" | "Destroyed"
  thread,     \* "none" | "running" | "exited" (Worker only; "none" for UI/RN)
  jobs,       \* queued jobs
  inFlight,   \* 0 or 1: host callback currently executing (UI/RN) or worker job
  schedules   \* bounded schedule calls

vars == <<kind, state, thread, jobs, inFlight, schedules>>

IsAlive == state \in {"Created", "Running"}
AcceptsJobs == state \in {"Created", "Running"}

Init ==
  /\ kind \in Kinds
  /\ state = "Created"
  /\ thread = "none"
  /\ jobs = 0
  /\ inFlight = 0
  /\ schedules = 0

\* UI/RN explicit start (install globals & attach to host thread).
StartHost ==
  /\ kind \in {"UI", "RN"}
  /\ state = "Created"
  /\ state' = "Running"
  /\ UNCHANGED <<kind, thread, jobs, inFlight, schedules>>

\* Schedule a job. Atomic check-then-act.
Schedule ==
  /\ schedules < MaxJobs
  /\ schedules' = schedules + 1
  /\ IF kind = "Worker"
       THEN IF AcceptsJobs
              THEN /\ jobs' = jobs + 1
                   /\ state' = "Running"
                   /\ thread' = IF thread = "none" THEN "running" ELSE thread
                   /\ UNCHANGED <<kind, inFlight>>
              ELSE UNCHANGED <<kind, state, thread, jobs, inFlight>>
       ELSE IF state = "Running"
              THEN /\ jobs' = jobs + 1
                   /\ UNCHANGED <<kind, state, thread, inFlight>>
              ELSE UNCHANGED <<kind, state, thread, jobs, inFlight>>

\* Worker thread begins executing a queued job.
WorkerBeginJob ==
  /\ kind = "Worker"
  /\ thread = "running"
  /\ state = "Running"
  /\ jobs > 0
  /\ inFlight = 0
  /\ jobs' = jobs - 1
  /\ inFlight' = 1
  /\ UNCHANGED <<kind, state, thread, schedules>>

\* Host thread (UI/RN) begins executing a queued job.
HostBeginJob ==
  /\ kind \in {"UI", "RN"}
  /\ state = "Running"
  /\ jobs > 0
  /\ inFlight = 0
  /\ jobs' = jobs - 1
  /\ inFlight' = 1
  /\ UNCHANGED <<kind, state, thread, schedules>>

\* Active job finishes. If Stopping and UI/RN, last in-flight job completes destruction.
FinishJob ==
  /\ inFlight = 1
  /\ inFlight' = 0
  /\ IF kind \in {"UI", "RN"} /\ state = "Stopping"
       THEN state' = "Destroyed"
       ELSE UNCHANGED state
  /\ UNCHANGED <<kind, thread, jobs, schedules>>

\* Abort (worker) or Teardown (any variant). Atomic check-then-act.
AbortOrTeardown ==
  /\ IsAlive
  /\ jobs' = 0
  /\ IF kind = "Worker"
       THEN state' = IF thread = "running" THEN "Stopping" ELSE "Destroyed"
       ELSE state' = IF inFlight = 1 THEN "Stopping" ELSE "Destroyed"
  /\ UNCHANGED <<kind, thread, inFlight, schedules>>

\* Worker thread observes Stopping once no job is in flight, destroys JS state, and exits.
WorkerStop ==
  /\ kind = "Worker"
  /\ thread = "running"
  /\ state = "Stopping"
  /\ inFlight = 0
  /\ state' = "Destroyed"
  /\ thread' = "exited"
  /\ UNCHANGED <<kind, jobs, inFlight, schedules>>

Done ==
  /\ state = "Destroyed"
  /\ thread # "running"
  /\ inFlight = 0
  /\ UNCHANGED vars

Next ==
  \/ StartHost
  \/ Schedule
  \/ WorkerBeginJob
  \/ HostBeginJob
  \/ FinishJob
  \/ AbortOrTeardown
  \/ WorkerStop
  \/ Done

Spec == Init /\ [][Next]_vars /\ WF_vars(FinishJob) /\ WF_vars(WorkerStop)

TypeOK ==
  /\ kind \in Kinds
  /\ state \in {"Created", "Running", "Stopping", "Destroyed"}
  /\ thread \in {"none", "running", "exited"}
  /\ jobs \in 0..MaxJobs
  /\ inFlight \in 0..1

NoOrphanThread ==
  state = "Destroyed" => (thread # "running" /\ jobs = 0 /\ inFlight = 0)

NoJobStartedAfterDestroy ==
  state = "Destroyed" => (inFlight = 0 /\ jobs = 0)

HostNeverHasWorkerThread ==
  kind \in {"UI", "RN"} => thread = "none"

LegalTransitions ==
  [][ \/ state' = state
      \/ <<state, state'>> \in {<<"Created", "Running">>,
                                <<"Created", "Destroyed">>,
                                <<"Running", "Stopping">>,
                                <<"Running", "Destroyed">>,
                                <<"Stopping", "Destroyed">>} ]_state

TeardownCompletes == (state = "Stopping") ~> (state = "Destroyed")
=============================================================================
