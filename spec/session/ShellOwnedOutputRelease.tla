\* GENERATED from native/domain/owned_output_release.inc -- DO NOT EDIT
\* Extend ShellOwnedOutputRelease in a separate module for business properties.
---- MODULE ShellOwnedOutputRelease ----

VARIABLES state, event

States == {"Retained", "Releasing", "Released"}
Events == {"Attempt", "Confirm"}
AllowedTerminals == {"Released"}

Init == state = "Retained" /\ event = "NONE"

Next ==
  \/ /\ state = "Retained" /\ state' = "Releasing" /\ event' = "Attempt"
  \/ /\ state = "Releasing" /\ state' = "Releasing" /\ event' = "Attempt"
  \/ /\ state = "Releasing" /\ state' = "Released" /\ event' = "Confirm"

TypeOK == state \in States /\ event \in (Events \cup {"NONE"})

\* Only declared terminals may lack a state-changing successor.
\* Guards are abstracted away; this is not a liveness property.
NoStuck == state \in AllowedTerminals \/ ENABLED (Next /\ state' # state)

Spec == Init /\ [][Next]_<<state, event>>
====
