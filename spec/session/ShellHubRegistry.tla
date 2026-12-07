\* GENERATED from native/domain/hub_registry.inc -- DO NOT EDIT
\* Extend ShellHubRegistry in a separate module for business properties.
---- MODULE ShellHubRegistry ----

VARIABLES state, event

States == {"Configuring", "Open", "Closing", "Closed"}
Events == {"AddTarget", "UpsertTarget", "Freeze", "BeginDispatch", "EndDispatch", "BeginClose", "BeginCloseIdle", "FinishClose"}
AllowedTerminals == {"Closed"}

Init == state = "Configuring" /\ event = "NONE"

Next ==
  \/ /\ state = "Configuring" /\ state' = "Configuring" /\ event' = "AddTarget"
  \/ /\ state = "Configuring" /\ state' = "Open" /\ event' = "Freeze"
  \/ /\ state = "Configuring" /\ state' = "Closed" /\ event' = "BeginCloseIdle"
  \/ /\ state = "Open" /\ state' = "Open" /\ event' = "UpsertTarget"
  \/ /\ state = "Open" /\ state' = "Open" /\ event' = "BeginDispatch"
  \/ /\ state = "Open" /\ state' = "Open" /\ event' = "EndDispatch"
  \/ /\ state = "Open" /\ state' = "Closing" /\ event' = "BeginClose"
  \/ /\ state = "Open" /\ state' = "Closed" /\ event' = "BeginCloseIdle"
  \/ /\ state = "Closing" /\ state' = "Closing" /\ event' = "EndDispatch"
  \/ /\ state = "Closing" /\ state' = "Closed" /\ event' = "FinishClose"

TypeOK == state \in States /\ event \in (Events \cup {"NONE"})

\* Only declared terminals may lack a state-changing successor.
\* Guards are abstracted away; this is not a liveness property.
NoStuck == state \in AllowedTerminals \/ ENABLED (Next /\ state' # state)

Spec == Init /\ [][Next]_<<state, event>>
====
