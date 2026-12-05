\* GENERATED from native/domain/output_cleanup.inc -- DO NOT EDIT
\* Extend ShellOutputCleanup in a separate module for business properties.
---- MODULE ShellOutputCleanup ----

VARIABLES state, event

States == {"Idle", "Pending", "Released", "Exhausted", "Closed"}
Events == {"CommitSuccess", "CommitFailure", "Confirmed", "Retry", "Exhaust", "Close"}
AllowedTerminals == {"Released", "Exhausted", "Closed"}

Init == state = "Idle" /\ event = "NONE"

Next ==
  \/ /\ state = "Idle" /\ state' = "Pending" /\ event' = "CommitSuccess"
  \/ /\ state = "Idle" /\ state' = "Pending" /\ event' = "CommitFailure"
  \/ /\ state = "Pending" /\ state' = "Released" /\ event' = "Confirmed"
  \/ /\ state = "Pending" /\ state' = "Pending" /\ event' = "Retry"
  \/ /\ state = "Pending" /\ state' = "Exhausted" /\ event' = "Retry"
  \/ /\ state = "Pending" /\ state' = "Exhausted" /\ event' = "Exhaust"
  \/ /\ state = "Pending" /\ state' = "Closed" /\ event' = "Close"

TypeOK == state \in States /\ event \in (Events \cup {"NONE"})

\* Only declared terminals may lack a state-changing successor.
\* Guards are abstracted away; this is not a liveness property.
NoStuck == state \in AllowedTerminals \/ ENABLED (Next /\ state' # state)

Spec == Init /\ [][Next]_<<state, event>>
====
