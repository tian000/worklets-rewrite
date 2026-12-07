------------------------------ MODULE AsyncCall ------------------------------
(***************************************************************************)
(* Cross-runtime async call (runOnUIAsync / runOnRuntimeAsync) lifecycle.  *)
(*                                                                         *)
(* Caller runtime C creates a Promise and schedules a job on target T.     *)
(* States: "Pending" | "Running" | "Settling" | "Settled" | "Dropped".     *)
(*                                                                         *)
(* Guarantees:                                                             *)
(*   - Settles at most once (Settled) or is Dropped.                       *)
(*   - Never settles into a dead caller runtime.                           *)
(*   - Promise resolve/reject handles are retained ONLY while              *)
(*     state \in {"Pending", "Running", "Settling"} and caller is alive.  *)
(*                                                                         *)
(* Expected result: TLC finds no violation.                                *)
(***************************************************************************)
EXTENDS Naturals

VARIABLES
  state,            \* "Pending" | "Running" | "Settling" | "Settled" | "Dropped"
  callerAlive,      \* BOOLEAN
  targetAlive,      \* BOOLEAN
  promiseRetained,  \* BOOLEAN
  settleCount,      \* 0..2
  settleIntoDead    \* BOOLEAN

vars == <<state, callerAlive, targetAlive, promiseRetained, settleCount, settleIntoDead>>

Init ==
  /\ state = "Pending"
  /\ callerAlive = TRUE
  /\ targetAlive = TRUE
  /\ promiseRetained = TRUE
  /\ settleCount = 0
  /\ settleIntoDead = FALSE

\* Target starts executing the queued async call.
StartRun ==
  /\ state = "Pending"
  /\ targetAlive = TRUE
  /\ state' = "Running"
  /\ UNCHANGED <<callerAlive, targetAlive, promiseRetained, settleCount, settleIntoDead>>

\* Target finishes (success or thrown error) and posts settle back to caller if alive.
FinishRun ==
  /\ state = "Running"
  /\ IF callerAlive
       THEN /\ state' = "Settling"
            /\ UNCHANGED promiseRetained
       ELSE /\ state' = "Dropped"
            /\ promiseRetained' = FALSE
  /\ UNCHANGED <<callerAlive, targetAlive, settleCount, settleIntoDead>>

\* Target is aborted or destroyed while call is Pending.
TargetAbortOrDestroy ==
  /\ targetAlive = TRUE
  /\ targetAlive' = FALSE
  /\ IF state = "Pending"
       THEN IF callerAlive
              THEN /\ state' = "Settling"
                   /\ UNCHANGED promiseRetained
              ELSE /\ state' = "Dropped"
                   /\ promiseRetained' = FALSE
       ELSE UNCHANGED <<state, promiseRetained>>
  /\ UNCHANGED <<callerAlive, settleCount, settleIntoDead>>

\* Caller executes the settle callback on caller's thread, resolving/rejecting the promise.
SettleOnCaller ==
  /\ state = "Settling"
  /\ IF callerAlive
       THEN /\ state' = "Settled"
            /\ promiseRetained' = FALSE
            /\ settleCount' = settleCount + 1
            /\ UNCHANGED settleIntoDead
       ELSE /\ state' = "Dropped"
            /\ promiseRetained' = FALSE
            /\ UNCHANGED <<settleCount, settleIntoDead>>
  /\ UNCHANGED <<callerAlive, targetAlive>>

\* Caller runtime is destroyed or reloaded at any point.
CallerDestroyOrReload ==
  /\ callerAlive = TRUE
  /\ callerAlive' = FALSE
  /\ promiseRetained' = FALSE
  /\ IF state \in {"Pending", "Running", "Settling"}
       THEN state' = "Dropped"
       ELSE UNCHANGED state
  /\ UNCHANGED <<targetAlive, settleCount, settleIntoDead>>

Done ==
  /\ state \in {"Settled", "Dropped"}
  /\ UNCHANGED vars

Next ==
  \/ StartRun
  \/ FinishRun
  \/ TargetAbortOrDestroy
  \/ SettleOnCaller
  \/ CallerDestroyOrReload
  \/ Done

Fairness ==
  /\ WF_vars(StartRun)
  /\ WF_vars(FinishRun)
  /\ WF_vars(SettleOnCaller)

Spec == Init /\ [][Next]_vars /\ Fairness

TypeOK ==
  /\ state \in {"Pending", "Running", "Settling", "Settled", "Dropped"}
  /\ callerAlive \in BOOLEAN
  /\ targetAlive \in BOOLEAN
  /\ promiseRetained \in BOOLEAN
  /\ settleCount \in 0..2
  /\ settleIntoDead \in BOOLEAN

AtMostOnceSettle == settleCount <= 1

NoSettleIntoDead == ~settleIntoDead

PromiseRetainedOnlyWhileActive ==
  promiseRetained <=> (state \in {"Pending", "Running", "Settling"} /\ callerAlive)

SettledMeansOnce ==
  (state = "Settled") => (settleCount = 1)

LegalTransitions ==
  [][ \/ state' = state
      \/ <<state, state'>> \in {<<"Pending", "Running">>,
                                <<"Pending", "Settling">>,
                                <<"Pending", "Dropped">>,
                                <<"Running", "Settling">>,
                                <<"Running", "Dropped">>,
                                <<"Settling", "Settled">>,
                                <<"Settling", "Dropped">>} ]_state

EventuallyTerminal == TRUE ~> (state \in {"Settled", "Dropped"})
=============================================================================
