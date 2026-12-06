\* GENERATED from native/domain/host_recovery.inc -- DO NOT EDIT
\* Extend ShellHostRecovery in a separate module for business properties.
---- MODULE ShellHostRecovery ----

VARIABLES state, event

States == {"Offered", "InFlight", "Waiting", "Draining", "Closing", "Joined", "Parked"}
Events == {"Claim", "Retry", "Wake", "Finish", "Cancel", "Join", "Park", "Notify"}
AllowedTerminals == {"Joined"}

Init == state = "Offered" /\ event = "NONE"

Next ==
  \/ /\ state = "Offered" /\ state' = "InFlight" /\ event' = "Claim"
  \/ /\ state = "InFlight" /\ state' = "Waiting" /\ event' = "Retry"
  \/ /\ state = "Waiting" /\ state' = "Offered" /\ event' = "Wake"
  \/ /\ state = "InFlight" /\ state' = "Closing" /\ event' = "Finish"
  \/ /\ state = "Offered" /\ state' = "Closing" /\ event' = "Cancel"
  \/ /\ state = "Waiting" /\ state' = "Closing" /\ event' = "Cancel"
  \/ /\ state = "InFlight" /\ state' = "Draining" /\ event' = "Cancel"
  \/ /\ state = "Draining" /\ state' = "Closing" /\ event' = "Finish"
  \/ /\ state = "Closing" /\ state' = "Joined" /\ event' = "Join"
  \/ /\ state = "Offered" /\ state' = "Parked" /\ event' = "Park"
  \/ /\ state = "Parked" /\ state' = "Closing" /\ event' = "Notify"
  \/ /\ state = "Parked" /\ state' = "Closing" /\ event' = "Cancel"

TypeOK == state \in States /\ event \in (Events \cup {"NONE"})

\* Only declared terminals may lack a state-changing successor.
\* Guards are abstracted away; this is not a liveness property.
NoStuck == state \in AllowedTerminals \/ ENABLED (Next /\ state' # state)

Spec == Init /\ [][Next]_<<state, event>>
====
