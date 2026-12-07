------------------------------ MODULE RunLoop -------------------------------
(***************************************************************************)
(* UI runtime run-loop state machine (docs/PRINCIPLES.md P1).              *)
(*                                                                         *)
(* Coordinates:                                                            *)
(*   - Jobs (scheduleOnUI)                                                 *)
(*   - Microtasks (queueMicrotask, drained after each job / callback)      *)
(*   - Timers (setTimeout / setImmediate / setInterval)                    *)
(*   - Animation frames (requestAnimationFrame + finalizers)               *)
(*   - Halt (runtime teardown / reload)                                    *)
(*                                                                         *)
(* States:                                                                 *)
(*   "Idle"           - no callback running                                *)
(*   "RunningJob"     - executing a scheduled job or timer                 *)
(*   "DrainingMicro"  - draining microtasks after a job / rAF callback     *)
(*   "RunningFrame"   - executing rAF callbacks for the current frame      *)
(*   "RunningFinal"   - executing rAF finalizers after rAF callbacks       *)
(*   "Halted"         - terminal; no frame requested, no callbacks run     *)
(*                                                                         *)
(* Expected result: TLC finds no violation.                                *)
(***************************************************************************)
EXTENDS Naturals

CONSTANT MaxEvents

VARIABLES
  state,            \* "Idle" | "RunningJob" | "DrainingMicro" | "RunningFrame" | "RunningFinal" | "Halted"
  jobs,             \* queued jobs/timers
  microtasks,       \* queued microtasks
  rafCallbacks,     \* queued rAF callbacks
  rafFinalizers,    \* queued rAF finalizers
  frameRequested,   \* BOOLEAN: platform frame callback currently requested
  frameAfterHalt,   \* BOOLEAN: safety violation flag
  events            \* bounded external events

vars == <<state, jobs, microtasks, rafCallbacks, rafFinalizers, frameRequested, frameAfterHalt, events>>

Init ==
  /\ state = "Idle"
  /\ jobs = 0
  /\ microtasks = 0
  /\ rafCallbacks = 0
  /\ rafFinalizers = 0
  /\ frameRequested = FALSE
  /\ frameAfterHalt = FALSE
  /\ events = 0

\* Schedule a job or timer while not Halted.
EnqueueJob ==
  /\ events < MaxEvents
  /\ state # "Halted"
  /\ events' = events + 1
  /\ jobs' = jobs + 1
  /\ UNCHANGED <<state, microtasks, rafCallbacks, rafFinalizers, frameRequested, frameAfterHalt>>

\* Queue a microtask while active.
EnqueueMicrotask ==
  /\ events < MaxEvents
  /\ state # "Halted"
  /\ events' = events + 1
  /\ microtasks' = microtasks + 1
  /\ UNCHANGED <<state, jobs, rafCallbacks, rafFinalizers, frameRequested, frameAfterHalt>>

\* Register a rAF callback; requests a platform frame if not already requested and not Halted.
RequestAnimFrame ==
  /\ events < MaxEvents
  /\ state # "Halted"
  /\ events' = events + 1
  /\ rafCallbacks' = rafCallbacks + 1
  /\ frameRequested' = TRUE
  /\ UNCHANGED <<state, jobs, microtasks, rafFinalizers, frameAfterHalt>>

\* Register a rAF finalizer while not Halted.
RequestAnimFinalizer ==
  /\ events < MaxEvents
  /\ state # "Halted"
  /\ events' = events + 1
  /\ rafFinalizers' = rafFinalizers + 1
  /\ UNCHANGED <<state, jobs, microtasks, rafCallbacks, frameRequested, frameAfterHalt>>

\* Start executing a queued job when Idle.
BeginJob ==
  /\ state = "Idle"
  /\ jobs > 0
  /\ jobs' = jobs - 1
  /\ state' = "RunningJob"
  /\ UNCHANGED <<microtasks, rafCallbacks, rafFinalizers, frameRequested, frameAfterHalt, events>>

\* Finish job -> drain microtasks if any, else Idle.
EndJob ==
  /\ state = "RunningJob"
  /\ state' = IF microtasks > 0 THEN "DrainingMicro" ELSE "Idle"
  /\ UNCHANGED <<jobs, microtasks, rafCallbacks, rafFinalizers, frameRequested, frameAfterHalt, events>>

\* Drain one microtask; return to Idle when empty.
DrainOneMicrotask ==
  /\ state = "DrainingMicro"
  /\ microtasks > 0
  /\ microtasks' = microtasks - 1
  /\ state' = IF microtasks = 1 THEN "Idle" ELSE "DrainingMicro"
  /\ UNCHANGED <<jobs, rafCallbacks, rafFinalizers, frameRequested, frameAfterHalt, events>>

\* Platform frame tick arrives when Idle and a frame was requested.
BeginFrame ==
  /\ state = "Idle"
  /\ frameRequested = TRUE
  /\ frameRequested' = FALSE
  /\ state' = "RunningFrame"
  /\ UNCHANGED <<jobs, microtasks, rafCallbacks, rafFinalizers, frameAfterHalt, events>>

\* Run rAF callbacks; when done, transition to RunningFinal if finalizers exist,
\* else DrainingMicro if microtasks exist, else Idle.
EndFrameCallbacks ==
  /\ state = "RunningFrame"
  /\ rafCallbacks' = 0
  /\ state' = IF rafFinalizers > 0 THEN "RunningFinal"
              ELSE IF microtasks > 0 THEN "DrainingMicro"
              ELSE "Idle"
  /\ UNCHANGED <<jobs, microtasks, rafFinalizers, frameRequested, frameAfterHalt, events>>

\* Run rAF finalizers AFTER all rAF callbacks; then drain microtasks or return to Idle.
EndFrameFinalizers ==
  /\ state = "RunningFinal"
  /\ rafFinalizers' = 0
  /\ state' = IF microtasks > 0 THEN "DrainingMicro" ELSE "Idle"
  /\ UNCHANGED <<jobs, microtasks, rafCallbacks, frameRequested, frameAfterHalt, events>>

\* Halt the run loop (only from Idle, or after current callback completes).
Halt ==
  /\ state = "Idle"
  /\ state' = "Halted"
  /\ jobs' = 0
  /\ microtasks' = 0
  /\ rafCallbacks' = 0
  /\ rafFinalizers' = 0
  /\ frameRequested' = FALSE
  /\ UNCHANGED <<frameAfterHalt, events>>

Done ==
  /\ state = "Halted"
  /\ UNCHANGED vars

Next ==
  \/ EnqueueJob
  \/ EnqueueMicrotask
  \/ RequestAnimFrame
  \/ RequestAnimFinalizer
  \/ BeginJob
  \/ EndJob
  \/ DrainOneMicrotask
  \/ BeginFrame
  \/ EndFrameCallbacks
  \/ EndFrameFinalizers
  \/ Halt
  \/ Done

Fairness ==
  /\ WF_vars(EndJob)
  /\ WF_vars(DrainOneMicrotask)
  /\ WF_vars(EndFrameCallbacks)
  /\ WF_vars(EndFrameFinalizers)

Spec == Init /\ [][Next]_vars /\ Fairness

TypeOK ==
  /\ state \in {"Idle", "RunningJob", "DrainingMicro", "RunningFrame", "RunningFinal", "Halted"}
  /\ jobs \in 0..MaxEvents
  /\ microtasks \in 0..MaxEvents
  /\ rafCallbacks \in 0..MaxEvents
  /\ rafFinalizers \in 0..MaxEvents
  /\ frameRequested \in BOOLEAN
  /\ frameAfterHalt \in BOOLEAN

\* Safety: no frame is ever requested while Halted.
NoFrameRequestedAfterHalt ==
  state = "Halted" => (~frameRequested /\ jobs = 0 /\ microtasks = 0 /\ rafCallbacks = 0 /\ rafFinalizers = 0)

\* Safety: finalizers only run after rAF callbacks for that frame have cleared.
FinalizersRunAfterCallbacks ==
  state = "RunningFinal" => rafCallbacks = 0

\* Legal state transitions.
LegalTransitions ==
  [][ \/ state' = state
      \/ <<state, state'>> \in {<<"Idle", "RunningJob">>,
                                <<"Idle", "RunningFrame">>,
                                <<"Idle", "Halted">>,
                                <<"RunningJob", "DrainingMicro">>,
                                <<"RunningJob", "Idle">>,
                                <<"DrainingMicro", "Idle">>,
                                <<"RunningFrame", "RunningFinal">>,
                                <<"RunningFrame", "DrainingMicro">>,
                                <<"RunningFrame", "Idle">>,
                                <<"RunningFinal", "DrainingMicro">>,
                                <<"RunningFinal", "Idle">>} ]_state

\* Liveness: any active callback phase eventually returns to Idle.
ActivePhaseReturnsToIdle ==
  (state \in {"RunningJob", "DrainingMicro", "RunningFrame", "RunningFinal"}) ~> (state = "Idle")
=============================================================================
