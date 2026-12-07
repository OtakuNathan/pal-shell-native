---- MODULE ShellHostRecoveryGuards ----
EXTENDS ShellHostRecovery, Naturals
CONSTANT RequireJoinEvidence
VARIABLES active, attempts, waiter, maximum, periodic
vars == <<state,event,active,attempts,waiter,maximum,periodic>>
GuardInit == Init /\ active=FALSE /\ attempts=0 /\ waiter \in BOOLEAN /\ maximum \in 1..5
             /\ periodic \in BOOLEAN /\ ~(waiter /\ periodic)
HostReturn == /\ state \in {"InFlight","Draining"} /\ active
              /\ active'=FALSE /\ UNCHANGED <<state,event,attempts,waiter,maximum,periodic>>
FlowStep == /\ Next
  /\ (CASE event'="Claim" -> /\ ~waiter /\ (periodic \/ attempts<maximum)
                             /\ attempts'=(IF periodic /\ attempts=6 THEN 6 ELSE attempts+1) /\ active'=TRUE
       [] event'="Retry" -> /\ ~active /\ (periodic \/ attempts<maximum) /\ UNCHANGED <<active,attempts>>
       [] event'="Park" -> /\ waiter /\ attempts=0 /\ UNCHANGED <<active,attempts>>
       [] event'="Finish" -> /\ (~RequireJoinEvidence \/ ~active) /\ UNCHANGED <<active,attempts>>
       [] OTHER -> UNCHANGED <<active,attempts>>)
  /\ UNCHANGED <<waiter,maximum,periodic>>
GuardSpec == GuardInit /\ [][FlowStep \/ HostReturn]_vars
GuardType == TypeOK /\ active \in BOOLEAN /\ attempts \in 0..6 /\ waiter \in BOOLEAN /\ maximum \in 1..5 /\ periodic \in BOOLEAN
PhysicalJoin == state="Joined" => ~active
BoundedAttempts == periodic \/ attempts<=maximum
WaiterHasNoHostAttempt == waiter => attempts=0
====
