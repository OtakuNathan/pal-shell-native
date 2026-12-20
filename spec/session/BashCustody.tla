---- MODULE BashCustody ----
EXTENDS BashJob
\* One admitted job. Cancellation is bound before publishing the command.
\* Model signalling attempts, not kernel scheduling or signal delivery.
VARIABLES guardian, bound, paused, direct, evidence
vars == <<guardian, state, event, bound, paused, direct, evidence>>
Start == guardian \in BOOLEAN /\ Init /\ bound = TRUE /\ paused = FALSE /\ direct = FALSE /\ evidence = FALSE
Advance ==
    /\ Next
    /\ UNCHANGED guardian
    /\ CASE event' = "Cancel" -> UNCHANGED <<paused, direct, evidence>>
         [] event' = "Force" -> bound /\ direct' = TRUE /\ UNCHANGED <<paused, evidence>>
         [] event' = "Reap" -> (guardian \/ ~paused) /\ evidence' = TRUE /\ UNCHANGED <<paused, direct>>
         [] event' = "Lose" -> UNCHANGED <<paused, direct, evidence>>
    /\ bound' = (state' \notin AllowedTerminals)
Suspend == bound /\ paused' = ~paused /\ UNCHANGED <<guardian, state, event, bound, direct, evidence>>
Run == Start /\ [][Advance \/ Suspend]_vars
Receipt == (state = "Confirmed") = evidence
Released == (state \in AllowedTerminals) = ~bound
Independent == /\ (guardian /\ bound => ENABLED (Advance /\ event' = "Reap"))
               /\ (state = "Escalated" => direct)
               /\ (state = "Stopping" => ENABLED (Advance /\ event' = "Force"))
               /\ (state = "Escalated" => ENABLED (Advance /\ event' = "Lose"))
====
