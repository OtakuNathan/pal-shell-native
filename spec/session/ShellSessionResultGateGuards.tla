---- MODULE ShellSessionResultGateGuards ----
EXTENDS ShellSessionResultGate
CONSTANT RequireDrain
VARIABLES seenExit, settled, flow, drained, spawnFailure, published
vars == <<state,event,seenExit,settled,flow,drained,spawnFailure,published>>
GuardInit == Init /\ seenExit=FALSE /\ settled=FALSE /\ flow=FALSE
             /\ drained=FALSE /\ spawnFailure=FALSE /\ published=FALSE
Step(e) == Next /\ event'=e
Exit == /\ Step("Exit") /\ seenExit'=TRUE
        /\ UNCHANGED <<settled,flow,drained,spawnFailure,published>>
Reap == /\ Step("Reap") /\ seenExit /\ settled'=TRUE
        /\ \E evidence \in BOOLEAN: (~RequireDrain \/ evidence) /\ drained'=evidence
        /\ UNCHANGED <<seenExit,flow,spawnFailure,published>>
SpawnFailure == /\ Step("SpawnFailed") /\ settled'=TRUE /\ spawnFailure'=TRUE
                /\ UNCHANGED <<seenExit,flow,drained,published>>
Flow == /\ Step("FlowComplete") /\ flow'=TRUE
        /\ UNCHANGED <<seenExit,settled,drained,spawnFailure,published>>
Publish == /\ Step("Publish") /\ published'=TRUE
           /\ UNCHANGED <<seenExit,settled,flow,drained,spawnFailure>>
GuardNext == Exit \/ Reap \/ SpawnFailure \/ Flow \/ Publish
GuardSpec == GuardInit /\ [][GuardNext]_vars
OnlyJoinedFacts == published => settled /\ flow /\ (spawnFailure \/ (seenExit /\ drained))
NoPriorSettlement == state \in {"AwaitingProcess","ExitObserved","FlowOnly","ExitAndFlow"} => ~settled
====
