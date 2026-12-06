\* GENERATED from native/domain/client_waiter.inc -- DO NOT EDIT
\* Extend ShellClientWaiter in a separate module for business properties.
---- MODULE ShellClientWaiter ----

VARIABLES state, event

States == {"Awaiting", "Completed", "Retired"}
Events == {"Complete", "Retire"}
AllowedTerminals == {"Retired"}

Init == state = "Awaiting" /\ event = "NONE"

Next ==
  \/ /\ state = "Awaiting" /\ state' = "Completed" /\ event' = "Complete"
  \/ /\ state = "Awaiting" /\ state' = "Retired" /\ event' = "Retire"
  \/ /\ state = "Completed" /\ state' = "Retired" /\ event' = "Retire"

TypeOK == state \in States /\ event \in (Events \cup {"NONE"})

\* Only declared terminals may lack a state-changing successor.
\* Guards are abstracted away; this is not a liveness property.
NoStuck == state \in AllowedTerminals \/ ENABLED (Next /\ state' # state)

Spec == Init /\ [][Next]_<<state, event>>
====
