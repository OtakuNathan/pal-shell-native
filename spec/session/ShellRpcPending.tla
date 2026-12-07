\* GENERATED from native/domain/rpc_pending.inc -- DO NOT EDIT
\* Extend ShellRpcPending in a separate module for business properties.
---- MODULE ShellRpcPending ----

VARIABLES state, event

States == {"Active", "Settled", "Delivered"}
Events == {"Settle", "Deliver"}
AllowedTerminals == {"Delivered"}

Init == state = "Active" /\ event = "NONE"

Next ==
  \/ /\ state = "Active" /\ state' = "Settled" /\ event' = "Settle"
  \/ /\ state = "Settled" /\ state' = "Delivered" /\ event' = "Deliver"

TypeOK == state \in States /\ event \in (Events \cup {"NONE"})

\* Only declared terminals may lack a state-changing successor.
\* Guards are abstracted away; this is not a liveness property.
NoStuck == state \in AllowedTerminals \/ ENABLED (Next /\ state' # state)

Spec == Init /\ [][Next]_<<state, event>>
====
