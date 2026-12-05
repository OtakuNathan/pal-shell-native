\* GENERATED from native/domain/reply_writer.inc -- DO NOT EDIT
\* Extend ShellReplyWriter in a separate module for business properties.
---- MODULE ShellReplyWriter ----

VARIABLES state, event

States == {"Open", "Stopping", "HandleClosed", "Joined"}
Events == {"Stop", "HandleClose", "Join"}
AllowedTerminals == {"Joined"}

Init == state = "Open" /\ event = "NONE"

Next ==
  \/ /\ state = "Open" /\ state' = "Stopping" /\ event' = "Stop"
  \/ /\ state = "Stopping" /\ state' = "HandleClosed" /\ event' = "HandleClose"
  \/ /\ state = "HandleClosed" /\ state' = "Joined" /\ event' = "Join"

TypeOK == state \in States /\ event \in (Events \cup {"NONE"})

\* Only declared terminals may lack a state-changing successor.
\* Guards are abstracted away; this is not a liveness property.
NoStuck == state \in AllowedTerminals \/ ENABLED (Next /\ state' # state)

Spec == Init /\ [][Next]_<<state, event>>
====
