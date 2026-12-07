---- MODULE ShellWireDfaGuards ----
EXTENDS ShellWireDfa, Naturals
CONSTANTS RequireMonotonic
VARIABLES last_id, violated
vars == <<state,event,last_id,violated>>
GuardInit == Init /\ last_id=0 /\ violated=FALSE
Hello == /\ Next /\ event'="Hello" /\ UNCHANGED <<last_id,violated>>
ConsumeGrant == /\ Next /\ event'="ConsumeGrant" /\ UNCHANGED <<last_id,violated>>
AuthOk == /\ Next /\ event'="AuthOk" /\ UNCHANGED <<last_id,violated>>
AuthFail == /\ Next /\ event'="AuthFail" /\ UNCHANGED <<last_id,violated>>
Request == \E id \in 1..3:
           /\ Next /\ event'="Request"
           /\ (~RequireMonotonic \/ id > last_id)
           /\ last_id' = IF id > last_id THEN id ELSE last_id
           /\ violated' = (violated \/ id <= last_id)
Response == /\ Next /\ event'="Response" /\ UNCHANGED <<last_id,violated>>
Push == /\ Next /\ event'="Push" /\ UNCHANGED <<last_id,violated>>
Malformed == /\ Next /\ event'="Malformed" /\ UNCHANGED <<last_id,violated>>
Close == /\ Next /\ event'="Close" /\ UNCHANGED <<last_id,violated>>
GuardNext == ConsumeGrant \/ Hello \/ AuthOk \/ AuthFail \/ Request \/ Response \/ Push \/ Malformed \/ Close
GuardSpec == GuardInit /\ [][GuardNext]_vars
BoundedId == last_id \in 0..3
NoEarlyMultiplex == last_id>0 => state \in {"Multiplexed", "Rejected", "Closed"}
MonotonicIds == ~violated
====
