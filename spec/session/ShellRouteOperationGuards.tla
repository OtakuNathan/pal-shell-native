---- MODULE ShellRouteOperationGuards ----
EXTENDS ShellRouteOperation
CONSTANT RequireProof
VARIABLES owned, currentEpoch, consumed, resultReturned, grantReturned, badResolve, badSign
vars == <<state,event,owned,currentEpoch,consumed,resultReturned,grantReturned,badResolve,badSign>>
GuardInit == Init /\ owned=TRUE /\ currentEpoch=TRUE /\ consumed=FALSE
             /\ resultReturned=FALSE /\ grantReturned=FALSE /\ badResolve=FALSE /\ badSign=FALSE
CurrentResult == owned /\ currentEpoch /\ ~consumed /\ resultReturned
FlowStep == /\ Next
  /\ (event'="Resolve" => (~RequireProof \/ CurrentResult))
  /\ (event'="Sign" => (~RequireProof \/ grantReturned))
  /\ badResolve'=(badResolve \/ (event'="Resolve" /\ ~CurrentResult))
  /\ badSign'=(badSign \/ (event'="Sign" /\ ~grantReturned))
  /\ owned'=(owned /\ event'#"Retire")
  /\ UNCHANGED <<currentEpoch,consumed,resultReturned,grantReturned>>
ReturnResult == /\ ~resultReturned /\ resultReturned'=TRUE
                /\ UNCHANGED <<state,event,owned,currentEpoch,consumed,grantReturned,badResolve,badSign>>
ReturnGrant == /\ ~grantReturned /\ grantReturned'=TRUE
               /\ UNCHANGED <<state,event,owned,currentEpoch,consumed,resultReturned,badResolve,badSign>>
InvalidateEpoch == /\ currentEpoch /\ currentEpoch'=FALSE
                   /\ UNCHANGED <<state,event,owned,consumed,resultReturned,grantReturned,badResolve,badSign>>
Consume == /\ ~consumed /\ consumed'=TRUE
           /\ UNCHANGED <<state,event,owned,currentEpoch,resultReturned,grantReturned,badResolve,badSign>>
GuardSpec == GuardInit /\ [][FlowStep \/ ReturnResult \/ ReturnGrant \/ InvalidateEpoch \/ Consume]_vars
GuardType == TypeOK /\ owned \in BOOLEAN /\ currentEpoch \in BOOLEAN /\ consumed \in BOOLEAN
             /\ resultReturned \in BOOLEAN /\ grantReturned \in BOOLEAN /\ badResolve \in BOOLEAN /\ badSign \in BOOLEAN
RouteReceipts == ~badResolve /\ ~badSign
====
