---- MODULE ShellLocalAdmissionGuards ----
EXTENDS ShellLocalAdmission, LocalAdmission, Naturals
VARIABLES generation, delivered, requested, known, sessionId, outputId
vars == <<state,event,generation,delivered,requested,known,sessionId,outputId>>
GuardInit == Init /\ generation=1 /\ delivered=FALSE /\ requested=FALSE /\ known=FALSE
             /\ sessionId=0 /\ outputId=0
Step(e) == Next /\ event'=e
Frame == \E q,k \in BOOLEAN, s,o \in 0..2:
           /\ requested'=q /\ known'=k /\ sessionId'=s /\ outputId'=o
           /\ delivered'=Accept(state="Closed",q,k,s,o,generation)
           /\ UNCHANGED <<state,event,generation>>
Close == /\ Step("Close") /\ delivered'=FALSE
         /\ UNCHANGED <<generation,requested,known,sessionId,outputId>>
Replace == /\ Step("Replace") /\ generation=1 /\ generation'=2 /\ delivered'=FALSE
           /\ UNCHANGED <<requested,known,sessionId,outputId>>
GuardSpec == GuardInit /\ [][Frame \/ Close \/ Replace]_vars
OnlyCurrent == delivered => state="Open" /\ (~requested \/ known)
                           /\ sessionId \in {0,generation} /\ outputId \in {0,generation}
====
