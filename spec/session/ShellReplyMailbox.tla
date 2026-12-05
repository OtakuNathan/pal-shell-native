---- MODULE ShellReplyMailbox ----
EXTENDS Naturals, FiniteSets, Sequences
CONSTANTS Producers, MaxQueued, RequireVisibility
VARIABLES phase, sizes, queue, ordered, taken, queued, owed, wake, running
vars == <<phase,sizes,queue,ordered,taken,queued,owed,wake,running>>
Phases == {"Free","Reserved","Exchanged","Linked","Taken","Failed"}
Init == /\ phase=[p \in Producers |-> "Free"]
        /\ sizes=[p \in Producers |-> 0]
        /\ queue= << >> /\ ordered= << >> /\ taken= << >> /\ queued=0
        /\ owed={} /\ wake=FALSE /\ running=FALSE
Reserve(p,n) == /\ phase[p]="Free" /\ queued+n<=MaxQueued
                /\ phase'=[phase EXCEPT ![p]="Reserved"]
                /\ sizes'=[sizes EXCEPT ![p]=n] /\ queued'=queued+n
                /\ UNCHANGED <<queue,ordered,taken,owed,wake,running>>
AllocFail(p) == /\ phase[p]="Reserved" /\ phase'=[phase EXCEPT ![p]="Failed"]
                /\ queued'=queued-sizes[p]
                /\ UNCHANGED <<sizes,queue,ordered,taken,owed,wake,running>>
Exchange(p) == /\ phase[p]="Reserved" /\ phase'=[phase EXCEPT ![p]="Exchanged"]
               /\ queue'=Append(queue,p) /\ ordered'=Append(ordered,p)
               /\ UNCHANGED <<sizes,taken,queued,owed,wake,running>>
Link(p) == /\ phase[p]="Exchanged" /\ phase'=[phase EXCEPT ![p]="Linked"]
           /\ owed'=owed \cup {p}
           /\ UNCHANGED <<sizes,queue,ordered,taken,queued,wake,running>>
Notify(p) == /\ p \in owed /\ owed'=owed \ {p} /\ wake'=TRUE
             /\ UNCHANGED <<phase,sizes,queue,ordered,taken,queued,running>>
ClaimWake == /\ wake /\ ~running /\ running'=TRUE /\ wake'=FALSE
             /\ UNCHANGED <<phase,sizes,queue,ordered,taken,queued,owed>>
Visible == IF Len(queue)>0 THEN phase[Head(queue)]="Linked" ELSE FALSE
Take == /\ running /\ Visible /\ LET p == Head(queue) IN
           /\ phase'=[phase EXCEPT ![p]="Taken"] /\ queued'=queued-sizes[p]
           /\ queue'=Tail(queue) /\ taken'=Append(taken,p)
        /\ UNCHANGED <<sizes,ordered,owed,wake,running>>
Idle == /\ running /\ (~Visible \/ ~RequireVisibility) /\ running'=FALSE
        /\ UNCHANGED <<phase,sizes,queue,ordered,taken,queued,owed,wake>>
Next == (\E p \in Producers: (\E n \in 1..2: Reserve(p,n)) \/ AllocFail(p) \/ Exchange(p) \/ Link(p) \/ Notify(p))
        \/ ClaimWake \/ Take \/ Idle
Spec == Init /\ [][Next]_vars
Pending == {p \in Producers: phase[p] \in {"Reserved","Exchanged","Linked"}}
ByteAccount == /\ queued \in 0..MaxQueued
               /\ queued=Cardinality({p \in Pending: sizes[p]=1})+2*Cardinality({p \in Pending: sizes[p]=2})
FIFO == ordered=taken \o queue
NoLostWake == (Visible /\ ~running) => (wake \/ owed#{})
====
