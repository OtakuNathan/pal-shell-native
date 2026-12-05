---- MODULE ShellObservationDeliveryGuards ----
EXTENDS ShellObservationDelivery, Naturals
CONSTANTS MaxClaim, RequireCurrentClaim
VARIABLES generation, covered, bytes, delivered, acked, stale
vars == <<state,event,generation,covered,bytes,delivered,acked,stale>>
GuardInit == Init /\ generation=0 /\ covered=FALSE /\ bytes=0
             /\ delivered=FALSE /\ acked=FALSE /\ stale=FALSE
Step(e) == Next /\ event'=e
Prepare == /\ Step("Prepare")
           /\ UNCHANGED <<generation,covered,bytes,delivered,acked,stale>>
Claim == /\ Step("Claim") /\ generation<MaxClaim /\ generation'=generation+1
         /\ UNCHANGED <<covered,bytes,delivered,acked,stale>>
Abandon == /\ Step("Abandon")
           /\ UNCHANGED <<generation,covered,bytes,delivered,acked,stale>>
Complete == /\ (Step("Commit") \/ Step("Fail"))
            /\ \E token \in 1..MaxClaim:
                 /\ (~RequireCurrentClaim \/ token=generation)
                 /\ stale'=(stale \/ token#generation)
            /\ covered'=TRUE
            /\ delivered'=(event'="Commit")
            /\ bytes'=IF event'="Commit" THEN 1 ELSE 0
            /\ UNCHANGED <<generation,acked>>
Acknowledge == /\ Step("Acknowledge") /\ acked'=TRUE
               /\ UNCHANGED <<generation,covered,bytes,delivered,stale>>
Retire == /\ Step("Retire")
          /\ UNCHANGED <<generation,covered,bytes,delivered,acked,stale>>
GuardNext == Prepare \/ Claim \/ Abandon \/ Complete \/ Acknowledge \/ Retire
GuardSpec == GuardInit /\ [][GuardNext]_vars
GuardType == TypeOK /\ generation \in 0..MaxClaim /\ covered \in BOOLEAN
             /\ bytes \in 0..1 /\ delivered \in BOOLEAN /\ acked \in BOOLEAN /\ stale \in BOOLEAN
HonestCoverage == (bytes=1) <=> delivered
AckRequiresDelivery == acked => delivered /\ covered
CurrentClaim == ~stale
NoPrematureCoverage == state \in {"Pending","Prepared","Claimed"} => ~covered
====
