\* GENERATED from native/domain/local_host_client.inc -- DO NOT EDIT
\* Extend ShellLocalHostClient in a separate module for business properties.
---- MODULE ShellLocalHostClient ----

VARIABLES state, event

States == {"Open", "Lost", "Closing", "Closed"}
Events == {"Submit", "SubmitCleanup", "Admitted", "Rejected", "EventSettled", "TransportLost", "Close", "Join"}
AllowedTerminals == {"Closed"}

Init == state = "Open" /\ event = "NONE"

Next ==
  \/ /\ state = "Open" /\ state' = "Open" /\ event' = "Submit"
  \/ /\ state = "Open" /\ state' = "Open" /\ event' = "SubmitCleanup"
  \/ /\ state = "Open" /\ state' = "Open" /\ event' = "Admitted"
  \/ /\ state = "Open" /\ state' = "Open" /\ event' = "Rejected"
  \/ /\ state = "Open" /\ state' = "Open" /\ event' = "EventSettled"
  \/ /\ state = "Open" /\ state' = "Lost" /\ event' = "TransportLost"
  \/ /\ state = "Open" /\ state' = "Closing" /\ event' = "Close"
  \/ /\ state = "Lost" /\ state' = "Closing" /\ event' = "Close"
  \/ /\ state = "Closing" /\ state' = "Closed" /\ event' = "Join"

TypeOK == state \in States /\ event \in (Events \cup {"NONE"})

\* Only declared terminals may lack a state-changing successor.
\* Guards are abstracted away; this is not a liveness property.
NoStuck == state \in AllowedTerminals \/ ENABLED (Next /\ state' # state)

Spec == Init /\ [][Next]_<<state, event>>
====
