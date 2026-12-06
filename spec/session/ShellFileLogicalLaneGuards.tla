---- MODULE ShellFileLogicalLaneGuards ----
EXTENDS ShellFileLogicalLane, Naturals
CONSTANT Unsafe
VARIABLES callers, stopped, ticket, authority
vars == <<state,event,callers,stopped,ticket,authority>>
GuardInit == Init /\ callers=0 /\ stopped=FALSE /\ ticket=FALSE /\ authority=TRUE
Acquire == /\ ~stopped /\ callers<2 /\ callers'=callers+1
           /\ UNCHANGED <<state,event,stopped,ticket,authority>>
Consume == /\ callers>0 /\ callers'=callers-1 /\ UNCHANGED <<state,event,stopped,ticket,authority>>
StopAdmission == /\ ~stopped /\ stopped'=TRUE /\ ticket'=TRUE /\ UNCHANGED <<state,event,callers,authority>>
Fault == /\ Next /\ event'="Fault" /\ callers>0 /\ authority'=FALSE /\ UNCHANGED <<callers,stopped,ticket>>
Close == /\ Next /\ event'="Close" /\ stopped /\ ticket /\ (Unsafe \/ callers=0)
         /\ authority'=FALSE /\ UNCHANGED <<callers,stopped,ticket>>
Join == /\ Next /\ event'="Join" /\ ticket'=FALSE /\ UNCHANGED <<callers,stopped,authority>>
GuardSpec == GuardInit /\ [][Acquire \/ Consume \/ StopAdmission \/ Fault \/ Close \/ Join]_vars
JoinedQuiescent == /\ (state \in {"Closing","Joined"} => callers=0 /\ stopped)
                   /\ (state="Joined" => ~ticket)
                   /\ (state#"Open" => ~authority)
====
