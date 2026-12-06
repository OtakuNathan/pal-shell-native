---- MODULE ShellPendingOutputGuards ----
EXTENDS ShellPendingOutput
\* The native pending-output commit selector only. Physical FF ACK/retry and
\* separately authorized observation ACKs are outside this bounded abstraction.
CONSTANT RequireProof
VARIABLES prepared, failed, reader, covers, acked, badAck
vars == <<state,event,prepared,failed,reader,covers,acked,badAck>>
GuardInit == Init /\ prepared=FALSE /\ failed=FALSE /\ reader \in BOOLEAN
             /\ covers \in BOOLEAN /\ acked=FALSE /\ badAck=FALSE
FlowStep == /\ Next
  /\ (event'="Commit" => (prepared \/ failed))
  /\ prepared'=(prepared \/ event'="Prepare") /\ failed'=(failed \/ event'="Fail")
  /\ UNCHANGED <<reader,covers,acked,badAck>>
Durable == prepared /\ ~failed /\ ~reader /\ covers
ObserveACK == /\ state="Delivered" /\ ~acked /\ (~RequireProof \/ Durable)
              /\ acked'=TRUE /\ badAck'=(badAck \/ ~Durable)
              /\ UNCHANGED <<state,event,prepared,failed,reader,covers>>
GuardSpec == GuardInit /\ [][FlowStep \/ ObserveACK]_vars
GuardType == TypeOK /\ prepared \in BOOLEAN /\ failed \in BOOLEAN /\ reader \in BOOLEAN
             /\ covers \in BOOLEAN /\ acked \in BOOLEAN /\ badAck \in BOOLEAN
DurableBeforeACK == ~badAck
====
