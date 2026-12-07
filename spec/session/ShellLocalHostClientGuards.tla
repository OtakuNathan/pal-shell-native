---- MODULE ShellLocalHostClientGuards ----
EXTENDS ShellLocalHostClient, Naturals
CONSTANTS Limit, CleanupLimit, RequireChannelJoin
VARIABLES awaiting, inflight, channel_joined
vars == <<state,event,awaiting,inflight,channel_joined>>
GuardInit == Init /\ awaiting=0 /\ inflight=0 /\ channel_joined=FALSE
Submit == /\ Next /\ event'="Submit" /\ awaiting<Limit /\ inflight<Limit
          /\ awaiting'=awaiting+1 /\ inflight'=inflight+1 /\ UNCHANGED channel_joined
SubmitCleanup == /\ Next /\ event'="SubmitCleanup" /\ awaiting<CleanupLimit /\ inflight<CleanupLimit
                 /\ awaiting'=awaiting+1 /\ inflight'=inflight+1 /\ UNCHANGED channel_joined
Admitted == /\ Next /\ event'="Admitted" /\ awaiting>0
            /\ awaiting'=awaiting-1 /\ UNCHANGED <<inflight,channel_joined>>
Rejected == /\ Next /\ event'="Rejected" /\ awaiting>0 /\ inflight>0
            /\ awaiting'=awaiting-1 /\ inflight'=inflight-1 /\ UNCHANGED channel_joined
EventSettled == /\ Next /\ event'="EventSettled" /\ inflight>0
                /\ inflight'=inflight-1 /\ UNCHANGED <<awaiting,channel_joined>>
TransportLost == /\ Next /\ event'="TransportLost"
                 /\ awaiting'=0 /\ inflight'=0 /\ UNCHANGED channel_joined
Close == /\ Next /\ event'="Close"
         /\ awaiting'=0 /\ inflight'=0 /\ UNCHANGED channel_joined
ChannelJoined == /\ state \in {"Lost","Closing"} /\ ~channel_joined
                 /\ channel_joined'=TRUE /\ UNCHANGED <<state,event,awaiting,inflight>>
Join == /\ Next /\ event'="Join" /\ (~RequireChannelJoin \/ channel_joined)
        /\ UNCHANGED <<awaiting,inflight,channel_joined>>
GuardNext == Submit \/ SubmitCleanup \/ Admitted \/ Rejected \/ EventSettled
             \/ TransportLost \/ Close \/ ChannelJoined \/ Join
GuardSpec == GuardInit /\ [][GuardNext]_vars
Bounded == awaiting \in 0..CleanupLimit /\ inflight \in 0..CleanupLimit
NoPendingWhenClosed == state \in {"Lost","Closing","Closed"} => awaiting=0 /\ inflight=0
NoEarlyClose == state="Closed" => channel_joined
====
