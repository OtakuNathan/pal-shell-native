---- MODULE ShellRpcPendingGuards ----
EXTENDS ShellRpcPending, Naturals
CONSTANTS RequireSettled
VARIABLES settlements, deliveries
vars == <<state,event,settlements,deliveries>>
GuardInit == Init /\ settlements=0 /\ deliveries=0
Settle == /\ Next /\ event'="Settle" /\ settlements=0 /\ settlements'=1 /\ UNCHANGED deliveries
Deliver == /\ Next /\ event'="Deliver" /\ (~RequireSettled \/ settlements=1)
           /\ deliveries=0 /\ deliveries'=1 /\ UNCHANGED settlements
UnsafeEarlyDeliver == /\ ~RequireSettled /\ state="Active" /\ deliveries=0
                      /\ state'="Delivered" /\ event'="Deliver" /\ deliveries'=1 /\ UNCHANGED settlements
GuardNext == Settle \/ Deliver \/ UnsafeEarlyDeliver
GuardSpec == GuardInit /\ [][GuardNext]_vars
ExactlyOnce == settlements \in 0..1 /\ deliveries \in 0..1
DeliveredRequiresSettled == state="Delivered" => (settlements=1 /\ deliveries=1)
====
