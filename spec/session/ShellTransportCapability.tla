\* GENERATED from native/domain/transport_capability.inc -- DO NOT EDIT
\* Extend ShellTransportCapability in a separate module for business properties.
---- MODULE ShellTransportCapability ----

VARIABLES state, event

States == {"Live", "Calling", "Cancelled", "CancelledCall", "Tombstone", "TombstoneCall", "Released"}
Events == {"Begin", "End", "Cancel", "Revoke", "Release"}
AllowedTerminals == {"Released"}

Init == state = "Live" /\ event = "NONE"

Next ==
  \/ /\ state = "Live" /\ state' = "Calling" /\ event' = "Begin"
  \/ /\ state = "Calling" /\ state' = "Live" /\ event' = "End"
  \/ /\ state = "Live" /\ state' = "Cancelled" /\ event' = "Cancel"
  \/ /\ state = "Calling" /\ state' = "CancelledCall" /\ event' = "Cancel"
  \/ /\ state = "CancelledCall" /\ state' = "Cancelled" /\ event' = "End"
  \/ /\ state = "Live" /\ state' = "Tombstone" /\ event' = "Revoke"
  \/ /\ state = "Calling" /\ state' = "TombstoneCall" /\ event' = "Revoke"
  \/ /\ state = "Cancelled" /\ state' = "Tombstone" /\ event' = "Revoke"
  \/ /\ state = "CancelledCall" /\ state' = "TombstoneCall" /\ event' = "Revoke"
  \/ /\ state = "TombstoneCall" /\ state' = "Tombstone" /\ event' = "End"
  \/ /\ state = "Live" /\ state' = "Released" /\ event' = "Release"
  \/ /\ state = "Cancelled" /\ state' = "Released" /\ event' = "Release"
  \/ /\ state = "Tombstone" /\ state' = "Released" /\ event' = "Release"

TypeOK == state \in States /\ event \in (Events \cup {"NONE"})

\* Only declared terminals may lack a state-changing successor.
\* Guards are abstracted away; this is not a liveness property.
NoStuck == state \in AllowedTerminals \/ ENABLED (Next /\ state' # state)

Spec == Init /\ [][Next]_<<state, event>>
====
