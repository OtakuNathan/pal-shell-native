---- MODULE ShellRpcChannelGuards ----
EXTENDS ShellRpcChannel, Naturals
CONSTANTS RequireZeroHandles
VARIABLES open_handles
vars == <<state,event,open_handles>>
GuardInit == Init /\ open_handles=0
HandleInit == /\ Next /\ event'="HandleInit" /\ open_handles<3 /\ open_handles'=open_handles+1
Ready == /\ Next /\ event'="Ready" /\ open_handles=3 /\ UNCHANGED open_handles
Close == /\ Next /\ event'="Close" /\ open_handles>0 /\ UNCHANGED open_handles
CloseEmpty == /\ Next /\ event'="CloseEmpty" /\ open_handles=0 /\ UNCHANGED open_handles
HandleClosed == /\ Next /\ event'="HandleClosed" /\ open_handles>1 /\ open_handles'=open_handles-1
HandleClosedLast == /\ Next /\ event'="HandleClosedLast" /\ open_handles>0
                    /\ (~RequireZeroHandles \/ open_handles=1) /\ open_handles'=open_handles-1
GuardNext == HandleInit \/ Ready \/ Close \/ CloseEmpty \/ HandleClosed \/ HandleClosedLast
GuardSpec == GuardInit /\ [][GuardNext]_vars
BoundedHandles == open_handles \in 0..3
OpenHasHandles == state="Open" => open_handles=3
NoEarlyClose == state="Closed" => open_handles=0
====
