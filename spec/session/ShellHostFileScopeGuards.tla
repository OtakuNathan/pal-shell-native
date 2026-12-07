---- MODULE ShellHostFileScopeGuards ----
EXTENDS ShellHostFileScope, Integers
CONSTANTS MaxItems, MaxRev, RequirePending
VARIABLES revision, acked, pending, live, staged_total, committed_total
vars == <<state,event,revision,acked,pending,live,staged_total,committed_total>>
GuardInit == Init /\ revision=0 /\ acked=-1 /\ pending=0 /\ live=0 /\ staged_total=0 /\ committed_total=0
Stage == /\ Next /\ event'="Stage" /\ pending<MaxItems /\ revision<MaxRev /\ staged_total<MaxRev
         /\ pending'=pending+1 /\ revision'=revision+1 /\ staged_total'=staged_total+1
         /\ UNCHANGED <<acked,live,committed_total>>
Commit == /\ Next /\ event'="Commit" /\ (~RequirePending \/ pending>0)
          /\ live<MaxItems /\ revision<MaxRev /\ committed_total<MaxRev
          /\ pending'=IF pending>0 THEN pending-1 ELSE 0
          /\ live'=live+1 /\ revision'=revision+1 /\ committed_total'=committed_total+1
          /\ UNCHANGED <<acked,staged_total>>
Discard == /\ Next /\ event'="Discard" /\ pending>0 /\ revision<MaxRev
           /\ pending'=pending-1 /\ revision'=revision+1 /\ UNCHANGED <<acked,live,staged_total,committed_total>>
RetireResult == /\ Next /\ event'="RetireResult" /\ live>0 /\ revision<MaxRev
                /\ live'=live-1 /\ revision'=revision+1 /\ UNCHANGED <<acked,pending,staged_total,committed_total>>
UpdateVisible == /\ Next /\ event'="UpdateVisible" /\ revision<MaxRev
                 /\ revision'=revision+1 /\ UNCHANGED <<acked,pending,live,staged_total,committed_total>>
AckSync == /\ Next /\ event'="AckSync" /\ acked<revision
           /\ acked'=revision /\ UNCHANGED <<revision,pending,live,staged_total,committed_total>>
CloseScope == /\ Next /\ event'="CloseScope" /\ revision<MaxRev
              /\ live'=0 /\ pending'=0 /\ revision'=revision+1 /\ UNCHANGED <<acked,staged_total,committed_total>>
GuardNext == Stage \/ Commit \/ Discard \/ RetireResult \/ UpdateVisible \/ AckSync \/ CloseScope
GuardSpec == GuardInit /\ [][GuardNext]_vars
AckBounded == acked <= revision
ClosedClean == state="Closed" => (live=0 /\ pending=0)
CommittedBoundedByStaged == committed_total <= staged_total
====
