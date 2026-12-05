\* GENERATED from native/domain/session_clock.inc -- DO NOT EDIT
\* Extend ShellSessionClock in a separate module for business properties.
---- MODULE ShellSessionClock ----

VARIABLES state, event

States == {"Created", "RunningWatched", "RunningUnwatched", "StoppedWatched", "StoppedUnwatched"}
Events == {"Start", "Watch", "Unwatch", "Extend", "Fire", "Stop"}
AllowedTerminals == {"StoppedUnwatched"}

Init == state = "Created" /\ event = "NONE"

Next ==
  \/ /\ state = "Created" /\ state' = "RunningWatched" /\ event' = "Start"
  \/ /\ state = "Created" /\ state' = "StoppedWatched" /\ event' = "Stop"
  \/ /\ state = "RunningWatched" /\ state' = "RunningWatched" /\ event' = "Watch"
  \/ /\ state = "RunningUnwatched" /\ state' = "RunningWatched" /\ event' = "Watch"
  \/ /\ state = "RunningWatched" /\ state' = "RunningUnwatched" /\ event' = "Unwatch"
  \/ /\ state = "RunningUnwatched" /\ state' = "RunningUnwatched" /\ event' = "Unwatch"
  \/ /\ state = "StoppedWatched" /\ state' = "StoppedUnwatched" /\ event' = "Unwatch"
  \/ /\ state = "StoppedUnwatched" /\ state' = "StoppedUnwatched" /\ event' = "Unwatch"
  \/ /\ state = "RunningWatched" /\ state' = "RunningWatched" /\ event' = "Extend"
  \/ /\ state = "RunningUnwatched" /\ state' = "RunningUnwatched" /\ event' = "Extend"
  \/ /\ state = "RunningWatched" /\ state' = "RunningWatched" /\ event' = "Fire"
  \/ /\ state = "RunningWatched" /\ state' = "StoppedWatched" /\ event' = "Stop"
  \/ /\ state = "RunningUnwatched" /\ state' = "StoppedUnwatched" /\ event' = "Stop"
  \/ /\ state = "StoppedWatched" /\ state' = "StoppedWatched" /\ event' = "Stop"
  \/ /\ state = "StoppedUnwatched" /\ state' = "StoppedUnwatched" /\ event' = "Stop"

TypeOK == state \in States /\ event \in (Events \cup {"NONE"})

\* Only declared terminals may lack a state-changing successor.
\* Guards are abstracted away; this is not a liveness property.
NoStuck == state \in AllowedTerminals \/ ENABLED (Next /\ state' # state)

Spec == Init /\ [][Next]_<<state, event>>
====
