\* GENERATED from native/domain/slot_transport.inc -- DO NOT EDIT
\* Extend ShellSlotTransport in a separate module for business properties.
---- MODULE ShellSlotTransport ----

VARIABLES state, event

States == {"Closed", "Open", "Retiring", "Closing", "Revoking", "Joining", "Quarantined"}
Events == {"Publish", "Retire", "Graceful", "Force", "BeginClose", "Detached", "Uncertain"}
AllowedTerminals == {"Quarantined"}

Init == state = "Closed" /\ event = "NONE"

Next ==
  \/ /\ state = "Closed" /\ state' = "Open" /\ event' = "Publish"
  \/ /\ state = "Open" /\ state' = "Retiring" /\ event' = "Retire"
  \/ /\ state = "Retiring" /\ state' = "Closing" /\ event' = "Graceful"
  \/ /\ state = "Retiring" /\ state' = "Revoking" /\ event' = "Force"
  \/ /\ state = "Closing" /\ state' = "Joining" /\ event' = "BeginClose"
  \/ /\ state = "Revoking" /\ state' = "Joining" /\ event' = "BeginClose"
  \/ /\ state = "Joining" /\ state' = "Closed" /\ event' = "Detached"
  \/ /\ state = "Closing" /\ state' = "Quarantined" /\ event' = "Uncertain"
  \/ /\ state = "Revoking" /\ state' = "Quarantined" /\ event' = "Uncertain"
  \/ /\ state = "Joining" /\ state' = "Quarantined" /\ event' = "Uncertain"

TypeOK == state \in States /\ event \in (Events \cup {"NONE"})

\* Only declared terminals may lack a state-changing successor.
\* Guards are abstracted away; this is not a liveness property.
NoStuck == state \in AllowedTerminals \/ ENABLED (Next /\ state' # state)

Spec == Init /\ [][Next]_<<state, event>>
====
