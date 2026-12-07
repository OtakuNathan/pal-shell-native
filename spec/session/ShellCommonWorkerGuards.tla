---- MODULE ShellCommonWorkerGuards ----
EXTENDS ShellCommonWorker, Naturals
CONSTANTS RequireZeroActive
VARIABLES active_ops
vars == <<state,event,active_ops>>
GuardInit == Init /\ active_ops=0
BeginDrain == /\ Next /\ event'="BeginDrain" /\ UNCHANGED active_ops
ResumeOpen == /\ Next /\ event'="ResumeOpen" /\ UNCHANGED active_ops
AdmitOp == /\ Next /\ event'="AdmitOp" /\ active_ops<3 /\ active_ops'=active_ops+1
SettleOp == /\ Next /\ event'="SettleOp" /\ active_ops>0 /\ active_ops'=active_ops-1
BeginClose == /\ Next /\ event'="BeginClose" /\ active_ops>0 /\ UNCHANGED active_ops
BeginCloseIdle == /\ Next /\ event'="BeginCloseIdle" /\ (~RequireZeroActive \/ active_ops=0) /\ UNCHANGED active_ops
FinishClose == /\ Next /\ event'="FinishClose" /\ (~RequireZeroActive \/ active_ops=0) /\ UNCHANGED active_ops
GuardNext == BeginDrain \/ ResumeOpen \/ AdmitOp \/ SettleOp \/ BeginClose \/ BeginCloseIdle \/ FinishClose
GuardSpec == GuardInit /\ [][GuardNext]_vars
BoundedActive == active_ops \in 0..3
NoEarlyClose == state="Closed" => active_ops=0
====
