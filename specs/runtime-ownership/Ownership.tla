----------------------------- MODULE Ownership ------------------------------
(***************************************************************************)
(* Exclusive runtime ownership with nested reentry and wait-for-graph      *)
(* deadlock detection (docs/PRINCIPLES.md P2 & P8).                        *)
(*                                                                         *)
(* Every JSI call into runtime r (native Reanimated access via             *)
(* GuardedRuntime, worker jobs, frame callbacks, or synchronous cross-     *)
(* runtime calls runOnUISync / runOnRuntimeSync) acquires exclusive        *)
(* ownership of r before entering JSI and releases it on exit.             *)
(*                                                                         *)
(* One state per runtime: "Idle" | "Owned" | "Destroyed".                  *)
(* Reentrancy: if thread t already owns r, Acquire increments depth[r].    *)
(* Contention: if another thread u owns r, check the wait-for graph from u *)
(* before blocking; if u transitively waits on a runtime owned by t,       *)
(* fail fast (deadlock detected) instead of blocking.                      *)
(*                                                                         *)
(* Expected result: TLC finds no violation.                                *)
(***************************************************************************)
EXTENDS Naturals, FiniteSets

CONSTANTS Threads, Runtimes, MaxDepth, MaxAcquires

None == "None"

VARIABLES
  state,      \* [Runtimes -> {"Idle", "Owned", "Destroyed"}]
  owner,      \* [Runtimes -> Threads \cup {None}]
  depth,      \* [Runtimes -> 0..MaxDepth]
  waitingOn,  \* [Threads -> Runtimes \cup {None}]
  acquires,   \* bounded total acquire attempts
  deadlocks   \* count of detected deadlocks (for observability)

vars == <<state, owner, depth, waitingOn, acquires, deadlocks>>

\* Does following owner -> waitingOn from startThread reach targetThread?
RECURSIVE Reaches(_, _, _)
Reaches(cur, target, fuel) ==
  IF cur = None \/ fuel = 0 THEN FALSE
  ELSE IF cur = target THEN TRUE
  ELSE LET r == waitingOn[cur]
       IN IF r = None THEN FALSE
          ELSE Reaches(owner[r], target, fuel - 1)

WouldDeadlock(t, r) ==
  state[r] = "Owned" /\ owner[r] # t /\ Reaches(owner[r], t, Cardinality(Threads))

Init ==
  /\ state = [r \in Runtimes |-> "Idle"]
  /\ owner = [r \in Runtimes |-> None]
  /\ depth = [r \in Runtimes |-> 0]
  /\ waitingOn = [t \in Threads |-> None]
  /\ acquires = 0
  /\ deadlocks = 0

\* Thread t attempts to acquire runtime r (sync call, native event, job, or reentry).
Acquire(t, r) ==
  /\ acquires < MaxAcquires
  /\ waitingOn[t] = None
  /\ state[r] # "Destroyed"
  /\ acquires' = acquires + 1
  /\ IF state[r] = "Idle"
       THEN /\ state' = [state EXCEPT ![r] = "Owned"]
            /\ owner' = [owner EXCEPT ![r] = t]
            /\ depth' = [depth EXCEPT ![r] = 1]
            /\ UNCHANGED <<waitingOn, deadlocks>>
       ELSE IF owner[r] = t
         THEN /\ depth[r] < MaxDepth
              /\ depth' = [depth EXCEPT ![r] = @ + 1]
              /\ UNCHANGED <<state, owner, waitingOn, deadlocks>>
         ELSE IF WouldDeadlock(t, r)
           THEN \* Fail fast without blocking.
                /\ deadlocks' = deadlocks + 1
                /\ UNCHANGED <<state, owner, depth, waitingOn>>
           ELSE \* Safe to wait: no cycle in wait-for graph.
                /\ waitingOn' = [waitingOn EXCEPT ![t] = r]
                /\ UNCHANGED <<state, owner, depth, deadlocks>>

\* Waiting thread t wakes when r becomes Idle or Destroyed.
WakeWaiter(t) ==
  /\ waitingOn[t] # None
  /\ LET r == waitingOn[t]
     IN /\ state[r] \in {"Idle", "Destroyed"}
        /\ waitingOn' = [waitingOn EXCEPT ![t] = None]
        /\ IF state[r] = "Idle"
             THEN /\ state' = [state EXCEPT ![r] = "Owned"]
                  /\ owner' = [owner EXCEPT ![r] = t]
                  /\ depth' = [depth EXCEPT ![r] = 1]
             ELSE UNCHANGED <<state, owner, depth>>
        /\ UNCHANGED <<acquires, deadlocks>>

\* Thread t releases one reentry level of runtime r.
Release(t, r) ==
  /\ waitingOn[t] = None
  /\ state[r] = "Owned"
  /\ owner[r] = t
  /\ depth[r] >= 1
  /\ IF depth[r] > 1
       THEN /\ depth' = [depth EXCEPT ![r] = @ - 1]
            /\ UNCHANGED <<state, owner, waitingOn, acquires, deadlocks>>
       ELSE /\ state' = [state EXCEPT ![r] = "Idle"]
            /\ owner' = [owner EXCEPT ![r] = None]
            /\ depth' = [depth EXCEPT ![r] = 0]
            /\ UNCHANGED <<waitingOn, acquires, deadlocks>>

\* Destroy an idle runtime.
Destroy(r) ==
  /\ state[r] = "Idle"
  /\ state' = [state EXCEPT ![r] = "Destroyed"]
  /\ UNCHANGED <<owner, depth, waitingOn, acquires, deadlocks>>

Done ==
  /\ acquires = MaxAcquires
  /\ \A t \in Threads : waitingOn[t] = None
  /\ \A r \in Runtimes : state[r] \in {"Idle", "Destroyed"}
  /\ UNCHANGED vars

Next ==
  \/ \E t \in Threads, r \in Runtimes : Acquire(t, r)
  \/ \E t \in Threads : WakeWaiter(t)
  \/ \E t \in Threads, r \in Runtimes : Release(t, r)
  \/ \E r \in Runtimes : Destroy(r)
  \/ Done

Fairness ==
  /\ \A t \in Threads, r \in Runtimes : WF_vars(Release(t, r))
  /\ \A t \in Threads : WF_vars(WakeWaiter(t))

Spec == Init /\ [][Next]_vars /\ Fairness

TypeOK ==
  /\ state \in [Runtimes -> {"Idle", "Owned", "Destroyed"}]
  /\ owner \in [Runtimes -> Threads \cup {None}]
  /\ depth \in [Runtimes -> 0..MaxDepth]
  /\ waitingOn \in [Threads -> Runtimes \cup {None}]
  /\ acquires \in 0..MaxAcquires

\* Safety: at most one thread owns any runtime, and state/owner/depth agree.
DepthAndOwnerConsistent ==
  \A r \in Runtimes :
    /\ (state[r] = "Owned") <=> (owner[r] # None /\ depth[r] >= 1)
    /\ (state[r] \in {"Idle", "Destroyed"}) <=> (owner[r] = None /\ depth[r] = 0)

\* Safety: no wait-for cycle ever exists.
NoWaitCycle ==
  \A t \in Threads :
    waitingOn[t] # None => ~Reaches(owner[waitingOn[t]], t, Cardinality(Threads))

\* Legal state transitions per runtime.
LegalTransitions ==
  [][ \A r \in Runtimes :
        state'[r] = state[r]
        \/ <<state[r], state'[r]>> \in {<<"Idle", "Owned">>,
                                        <<"Owned", "Idle">>,
                                        <<"Idle", "Destroyed">>} ]_state

\* Liveness: every waiting thread eventually wakes (acquires or observes Destroyed).
WaitersEventuallyWake ==
  \A t \in Threads : (waitingOn[t] # None) ~> (waitingOn[t] = None)
=============================================================================
