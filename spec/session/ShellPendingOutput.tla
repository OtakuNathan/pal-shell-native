\* GENERATED from native/domain/pending_output.inc -- DO NOT EDIT
\* Extend ShellPendingOutput in a separate module for business properties.
---- MODULE ShellPendingOutput ----

VARIABLES state, event

States == {"Staged", "Ready", "Delivered", "Retired"}
Events == {"Prepare", "Fail", "RecordDelivery", "Commit", "Retire"}
AllowedTerminals == {"Retired"}

Init == state = "Staged" /\ event = "NONE"

Next ==
  \/ /\ state = "Staged" /\ state' = "Ready" /\ event' = "Prepare"
  \/ /\ state = "Ready" /\ state' = "Ready" /\ event' = "Prepare"
  \/ /\ state = "Delivered" /\ state' = "Delivered" /\ event' = "Prepare"
  \/ /\ state = "Staged" /\ state' = "Ready" /\ event' = "Fail"
  \/ /\ state = "Ready" /\ state' = "Ready" /\ event' = "Fail"
  \/ /\ state = "Delivered" /\ state' = "Delivered" /\ event' = "Fail"
  \/ /\ state = "Staged" /\ state' = "Delivered" /\ event' = "RecordDelivery"
  \/ /\ state = "Ready" /\ state' = "Delivered" /\ event' = "RecordDelivery"
  \/ /\ state = "Delivered" /\ state' = "Delivered" /\ event' = "RecordDelivery"
  \/ /\ state = "Ready" /\ state' = "Delivered" /\ event' = "Commit"
  \/ /\ state = "Delivered" /\ state' = "Delivered" /\ event' = "Commit"
  \/ /\ state = "Staged" /\ state' = "Retired" /\ event' = "Retire"
  \/ /\ state = "Ready" /\ state' = "Retired" /\ event' = "Retire"
  \/ /\ state = "Delivered" /\ state' = "Retired" /\ event' = "Retire"

TypeOK == state \in States /\ event \in (Events \cup {"NONE"})

\* Only declared terminals may lack a state-changing successor.
\* Guards are abstracted away; this is not a liveness property.
NoStuck == state \in AllowedTerminals \/ ENABLED (Next /\ state' # state)

Spec == Init /\ [][Next]_<<state, event>>
====
