---- MODULE ShellHubRegistryGuards ----
EXTENDS ShellHubRegistry, Naturals
CONSTANTS RequireZeroActive
VARIABLES active
vars == <<state,event,active>>
GuardInit == Init /\ active=0
AddTarget == /\ Next /\ event'="AddTarget" /\ UNCHANGED active
UpsertTarget == /\ Next /\ event'="UpsertTarget" /\ UNCHANGED active
Freeze == /\ Next /\ event'="Freeze" /\ UNCHANGED active
BeginDispatch == /\ Next /\ event'="BeginDispatch" /\ active<3 /\ active'=active+1
EndDispatch == /\ Next /\ event'="EndDispatch" /\ active>0 /\ active'=active-1
BeginClose == /\ Next /\ event'="BeginClose" /\ active>0 /\ UNCHANGED active
BeginCloseIdle == /\ Next /\ event'="BeginCloseIdle" /\ (~RequireZeroActive \/ active=0) /\ UNCHANGED active
FinishClose == /\ Next /\ event'="FinishClose" /\ (~RequireZeroActive \/ active=0) /\ UNCHANGED active
GuardNext == AddTarget \/ UpsertTarget \/ Freeze \/ BeginDispatch \/ EndDispatch \/ BeginClose \/ BeginCloseIdle \/ FinishClose
GuardSpec == GuardInit /\ [][GuardNext]_vars
BoundedActive == active \in 0..3
NoDispatchOutsideOpen == active>0 => state \in {"Open", "Closing"}
NoCloseWithActive == state="Closed" => active=0
====
