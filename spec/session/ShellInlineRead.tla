\* GENERATED from native/domain/inline_read.inc -- DO NOT EDIT
\* Extend ShellInlineRead in a separate module for business properties.
---- MODULE ShellInlineRead ----

VARIABLES state, event

States == {"Prepared", "Out", "Err", "ClosingOut", "ClosingErr", "Ready", "Joined"}
Events == {"Start", "Progress", "Next", "Fail", "Close", "Join"}
AllowedTerminals == {"Joined"}

Init == state = "Prepared" /\ event = "NONE"

Next ==
  \/ /\ state = "Prepared" /\ state' = "Out" /\ event' = "Start"
  \/ /\ state = "Out" /\ state' = "Out" /\ event' = "Progress"
  \/ /\ state = "Err" /\ state' = "Err" /\ event' = "Progress"
  \/ /\ state = "Out" /\ state' = "Err" /\ event' = "Next"
  \/ /\ state = "Err" /\ state' = "ClosingOut" /\ event' = "Next"
  \/ /\ state = "Out" /\ state' = "ClosingOut" /\ event' = "Fail"
  \/ /\ state = "Err" /\ state' = "ClosingOut" /\ event' = "Fail"
  \/ /\ state = "ClosingOut" /\ state' = "ClosingErr" /\ event' = "Close"
  \/ /\ state = "ClosingErr" /\ state' = "Ready" /\ event' = "Close"
  \/ /\ state = "Ready" /\ state' = "Joined" /\ event' = "Join"

TypeOK == state \in States /\ event \in (Events \cup {"NONE"})

\* Only declared terminals may lack a state-changing successor.
\* Guards are abstracted away; this is not a liveness property.
NoStuck == state \in AllowedTerminals \/ ENABLED (Next /\ state' # state)

Spec == Init /\ [][Next]_<<state, event>>
====
