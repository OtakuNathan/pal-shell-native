---- MODULE ShellReplyWriterGuards ----
EXTENDS ShellReplyWriter, Naturals
CONSTANTS RequireReceipt, MaxQueued, MaxFrame
VARIABLES receipt, queued, active
vars == <<state,event,receipt,queued,active>>
GuardInit == Init /\ receipt=FALSE /\ queued=0 /\ active=0
Stop == /\ Next /\ event'="Stop" /\ UNCHANGED <<receipt,queued,active>>
OSClose == /\ state="Stopping" /\ ~receipt /\ receipt'=TRUE /\ UNCHANGED <<state,event,queued,active>>
HandleClose == /\ Next /\ event'="HandleClose" /\ (~RequireReceipt \/ receipt)
               /\ UNCHANGED <<receipt,queued,active>>
Join == /\ Next /\ event'="Join" /\ UNCHANGED <<receipt,queued,active>>
Offer(n) == /\ state="Open" /\ queued+n<=MaxQueued /\ queued'=queued+n
            /\ UNCHANGED <<state,event,receipt,active>>
Take(n) == /\ state="Open" /\ active=0 /\ queued>=n /\ active'=n /\ queued'=queued-n
           /\ UNCHANGED <<state,event,receipt>>
Send(n) == /\ state \in {"Open","Stopping"} /\ active>=n /\ active'=active-n
           /\ UNCHANGED <<state,event,receipt,queued>>
GuardNext == Stop \/ OSClose \/ HandleClose \/ Join \/
             (\E n \in 1..MaxFrame: Offer(n) \/ Take(n) \/ Send(n))
GuardSpec == GuardInit /\ [][GuardNext]_vars
Budget == queued \in 0..MaxQueued /\ active \in 0..MaxFrame
NoEarlyJoin == state \in {"HandleClosed","Joined"} => receipt
====
