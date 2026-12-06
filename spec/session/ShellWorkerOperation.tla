\* GENERATED from native/domain/worker_operation.inc -- DO NOT EDIT
\* Extend ShellWorkerOperation in a separate module for business properties.
---- MODULE ShellWorkerOperation ----

VARIABLES state, event

States == {"Pending", "ApprovalRequired", "Complete", "Failed", "Retired"}
Events == {"RequireApproval", "Commit", "Succeed", "Fail", "ReplaceResult", "Forget"}
AllowedTerminals == {"Complete", "Failed", "Retired"}

Init == state = "Pending" /\ event = "NONE"

Next ==
  \/ /\ state = "Pending" /\ state' = "ApprovalRequired" /\ event' = "RequireApproval"
  \/ /\ state = "ApprovalRequired" /\ state' = "Pending" /\ event' = "Commit"
  \/ /\ state = "Pending" /\ state' = "Complete" /\ event' = "Succeed"
  \/ /\ state = "ApprovalRequired" /\ state' = "Complete" /\ event' = "Succeed"
  \/ /\ state = "Complete" /\ state' = "Complete" /\ event' = "Succeed"
  \/ /\ state = "Failed" /\ state' = "Complete" /\ event' = "Succeed"
  \/ /\ state = "Pending" /\ state' = "Failed" /\ event' = "Fail"
  \/ /\ state = "ApprovalRequired" /\ state' = "Failed" /\ event' = "Fail"
  \/ /\ state = "Complete" /\ state' = "Failed" /\ event' = "Fail"
  \/ /\ state = "Failed" /\ state' = "Failed" /\ event' = "Fail"
  \/ /\ state = "Complete" /\ state' = "Complete" /\ event' = "ReplaceResult"
  \/ /\ state = "Pending" /\ state' = "Retired" /\ event' = "Forget"
  \/ /\ state = "ApprovalRequired" /\ state' = "Retired" /\ event' = "Forget"

TypeOK == state \in States /\ event \in (Events \cup {"NONE"})

\* Only declared terminals may lack a state-changing successor.
\* Guards are abstracted away; this is not a liveness property.
NoStuck == state \in AllowedTerminals \/ ENABLED (Next /\ state' # state)

Spec == Init /\ [][Next]_<<state, event>>
====
