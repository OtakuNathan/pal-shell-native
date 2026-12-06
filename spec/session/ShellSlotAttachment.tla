\* GENERATED from native/domain/slot_attachment.inc -- DO NOT EDIT
\* Extend ShellSlotAttachment in a separate module for business properties.
---- MODULE ShellSlotAttachment ----

VARIABLES state, event

States == {"Attached", "Detached"}
Events == {"Detach"}
AllowedTerminals == {"Detached"}

Init == state = "Attached" /\ event = "NONE"

Next ==
  \/ /\ state = "Attached" /\ state' = "Detached" /\ event' = "Detach"

TypeOK == state \in States /\ event \in (Events \cup {"NONE"})

\* Only declared terminals may lack a state-changing successor.
\* Guards are abstracted away; this is not a liveness property.
NoStuck == state \in AllowedTerminals \/ ENABLED (Next /\ state' # state)

Spec == Init /\ [][Next]_<<state, event>>
====
