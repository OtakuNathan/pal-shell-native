\* GENERATED from native/domain/local_host_channel.inc -- DO NOT EDIT
\* Extend ShellLocalHostChannel in a separate module for business properties.
---- MODULE ShellLocalHostChannel ----

VARIABLES state, event

States == {"Opening", "Open", "Closing", "Joined"}
Events == {"Attach", "Fail", "HandleClosed"}
AllowedTerminals == {"Joined"}

Init == state = "Opening" /\ event = "NONE"

Next ==
  \/ /\ state = "Opening" /\ state' = "Open" /\ event' = "Attach"
  \/ /\ state = "Opening" /\ state' = "Joined" /\ event' = "Fail"
  \/ /\ state = "Open" /\ state' = "Closing" /\ event' = "Fail"
  \/ /\ state = "Closing" /\ state' = "Joined" /\ event' = "HandleClosed"

TypeOK == state \in States /\ event \in (Events \cup {"NONE"})

\* Only declared terminals may lack a state-changing successor.
\* Guards are abstracted away; this is not a liveness property.
NoStuck == state \in AllowedTerminals \/ ENABLED (Next /\ state' # state)

Spec == Init /\ [][Next]_<<state, event>>
====
