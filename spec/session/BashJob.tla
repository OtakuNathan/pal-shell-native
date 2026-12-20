\* GENERATED from bash_fork/job.inc -- DO NOT EDIT
\* Extend BashJob in a separate module for business properties.
---- MODULE BashJob ----

VARIABLES state, event

States == {"Running", "Stopping", "Escalated", "Confirmed", "Lost"}
Events == {"Cancel", "Force", "Reap", "Lose"}
AllowedTerminals == {"Confirmed", "Lost"}

Init == state = "Running" /\ event = "NONE"

Next ==
  \/ /\ state = "Running" /\ state' = "Stopping" /\ event' = "Cancel"
  \/ /\ state = "Running" /\ state' = "Escalated" /\ event' = "Force"
  \/ /\ state = "Stopping" /\ state' = "Escalated" /\ event' = "Force"
  \/ /\ state = "Running" /\ state' = "Confirmed" /\ event' = "Reap"
  \/ /\ state = "Stopping" /\ state' = "Confirmed" /\ event' = "Reap"
  \/ /\ state = "Escalated" /\ state' = "Confirmed" /\ event' = "Reap"
  \/ /\ state = "Running" /\ state' = "Lost" /\ event' = "Lose"
  \/ /\ state = "Stopping" /\ state' = "Lost" /\ event' = "Lose"
  \/ /\ state = "Escalated" /\ state' = "Lost" /\ event' = "Lose"

TypeOK == state \in States /\ event \in (Events \cup {"NONE"})

\* Only declared terminals may lack a state-changing successor.
\* Guards are abstracted away; this is not a liveness property.
NoStuck == state \in AllowedTerminals \/ ENABLED (Next /\ state' # state)

Spec == Init /\ [][Next]_<<state, event>>
====
