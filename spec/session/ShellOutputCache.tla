\* GENERATED from native/domain/output_cache.inc -- DO NOT EDIT
\* Extend ShellOutputCache in a separate module for business properties.
---- MODULE ShellOutputCache ----

VARIABLES state, event

States == {"Planning", "IO", "Offered", "InFlight", "Cancelling", "HostDraining", "Ready", "Using", "UseDraining", "Joined"}
Events == {"Submit", "Offer", "Accept", "Write", "Feedback", "Finish", "Fail", "Cancel", "Returned", "Use", "Used", "Retire"}
AllowedTerminals == {"Joined"}

Init == state = "Planning" /\ event = "NONE"

Next ==
  \/ /\ state = "Planning" /\ state' = "IO" /\ event' = "Submit"
  \/ /\ state = "Planning" /\ state' = "Offered" /\ event' = "Offer"
  \/ /\ state = "Offered" /\ state' = "InFlight" /\ event' = "Accept"
  \/ /\ state = "InFlight" /\ state' = "IO" /\ event' = "Write"
  \/ /\ state = "IO" /\ state' = "Planning" /\ event' = "Feedback"
  \/ /\ state = "Planning" /\ state' = "Ready" /\ event' = "Finish"
  \/ /\ state = "Ready" /\ state' = "Using" /\ event' = "Use"
  \/ /\ state = "Using" /\ state' = "Joined" /\ event' = "Used"
  \/ /\ state = "Using" /\ state' = "UseDraining" /\ event' = "Cancel"
  \/ /\ state = "UseDraining" /\ state' = "Joined" /\ event' = "Used"
  \/ /\ state = "Ready" /\ state' = "Joined" /\ event' = "Cancel"
  \/ /\ state = "Ready" /\ state' = "Joined" /\ event' = "Retire"
  \/ /\ state = "Planning" /\ state' = "Joined" /\ event' = "Fail"
  \/ /\ state = "IO" /\ state' = "Joined" /\ event' = "Fail"
  \/ /\ state = "InFlight" /\ state' = "Joined" /\ event' = "Fail"
  \/ /\ state = "Offered" /\ state' = "Joined" /\ event' = "Cancel"
  \/ /\ state = "InFlight" /\ state' = "HostDraining" /\ event' = "Cancel"
  \/ /\ state = "HostDraining" /\ state' = "Joined" /\ event' = "Returned"
  \/ /\ state = "Planning" /\ state' = "Joined" /\ event' = "Cancel"
  \/ /\ state = "IO" /\ state' = "Cancelling" /\ event' = "Cancel"
  \/ /\ state = "Cancelling" /\ state' = "Joined" /\ event' = "Feedback"

TypeOK == state \in States /\ event \in (Events \cup {"NONE"})

\* Only declared terminals may lack a state-changing successor.
\* Guards are abstracted away; this is not a liveness property.
NoStuck == state \in AllowedTerminals \/ ENABLED (Next /\ state' # state)

Spec == Init /\ [][Next]_<<state, event>>
====
