\* GENERATED from native/domain/session_result_gate.inc -- DO NOT EDIT
\* Extend ShellSessionResultGate in a separate module for business properties.
---- MODULE ShellSessionResultGate ----

VARIABLES state, event

States == {"AwaitingProcess", "ExitObserved", "ProcessSettled", "FlowOnly", "ExitAndFlow", "Ready", "Published"}
Events == {"Exit", "Reap", "SpawnFailed", "FlowComplete", "Publish"}
AllowedTerminals == {"Published"}

Init == state = "AwaitingProcess" /\ event = "NONE"

Next ==
  \/ /\ state = "AwaitingProcess" /\ state' = "ExitObserved" /\ event' = "Exit"
  \/ /\ state = "AwaitingProcess" /\ state' = "ProcessSettled" /\ event' = "SpawnFailed"
  \/ /\ state = "AwaitingProcess" /\ state' = "FlowOnly" /\ event' = "FlowComplete"
  \/ /\ state = "ExitObserved" /\ state' = "ProcessSettled" /\ event' = "Reap"
  \/ /\ state = "ExitObserved" /\ state' = "ExitAndFlow" /\ event' = "FlowComplete"
  \/ /\ state = "FlowOnly" /\ state' = "ExitAndFlow" /\ event' = "Exit"
  \/ /\ state = "FlowOnly" /\ state' = "Ready" /\ event' = "SpawnFailed"
  \/ /\ state = "ExitAndFlow" /\ state' = "Ready" /\ event' = "Reap"
  \/ /\ state = "ProcessSettled" /\ state' = "Ready" /\ event' = "FlowComplete"
  \/ /\ state = "Ready" /\ state' = "Published" /\ event' = "Publish"

TypeOK == state \in States /\ event \in (Events \cup {"NONE"})

\* Only declared terminals may lack a state-changing successor.
\* Guards are abstracted away; this is not a liveness property.
NoStuck == state \in AllowedTerminals \/ ENABLED (Next /\ state' # state)

Spec == Init /\ [][Next]_<<state, event>>
====
