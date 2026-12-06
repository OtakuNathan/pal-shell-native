\* GENERATED from native/domain/notice_pump.inc -- DO NOT EDIT
\* Extend ShellNoticePump in a separate module for business properties.
---- MODULE ShellNoticePump ----

VARIABLES state, event

States == {"Idle", "Pumping", "Submitting", "Waiting", "Closed"}
Events == {"Kick", "Submit", "InlineDone", "Suspended", "AsyncDone", "Empty", "Stop"}
AllowedTerminals == {"Closed"}

Init == state = "Idle" /\ event = "NONE"

Next ==
  \/ /\ state = "Idle" /\ state' = "Pumping" /\ event' = "Kick"
  \/ /\ state = "Pumping" /\ state' = "Submitting" /\ event' = "Submit"
  \/ /\ state = "Submitting" /\ state' = "Pumping" /\ event' = "InlineDone"
  \/ /\ state = "Submitting" /\ state' = "Waiting" /\ event' = "Suspended"
  \/ /\ state = "Waiting" /\ state' = "Pumping" /\ event' = "AsyncDone"
  \/ /\ state = "Pumping" /\ state' = "Idle" /\ event' = "Empty"
  \/ /\ state = "Idle" /\ state' = "Closed" /\ event' = "Stop"

TypeOK == state \in States /\ event \in (Events \cup {"NONE"})

\* Only declared terminals may lack a state-changing successor.
\* Guards are abstracted away; this is not a liveness property.
NoStuck == state \in AllowedTerminals \/ ENABLED (Next /\ state' # state)

Spec == Init /\ [][Next]_<<state, event>>
====
