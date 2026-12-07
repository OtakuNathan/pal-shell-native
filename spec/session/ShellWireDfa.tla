\* GENERATED from native/domain/wire_dfa.inc -- DO NOT EDIT
\* Extend ShellWireDfa in a separate module for business properties.
---- MODULE ShellWireDfa ----

VARIABLES state, event

States == {"AwaitHello", "AwaitAuth", "GrantPending", "Multiplexed", "Rejected", "Closed"}
Events == {"Hello", "ConsumeGrant", "AuthOk", "AuthFail", "Request", "Response", "Push", "Malformed", "Close"}
AllowedTerminals == {"Rejected", "Closed"}

Init == state = "AwaitHello" /\ event = "NONE"

Next ==
  \/ /\ state = "AwaitHello" /\ state' = "AwaitAuth" /\ event' = "Hello"
  \/ /\ state = "AwaitHello" /\ state' = "GrantPending" /\ event' = "ConsumeGrant"
  \/ /\ state = "GrantPending" /\ state' = "Closed" /\ event' = "Close"
  \/ /\ state = "GrantPending" /\ state' = "Rejected" /\ event' = "Malformed"
  \/ /\ state = "AwaitHello" /\ state' = "Rejected" /\ event' = "Malformed"
  \/ /\ state = "AwaitHello" /\ state' = "Closed" /\ event' = "Close"
  \/ /\ state = "AwaitAuth" /\ state' = "Multiplexed" /\ event' = "AuthOk"
  \/ /\ state = "AwaitAuth" /\ state' = "Rejected" /\ event' = "AuthFail"
  \/ /\ state = "AwaitAuth" /\ state' = "Rejected" /\ event' = "Malformed"
  \/ /\ state = "AwaitAuth" /\ state' = "Closed" /\ event' = "Close"
  \/ /\ state = "Multiplexed" /\ state' = "Multiplexed" /\ event' = "Request"
  \/ /\ state = "Multiplexed" /\ state' = "Multiplexed" /\ event' = "Response"
  \/ /\ state = "Multiplexed" /\ state' = "Multiplexed" /\ event' = "Push"
  \/ /\ state = "Multiplexed" /\ state' = "Rejected" /\ event' = "Malformed"
  \/ /\ state = "Multiplexed" /\ state' = "Closed" /\ event' = "Close"

TypeOK == state \in States /\ event \in (Events \cup {"NONE"})

\* Only declared terminals may lack a state-changing successor.
\* Guards are abstracted away; this is not a liveness property.
NoStuck == state \in AllowedTerminals \/ ENABLED (Next /\ state' # state)

Spec == Init /\ [][Next]_<<state, event>>
====
