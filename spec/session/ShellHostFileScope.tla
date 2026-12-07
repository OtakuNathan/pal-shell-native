\* GENERATED from native/domain/host_file_scope.inc -- DO NOT EDIT
\* Extend ShellHostFileScope in a separate module for business properties.
---- MODULE ShellHostFileScope ----

VARIABLES state, event

States == {"Open", "Closed"}
Events == {"Stage", "Commit", "Discard", "RetireResult", "UpdateVisible", "AckSync", "CloseScope"}
AllowedTerminals == {"Closed"}

Init == state = "Open" /\ event = "NONE"

Next ==
  \/ /\ state = "Open" /\ state' = "Open" /\ event' = "Stage"
  \/ /\ state = "Open" /\ state' = "Open" /\ event' = "Commit"
  \/ /\ state = "Open" /\ state' = "Open" /\ event' = "Discard"
  \/ /\ state = "Open" /\ state' = "Open" /\ event' = "RetireResult"
  \/ /\ state = "Open" /\ state' = "Open" /\ event' = "UpdateVisible"
  \/ /\ state = "Open" /\ state' = "Open" /\ event' = "AckSync"
  \/ /\ state = "Open" /\ state' = "Closed" /\ event' = "CloseScope"
  \/ /\ state = "Closed" /\ state' = "Closed" /\ event' = "AckSync"

TypeOK == state \in States /\ event \in (Events \cup {"NONE"})

\* Only declared terminals may lack a state-changing successor.
\* Guards are abstracted away; this is not a liveness property.
NoStuck == state \in AllowedTerminals \/ ENABLED (Next /\ state' # state)

Spec == Init /\ [][Next]_<<state, event>>
====
