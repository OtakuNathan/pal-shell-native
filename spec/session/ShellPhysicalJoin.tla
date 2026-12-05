\* GENERATED from native/domain/physical_join.inc -- DO NOT EDIT
\* Extend ShellPhysicalJoin in a separate module for business properties.
---- MODULE ShellPhysicalJoin ----

VARIABLES state, event

States == {"Attached", "Retired", "Joined"}
Events == {"Pin", "Unpin", "Retire"}
AllowedTerminals == {"Joined"}

Init == state = "Attached" /\ event = "NONE"

Next ==
  \/ /\ state = "Attached" /\ state' = "Attached" /\ event' = "Pin"
  \/ /\ state = "Attached" /\ state' = "Attached" /\ event' = "Unpin"
  \/ /\ state = "Attached" /\ state' = "Retired" /\ event' = "Retire"
  \/ /\ state = "Attached" /\ state' = "Joined" /\ event' = "Retire"
  \/ /\ state = "Retired" /\ state' = "Retired" /\ event' = "Unpin"
  \/ /\ state = "Retired" /\ state' = "Joined" /\ event' = "Unpin"

TypeOK == state \in States /\ event \in (Events \cup {"NONE"})

\* Only declared terminals may lack a state-changing successor.
\* Guards are abstracted away; this is not a liveness property.
NoStuck == state \in AllowedTerminals \/ ENABLED (Next /\ state' # state)

Spec == Init /\ [][Next]_<<state, event>>
====
