---- MODULE ShellPhysicalJoinGuards ----
EXTENDS ShellPhysicalJoin, Naturals
CONSTANTS MaxPins, RequireDrain
VARIABLES pins
vars == <<state,event,pins>>
GuardInit == Init /\ pins=0
Step(e) == Next /\ event'=e
Pin == /\ Step("Pin") /\ pins<MaxPins /\ pins'=pins+1
Unpin == /\ Step("Unpin") /\ pins>0 /\ pins'=pins-1
         /\ (IF state="Attached" THEN state'="Attached"
             ELSE IF pins'=0 THEN state'="Joined" ELSE state'="Retired")
Retire == /\ Step("Retire")
          /\ (IF state'="Joined" THEN (~RequireDrain \/ pins=0) ELSE pins>0)
          /\ UNCHANGED pins
GuardNext == Pin \/ Unpin \/ Retire
GuardSpec == GuardInit /\ [][GuardNext]_vars
PinsBounded == pins \in 0..MaxPins
NoEarlyJoin == state="Joined" => pins=0
RetiredNeedsReceipt == state="Retired" => pins>0
====
