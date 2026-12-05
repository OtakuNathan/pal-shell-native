\* GENERATED from native/domain/local_admission.inc -- DO NOT EDIT
\* Extend ShellLocalAdmission in a separate module for business properties.
---- MODULE ShellLocalAdmission ----

VARIABLES state, event

States == {"Open", "Closed"}
Events == {"Close", "Replace"}
AllowedTerminals == {}

Init == state = "Open" /\ event = "NONE"

Next ==
  \/ /\ state = "Open" /\ state' = "Closed" /\ event' = "Close"
  \/ /\ state = "Closed" /\ state' = "Open" /\ event' = "Replace"

TypeOK == state \in States /\ event \in (Events \cup {"NONE"})

\* Only declared terminals may lack a state-changing successor.
\* Guards are abstracted away; this is not a liveness property.
NoStuck == state \in AllowedTerminals \/ ENABLED (Next /\ state' # state)

Spec == Init /\ [][Next]_<<state, event>>
====
