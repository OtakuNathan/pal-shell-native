---- MODULE ShellOutputChunkGuards ----
EXTENDS ShellOutputChunk, Naturals
CONSTANT Unsafe
VARIABLES descriptor, pending, used, failed, published
vars == <<state,event,descriptor,pending,used,failed,published>>
Goal == 2
GuardInit == Init /\ descriptor=FALSE /\ pending=FALSE /\ used=0 /\ failed=FALSE /\ published=FALSE
Start == /\ Next /\ event'="Start" /\ UNCHANGED <<descriptor,pending,used,failed,published>>
Opened == /\ Next /\ event'="Opened" /\ descriptor'=TRUE /\ UNCHANGED <<pending,used,failed,published>>
OpenFailed == /\ Next /\ event'="OpenFailed" /\ failed'=TRUE /\ UNCHANGED <<descriptor,pending,used,published>>
Read == /\ Next /\ event'="Read" /\ UNCHANGED <<descriptor,pending,used,failed,published>>
Progress == /\ Next /\ event'="Progress" /\ used<Goal /\ used'=used+1
            /\ UNCHANGED <<descriptor,pending,failed,published>>
Finish == \E error \in BOOLEAN:
          /\ Next /\ event'="Finish" /\ (error \/ (state="Reading" /\ used=Goal))
          /\ failed'=error /\ pending'=TRUE /\ UNCHANGED <<descriptor,used,published>>
\* Physical close completion is external to the generated business topology.
\* Only after that callback detaches the backend may Closed publish readiness.
BackendClose == /\ state="Closing" /\ pending /\ pending'=FALSE
                /\ UNCHANGED <<state,event,descriptor,used,failed,published>>
Closed == /\ Next /\ event'="Closed" /\ (Unsafe \/ ~pending)
          /\ descriptor'=FALSE /\ UNCHANGED <<pending,used,failed,published>>
Join == /\ Next /\ event'="Join" /\ published'=~failed
        /\ UNCHANGED <<descriptor,pending,used,failed>>
GuardSpec == GuardInit /\ [][Start \/ Opened \/ OpenFailed \/ Read \/ Progress \/ Finish \/ BackendClose \/ Closed \/ Join]_vars
PhysicalReceipt == /\ (state \in {"Ready","Joined"} => ~descriptor /\ ~pending)
                   /\ (published => state="Joined" /\ used=Goal /\ ~failed)
====
