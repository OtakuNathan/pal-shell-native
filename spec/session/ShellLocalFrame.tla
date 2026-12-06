\* GENERATED from native/domain/local_frame.inc -- DO NOT EDIT
\* Extend ShellLocalFrame in a separate module for business properties.
---- MODULE ShellLocalFrame ----

VARIABLES state, event

States == {"Header", "Body", "Ready", "Failed"}
Events == {"HeaderReady", "FrameReady", "Next", "Fail"}
AllowedTerminals == {"Failed"}

Init == state = "Header" /\ event = "NONE"

Next ==
  \/ /\ state = "Header" /\ state' = "Body" /\ event' = "HeaderReady"
  \/ /\ state = "Body" /\ state' = "Ready" /\ event' = "FrameReady"
  \/ /\ state = "Ready" /\ state' = "Header" /\ event' = "Next"
  \/ /\ state = "Header" /\ state' = "Failed" /\ event' = "Fail"
  \/ /\ state = "Body" /\ state' = "Failed" /\ event' = "Fail"
  \/ /\ state = "Ready" /\ state' = "Failed" /\ event' = "Fail"

TypeOK == state \in States /\ event \in (Events \cup {"NONE"})

\* Only declared terminals may lack a state-changing successor.
\* Guards are abstracted away; this is not a liveness property.
NoStuck == state \in AllowedTerminals \/ ENABLED (Next /\ state' # state)

Spec == Init /\ [][Next]_<<state, event>>
====
