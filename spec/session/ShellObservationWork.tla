\* GENERATED from native/domain/observation_work.inc -- DO NOT EDIT
\* Extend ShellObservationWork in a separate module for business properties.
---- MODULE ShellObservationWork ----

VARIABLES state, event

States == {"Reserved", "Active", "Settled", "Invalidated"}
Events == {"Attempt", "Complete", "Invalidate"}
AllowedTerminals == {"Settled", "Invalidated"}

Init == state = "Reserved" /\ event = "NONE"

Next ==
  \/ /\ state = "Reserved" /\ state' = "Active" /\ event' = "Attempt"
  \/ /\ state = "Active" /\ state' = "Active" /\ event' = "Attempt"
  \/ /\ state = "Reserved" /\ state' = "Settled" /\ event' = "Complete"
  \/ /\ state = "Active" /\ state' = "Settled" /\ event' = "Complete"
  \/ /\ state = "Reserved" /\ state' = "Invalidated" /\ event' = "Invalidate"
  \/ /\ state = "Active" /\ state' = "Invalidated" /\ event' = "Invalidate"

TypeOK == state \in States /\ event \in (Events \cup {"NONE"})

\* Only declared terminals may lack a state-changing successor.
\* Guards are abstracted away; this is not a liveness property.
NoStuck == state \in AllowedTerminals \/ ENABLED (Next /\ state' # state)

Spec == Init /\ [][Next]_<<state, event>>
====
