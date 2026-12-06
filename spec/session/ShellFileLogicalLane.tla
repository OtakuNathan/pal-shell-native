\* GENERATED from native/domain/file_logical_lane.inc -- DO NOT EDIT
\* Extend ShellFileLogicalLane in a separate module for business properties.
---- MODULE ShellFileLogicalLane ----

VARIABLES state, event

States == {"Open", "Quarantined", "Closing", "Joined"}
Events == {"Fault", "Close", "Join"}
AllowedTerminals == {"Joined"}

Init == state = "Open" /\ event = "NONE"

Next ==
  \/ /\ state = "Open" /\ state' = "Quarantined" /\ event' = "Fault"
  \/ /\ state = "Open" /\ state' = "Closing" /\ event' = "Close"
  \/ /\ state = "Quarantined" /\ state' = "Closing" /\ event' = "Close"
  \/ /\ state = "Closing" /\ state' = "Joined" /\ event' = "Join"

TypeOK == state \in States /\ event \in (Events \cup {"NONE"})

\* Only declared terminals may lack a state-changing successor.
\* Guards are abstracted away; this is not a liveness property.
NoStuck == state \in AllowedTerminals \/ ENABLED (Next /\ state' # state)

Spec == Init /\ [][Next]_<<state, event>>
====
