\* GENERATED from native/domain/observation_delivery.inc -- DO NOT EDIT
\* Extend ShellObservationDelivery in a separate module for business properties.
---- MODULE ShellObservationDelivery ----

VARIABLES state, event

States == {"Pending", "Prepared", "Claimed", "Committed", "Failed", "Acknowledged", "Retired"}
Events == {"Prepare", "Claim", "Abandon", "Commit", "Fail", "Acknowledge", "Retire"}
AllowedTerminals == {"Acknowledged", "Failed", "Retired"}

Init == state = "Pending" /\ event = "NONE"

Next ==
  \/ /\ state = "Pending" /\ state' = "Prepared" /\ event' = "Prepare"
  \/ /\ state = "Prepared" /\ state' = "Claimed" /\ event' = "Claim"
  \/ /\ state = "Claimed" /\ state' = "Prepared" /\ event' = "Abandon"
  \/ /\ state = "Claimed" /\ state' = "Committed" /\ event' = "Commit"
  \/ /\ state = "Claimed" /\ state' = "Failed" /\ event' = "Fail"
  \/ /\ state = "Committed" /\ state' = "Acknowledged" /\ event' = "Acknowledge"
  \/ /\ state = "Pending" /\ state' = "Retired" /\ event' = "Retire"
  \/ /\ state = "Prepared" /\ state' = "Retired" /\ event' = "Retire"
  \/ /\ state = "Claimed" /\ state' = "Retired" /\ event' = "Retire"
  \/ /\ state = "Failed" /\ state' = "Retired" /\ event' = "Retire"
  \/ /\ state = "Acknowledged" /\ state' = "Retired" /\ event' = "Retire"

TypeOK == state \in States /\ event \in (Events \cup {"NONE"})

\* Only declared terminals may lack a state-changing successor.
\* Guards are abstracted away; this is not a liveness property.
NoStuck == state \in AllowedTerminals \/ ENABLED (Next /\ state' # state)

Spec == Init /\ [][Next]_<<state, event>>
====
