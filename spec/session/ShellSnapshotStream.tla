\* GENERATED from native/domain/snapshot_stream.inc -- DO NOT EDIT
\* Extend ShellSnapshotStream in a separate module for business properties.
---- MODULE ShellSnapshotStream ----

VARIABLES state, event

States == {"Header", "StreamHeading", "StreamBody", "StreamTail", "Done", "Failed"}
Events == {"EmitHeader", "EmitHeading", "EmitBody", "FinishStream", "EmitTail", "NextStream", "Complete", "Fail"}
AllowedTerminals == {"Done", "Failed"}

Init == state = "Header" /\ event = "NONE"

Next ==
  \/ /\ state = "Header" /\ state' = "StreamHeading" /\ event' = "EmitHeader"
  \/ /\ state = "Header" /\ state' = "Failed" /\ event' = "Fail"
  \/ /\ state = "StreamHeading" /\ state' = "StreamBody" /\ event' = "EmitHeading"
  \/ /\ state = "StreamHeading" /\ state' = "Failed" /\ event' = "Fail"
  \/ /\ state = "StreamBody" /\ state' = "StreamBody" /\ event' = "EmitBody"
  \/ /\ state = "StreamBody" /\ state' = "StreamTail" /\ event' = "FinishStream"
  \/ /\ state = "StreamBody" /\ state' = "Failed" /\ event' = "Fail"
  \/ /\ state = "StreamTail" /\ state' = "StreamHeading" /\ event' = "NextStream"
  \/ /\ state = "StreamTail" /\ state' = "Done" /\ event' = "Complete"
  \/ /\ state = "StreamTail" /\ state' = "Failed" /\ event' = "Fail"

TypeOK == state \in States /\ event \in (Events \cup {"NONE"})

\* Only declared terminals may lack a state-changing successor.
\* Guards are abstracted away; this is not a liveness property.
NoStuck == state \in AllowedTerminals \/ ENABLED (Next /\ state' # state)

Spec == Init /\ [][Next]_<<state, event>>
====
