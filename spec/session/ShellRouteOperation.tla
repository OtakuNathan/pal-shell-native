\* GENERATED from native/domain/route_operation.inc -- DO NOT EDIT
\* Extend ShellRouteOperation in a separate module for business properties.
---- MODULE ShellRouteOperation ----

VARIABLES state, event

States == {"Planning", "Unsigned", "Active", "Resolved", "Retired"}
Events == {"Prepare", "Submit", "Sign", "Resolve", "Retire"}
AllowedTerminals == {"Retired"}

Init == state = "Planning" /\ event = "NONE"

Next ==
  \/ /\ state = "Planning" /\ state' = "Unsigned" /\ event' = "Prepare"
  \/ /\ state = "Planning" /\ state' = "Active" /\ event' = "Submit"
  \/ /\ state = "Planning" /\ state' = "Resolved" /\ event' = "Resolve"
  \/ /\ state = "Unsigned" /\ state' = "Active" /\ event' = "Sign"
  \/ /\ state = "Unsigned" /\ state' = "Resolved" /\ event' = "Resolve"
  \/ /\ state = "Active" /\ state' = "Resolved" /\ event' = "Resolve"
  \/ /\ state = "Planning" /\ state' = "Retired" /\ event' = "Retire"
  \/ /\ state = "Unsigned" /\ state' = "Retired" /\ event' = "Retire"
  \/ /\ state = "Active" /\ state' = "Retired" /\ event' = "Retire"
  \/ /\ state = "Resolved" /\ state' = "Retired" /\ event' = "Retire"

TypeOK == state \in States /\ event \in (Events \cup {"NONE"})

\* Only declared terminals may lack a state-changing successor.
\* Guards are abstracted away; this is not a liveness property.
NoStuck == state \in AllowedTerminals \/ ENABLED (Next /\ state' # state)

Spec == Init /\ [][Next]_<<state, event>>
====
