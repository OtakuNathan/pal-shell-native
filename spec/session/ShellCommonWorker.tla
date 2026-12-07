\* GENERATED from native/domain/common_worker.inc -- DO NOT EDIT
\* Extend ShellCommonWorker in a separate module for business properties.
---- MODULE ShellCommonWorker ----

VARIABLES state, event

States == {"Open", "Draining", "Closing", "Closed"}
Events == {"BeginDrain", "ResumeOpen", "AdmitOp", "SettleOp", "BeginClose", "BeginCloseIdle", "FinishClose"}
AllowedTerminals == {"Closed"}

Init == state = "Open" /\ event = "NONE"

Next ==
  \/ /\ state = "Open" /\ state' = "Draining" /\ event' = "BeginDrain"
  \/ /\ state = "Draining" /\ state' = "Open" /\ event' = "ResumeOpen"
  \/ /\ state = "Open" /\ state' = "Open" /\ event' = "AdmitOp"
  \/ /\ state = "Open" /\ state' = "Open" /\ event' = "SettleOp"
  \/ /\ state = "Draining" /\ state' = "Draining" /\ event' = "SettleOp"
  \/ /\ state = "Open" /\ state' = "Closing" /\ event' = "BeginClose"
  \/ /\ state = "Draining" /\ state' = "Closing" /\ event' = "BeginClose"
  \/ /\ state = "Open" /\ state' = "Closed" /\ event' = "BeginCloseIdle"
  \/ /\ state = "Draining" /\ state' = "Closed" /\ event' = "BeginCloseIdle"
  \/ /\ state = "Closing" /\ state' = "Closing" /\ event' = "SettleOp"
  \/ /\ state = "Closing" /\ state' = "Closed" /\ event' = "FinishClose"

TypeOK == state \in States /\ event \in (Events \cup {"NONE"})

\* Only declared terminals may lack a state-changing successor.
\* Guards are abstracted away; this is not a liveness property.
NoStuck == state \in AllowedTerminals \/ ENABLED (Next /\ state' # state)

Spec == Init /\ [][Next]_<<state, event>>
====
