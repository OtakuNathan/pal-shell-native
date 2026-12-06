---- MODULE ShellHostRecoveryGuards ----
EXTENDS ShellHostRecovery, Naturals
CONSTANT RequireJoinEvidence
VARIABLES active, attempts, waiter, maximum
vars == <<state,event,active,attempts,waiter,maximum>>
GuardInit == Init /\ active=FALSE /\ attempts=0 /\ waiter \in BOOLEAN /\ maximum \in 1..5
HostReturn == /\ state \in {"InFlight","Draining"} /\ active
              /\ active'=FALSE /\ UNCHANGED <<state,event,attempts,waiter,maximum>>
FlowStep == /\ Next
  /\ (CASE event'="Claim" -> /\ ~waiter /\ attempts<maximum /\ attempts'=attempts+1 /\ active'=TRUE
       [] event'="Retry" -> /\ ~active /\ attempts<maximum /\ UNCHANGED <<active,attempts>>
       [] event'="Park" -> /\ waiter /\ attempts=0 /\ UNCHANGED <<active,attempts>>
       [] event'="Finish" -> /\ (~RequireJoinEvidence \/ ~active) /\ UNCHANGED <<active,attempts>>
       [] OTHER -> UNCHANGED <<active,attempts>>)
  /\ UNCHANGED <<waiter,maximum>>
GuardSpec == GuardInit /\ [][FlowStep \/ HostReturn]_vars
GuardType == TypeOK /\ active \in BOOLEAN /\ attempts \in 0..5 /\ waiter \in BOOLEAN /\ maximum \in 1..5
PhysicalJoin == state="Joined" => ~active
BoundedAttempts == attempts<=maximum
WaiterHasNoHostAttempt == waiter => attempts=0
====
