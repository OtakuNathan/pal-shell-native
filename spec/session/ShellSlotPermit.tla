\* GENERATED from native/domain/slot_permit.inc -- DO NOT EDIT
\* Extend ShellSlotPermit in a separate module for business properties.
---- MODULE ShellSlotPermit ----

VARIABLES state, event

States == {"Idle", "Queued", "Granted", "Active", "Rejected", "Retired"}
Events == {"Queue", "Grant", "Acknowledge", "Cancel", "Reject", "Retire"}
AllowedTerminals == {"Retired"}

Init == state = "Idle" /\ event = "NONE"

Next ==
  \/ /\ state = "Idle" /\ state' = "Queued" /\ event' = "Queue"
  \/ /\ state = "Idle" /\ state' = "Granted" /\ event' = "Grant"
  \/ /\ state = "Idle" /\ state' = "Rejected" /\ event' = "Reject"
  \/ /\ state = "Idle" /\ state' = "Idle" /\ event' = "Cancel"
  \/ /\ state = "Idle" /\ state' = "Retired" /\ event' = "Retire"
  \/ /\ state = "Queued" /\ state' = "Granted" /\ event' = "Grant"
  \/ /\ state = "Queued" /\ state' = "Idle" /\ event' = "Cancel"
  \/ /\ state = "Queued" /\ state' = "Rejected" /\ event' = "Reject"
  \/ /\ state = "Granted" /\ state' = "Active" /\ event' = "Acknowledge"
  \/ /\ state = "Granted" /\ state' = "Idle" /\ event' = "Cancel"
  \/ /\ state = "Active" /\ state' = "Idle" /\ event' = "Cancel"
  \/ /\ state = "Rejected" /\ state' = "Idle" /\ event' = "Cancel"

TypeOK == state \in States /\ event \in (Events \cup {"NONE"})

\* Only declared terminals may lack a state-changing successor.
\* Guards are abstracted away; this is not a liveness property.
NoStuck == state \in AllowedTerminals \/ ENABLED (Next /\ state' # state)

Spec == Init /\ [][Next]_<<state, event>>
====
