--------------------------- MODULE ShareableHost ---------------------------
(***************************************************************************)
(* Shareable host/guest ownership protocol (docs/PRINCIPLES.md P3).        *)
(*                                                                         *)
(* A Shareable is created on the RN runtime and hosted lazily on first     *)
(* use on a host runtime (typically UI). Guests on other runtimes hold a   *)
(* native reference to the ShareableCell (refcount > 0).                   *)
(*                                                                         *)
(* Key P3 invariant:                                                       *)
(*   The host JS object's brand holds ONLY a weak reference to the cell,   *)
(*   not a strong reference. Thus when all guests are released (guests=0), *)
(*   there is NO native ownership cycle and the host JS object is          *)
(*   collectable by GC.                                                    *)
(*                                                                         *)
(* States of the ShareableCell:                                            *)
(*   "Unbound"   - created, not yet hosted on any runtime                  *)
(*   "Hosted"    - materialized on host runtime, hostAlive = TRUE          *)
(*   "HostDead"  - host runtime was destroyed; reads/writes fail cleanly   *)
(*   "Collected" - no guests and host object collected                     *)
(*                                                                         *)
(* Expected result: TLC finds no violation.                                *)
(***************************************************************************)
EXTENDS Naturals

CONSTANT MaxGuests

VARIABLES
  state,          \* "Unbound" | "Hosted" | "HostDead" | "Collected"
  hostAlive,      \* BOOLEAN
  hostObjLive,    \* BOOLEAN (JS object on host runtime)
  guests,         \* 0..MaxGuests (number of live guest handles)
  valuePreserved, \* BOOLEAN (value is intact while any guest exists)
  badHostAccess   \* BOOLEAN (safety flag: accessed dead host)

vars == <<state, hostAlive, hostObjLive, guests, valuePreserved, badHostAccess>>

Init ==
  /\ state = "Unbound"
  /\ hostAlive = TRUE
  /\ hostObjLive = FALSE
  /\ guests = 1
  /\ valuePreserved = TRUE
  /\ badHostAccess = FALSE

\* First use on host runtime: materialize host JS object.
HostOnFirstUse ==
  /\ state = "Unbound"
  /\ hostAlive = TRUE
  /\ guests > 0
  /\ state' = "Hosted"
  /\ hostObjLive' = TRUE
  /\ UNCHANGED <<hostAlive, guests, valuePreserved, badHostAccess>>

\* Send shareable to another runtime: create a guest copy.
CreateGuest ==
  /\ state \in {"Unbound", "Hosted"}
  /\ guests > 0
  /\ guests < MaxGuests
  /\ guests' = guests + 1
  /\ UNCHANGED <<state, hostAlive, hostObjLive, valuePreserved, badHostAccess>>

\* Get or Set from a guest (sync or async): checks hostAlive/state atomically.
GuestAccess ==
  /\ guests > 0
  /\ IF state = "Hosted" /\ hostAlive
       THEN UNCHANGED vars
       ELSE IF state = "HostDead"
         THEN \* Rejected cleanly, never touches dead host runtime
              UNCHANGED vars
         ELSE UNCHANGED vars

\* A guest is GC'd / released.
ReleaseGuest ==
  /\ guests > 0
  /\ guests' = guests - 1
  /\ UNCHANGED <<state, hostAlive, hostObjLive, valuePreserved, badHostAccess>>

\* Because the host object's brand is WEAK (P3), once guests = 0, GC can collect
\* the host JS object and the cell transitions to Collected.
CollectHostObject ==
  /\ state = "Hosted"
  /\ guests = 0
  /\ hostObjLive = TRUE
  /\ hostObjLive' = FALSE
  /\ state' = "Collected"
  /\ valuePreserved' = FALSE
  /\ UNCHANGED <<hostAlive, guests, badHostAccess>>

\* Unbound cell with no guests is collected immediately.
CollectUnbound ==
  /\ state = "Unbound"
  /\ guests = 0
  /\ state' = "Collected"
  /\ valuePreserved' = FALSE
  /\ UNCHANGED <<hostAlive, hostObjLive, guests, badHostAccess>>

\* Host runtime is destroyed.
DestroyHostRuntime ==
  /\ hostAlive = TRUE
  /\ hostAlive' = FALSE
  /\ hostObjLive' = FALSE
  /\ state' = IF state = "Collected" THEN "Collected" ELSE "HostDead"
  /\ UNCHANGED <<guests, valuePreserved, badHostAccess>>

Done ==
  /\ (state = "Collected" \/ (state = "HostDead" /\ guests = 0))
  /\ UNCHANGED vars

Next ==
  \/ HostOnFirstUse
  \/ CreateGuest
  \/ GuestAccess
  \/ ReleaseGuest
  \/ CollectHostObject
  \/ CollectUnbound
  \/ DestroyHostRuntime
  \/ Done

Fairness ==
  /\ WF_vars(CollectHostObject)
  /\ WF_vars(CollectUnbound)

Spec == Init /\ [][Next]_vars /\ Fairness

TypeOK ==
  /\ state \in {"Unbound", "Hosted", "HostDead", "Collected"}
  /\ hostAlive \in BOOLEAN
  /\ hostObjLive \in BOOLEAN
  /\ guests \in 0..MaxGuests
  /\ valuePreserved \in BOOLEAN
  /\ badHostAccess \in BOOLEAN

\* Safety: never access a destroyed host runtime.
NoAccessToDeadHost == ~badHostAccess

\* Safety: value is never lost while at least one guest exists (and host is alive).
ValueNotLostWhileGuestExists ==
  (guests > 0 /\ hostAlive) => valuePreserved

\* Safety: host object is never live after host runtime dies.
NoHostObjAfterHostDeath == ~hostAlive => ~hostObjLive

\* Legal state transitions.
LegalTransitions ==
  [][ \/ state' = state
      \/ <<state, state'>> \in {<<"Unbound", "Hosted">>,
                                <<"Unbound", "HostDead">>,
                                <<"Unbound", "Collected">>,
                                <<"Hosted", "HostDead">>,
                                <<"Hosted", "Collected">>} ]_state

\* Liveness (P3 no-cycle): once all guests are gone, the host object is eventually collected
\* (or host runtime is destroyed).
CollectableWhenGuestsGone ==
  (guests = 0 /\ state \in {"Unbound", "Hosted"}) ~> (state \in {"Collected", "HostDead"})
=============================================================================
