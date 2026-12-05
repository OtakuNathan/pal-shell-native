\* GENERATED from native/domain/engine_ingress.inc -- DO NOT EDIT
\* Extend ShellEngineIngress in a separate module for business properties.
---- MODULE ShellEngineIngress ----

VARIABLES state, event

States == {"Unbound", "Binding", "Open", "ClosingBind", "Closing", "Draining", "Joined"}
Events == {"BeginBind", "BindReady", "BindEmpty", "Post", "Published", "Close", "Drain", "Join"}
AllowedTerminals == {"Joined"}

Init == state = "Unbound" /\ event = "NONE"

Next ==
  \/ /\ state = "Unbound" /\ state' = "Binding" /\ event' = "BeginBind"
  \/ /\ state = "Binding" /\ state' = "Open" /\ event' = "BindReady"
  \/ /\ state = "Binding" /\ state' = "Unbound" /\ event' = "BindEmpty"
  \/ /\ state = "Open" /\ state' = "Open" /\ event' = "Post"
  \/ /\ state = "Open" /\ state' = "Open" /\ event' = "Published"
  \/ /\ state = "Unbound" /\ state' = "Closing" /\ event' = "Close"
  \/ /\ state = "Binding" /\ state' = "ClosingBind" /\ event' = "Close"
  \/ /\ state = "Open" /\ state' = "Closing" /\ event' = "Close"
  \/ /\ state = "ClosingBind" /\ state' = "Closing" /\ event' = "BindReady"
  \/ /\ state = "ClosingBind" /\ state' = "Closing" /\ event' = "BindEmpty"
  \/ /\ state = "Closing" /\ state' = "Closing" /\ event' = "Published"
  \/ /\ state = "Closing" /\ state' = "Draining" /\ event' = "Drain"
  \/ /\ state = "Draining" /\ state' = "Joined" /\ event' = "Join"

TypeOK == state \in States /\ event \in (Events \cup {"NONE"})

\* Only declared terminals may lack a state-changing successor.
\* Guards are abstracted away; this is not a liveness property.
NoStuck == state \in AllowedTerminals \/ ENABLED (Next /\ state' # state)

Spec == Init /\ [][Next]_<<state, event>>
====
