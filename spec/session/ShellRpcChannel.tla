\* GENERATED from native/domain/rpc_channel.inc -- DO NOT EDIT
\* Extend ShellRpcChannel in a separate module for business properties.
---- MODULE ShellRpcChannel ----

VARIABLES state, event

States == {"Init", "Open", "Closing", "Closed"}
Events == {"HandleInit", "Ready", "Close", "CloseEmpty", "HandleClosed", "HandleClosedLast"}
AllowedTerminals == {"Closed"}

Init == state = "Init" /\ event = "NONE"

Next ==
  \/ /\ state = "Init" /\ state' = "Init" /\ event' = "HandleInit"
  \/ /\ state = "Init" /\ state' = "Open" /\ event' = "Ready"
  \/ /\ state = "Init" /\ state' = "Closing" /\ event' = "Close"
  \/ /\ state = "Init" /\ state' = "Closed" /\ event' = "CloseEmpty"
  \/ /\ state = "Open" /\ state' = "Closing" /\ event' = "Close"
  \/ /\ state = "Closing" /\ state' = "Closing" /\ event' = "HandleClosed"
  \/ /\ state = "Closing" /\ state' = "Closed" /\ event' = "HandleClosedLast"

TypeOK == state \in States /\ event \in (Events \cup {"NONE"})

\* Only declared terminals may lack a state-changing successor.
\* Guards are abstracted away; this is not a liveness property.
NoStuck == state \in AllowedTerminals \/ ENABLED (Next /\ state' # state)

Spec == Init /\ [][Next]_<<state, event>>
====
