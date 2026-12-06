\* GENERATED from native/domain/output_chunk.inc -- DO NOT EDIT
\* Extend ShellOutputChunk in a separate module for business properties.
---- MODULE ShellOutputChunk ----

VARIABLES state, event

States == {"Idle", "Opening", "Inspecting", "Reading", "Closing", "Ready", "Joined"}
Events == {"Start", "Opened", "OpenFailed", "Read", "Progress", "Finish", "Closed", "Join"}
AllowedTerminals == {"Joined"}

Init == state = "Idle" /\ event = "NONE"

Next ==
  \/ /\ state = "Idle" /\ state' = "Opening" /\ event' = "Start"
  \/ /\ state = "Opening" /\ state' = "Inspecting" /\ event' = "Opened"
  \/ /\ state = "Opening" /\ state' = "Ready" /\ event' = "OpenFailed"
  \/ /\ state = "Inspecting" /\ state' = "Reading" /\ event' = "Read"
  \/ /\ state = "Inspecting" /\ state' = "Closing" /\ event' = "Finish"
  \/ /\ state = "Reading" /\ state' = "Reading" /\ event' = "Progress"
  \/ /\ state = "Reading" /\ state' = "Closing" /\ event' = "Finish"
  \/ /\ state = "Closing" /\ state' = "Ready" /\ event' = "Closed"
  \/ /\ state = "Ready" /\ state' = "Joined" /\ event' = "Join"

TypeOK == state \in States /\ event \in (Events \cup {"NONE"})

\* Only declared terminals may lack a state-changing successor.
\* Guards are abstracted away; this is not a liveness property.
NoStuck == state \in AllowedTerminals \/ ENABLED (Next /\ state' # state)

Spec == Init /\ [][Next]_<<state, event>>
====
