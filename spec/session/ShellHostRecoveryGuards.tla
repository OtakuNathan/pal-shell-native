---- MODULE ShellHostRecoveryGuards ----
EXTENDS ShellHostRecovery, Naturals
CONSTANT RequireJoinEvidence
VARIABLES active, attempts
vars == <<state,event,active,attempts>>
GuardInit == Init /\ active=FALSE /\ attempts=0
HostReturn == /\ state \in {"InFlight","Draining"} /\ active
              /\ active'=FALSE /\ UNCHANGED <<state,event,attempts>>
FlowStep == /\ Next
  /\ CASE event'="Claim" -> /\ attempts<5 /\ attempts'=attempts+1 /\ active'=TRUE
       [] event'="Retry" -> /\ ~active /\ attempts<5 /\ UNCHANGED <<active,attempts>>
       [] event'="Finish" -> /\ (~RequireJoinEvidence \/ ~active) /\ UNCHANGED <<active,attempts>>
       [] OTHER -> UNCHANGED <<active,attempts>>
GuardSpec == GuardInit /\ [][FlowStep \/ HostReturn]_vars
GuardType == TypeOK /\ active \in BOOLEAN /\ attempts \in 0..5
PhysicalJoin == state="Joined" => ~active
BoundedAttempts == attempts<=5
====
