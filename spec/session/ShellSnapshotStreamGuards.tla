---- MODULE ShellSnapshotStreamGuards ----
EXTENDS ShellSnapshotStream, Naturals
CONSTANTS RequireFdClosed
VARIABLES stream, fd_open
vars == <<state,event,stream,fd_open>>
GuardInit == Init /\ stream=0 /\ fd_open=FALSE
EmitHeader == /\ Next /\ event'="EmitHeader" /\ ~fd_open /\ UNCHANGED <<stream,fd_open>>
OpenFd == /\ state="StreamHeading" /\ ~fd_open /\ fd_open'=TRUE /\ UNCHANGED <<state,event,stream>>
EmitHeading == /\ Next /\ event'="EmitHeading" /\ UNCHANGED <<stream,fd_open>>
EmitBody == /\ Next /\ event'="EmitBody" /\ UNCHANGED <<stream,fd_open>>
CloseFd == /\ state \in {"StreamHeading","StreamBody"} /\ fd_open /\ fd_open'=FALSE /\ UNCHANGED <<state,event,stream>>
FinishStream == /\ Next /\ event'="FinishStream" /\ (~RequireFdClosed \/ ~fd_open) /\ UNCHANGED <<stream,fd_open>>
NextStream == /\ Next /\ event'="NextStream" /\ stream=0 /\ ~fd_open /\ stream'=1 /\ UNCHANGED fd_open
Complete == /\ Next /\ event'="Complete" /\ stream=1 /\ (~RequireFdClosed \/ ~fd_open) /\ UNCHANGED <<stream,fd_open>>
Fail == /\ Next /\ event'="Fail" /\ (~RequireFdClosed \/ ~fd_open) /\ UNCHANGED <<stream,fd_open>>
GuardNext == EmitHeader \/ OpenFd \/ EmitHeading \/ EmitBody \/ CloseFd \/ FinishStream \/ NextStream \/ Complete \/ Fail
GuardSpec == GuardInit /\ [][GuardNext]_vars
StreamRange == stream \in 0..1
NoLeakedFd == state \in {"Done","Failed"} => ~fd_open
====
