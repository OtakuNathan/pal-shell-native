---- MODULE ShellLocalFrameGuards ----
EXTENDS ShellLocalFrame, Naturals
CONSTANT Unsafe
VARIABLES length, last, before, accepted
vars == <<state,event,length,last,before,accepted>>
GuardInit == Init /\ length=0 /\ last=0 /\ before=0 /\ accepted=FALSE
\* 8..9 represents the concrete 8..1MiB interval; adjacent rejected values
\* model both boundary sides. Native fixtures cover the exact integer limits.
Header == \E size \in 7..10:
          /\ Next /\ event'="HeaderReady" /\ (Unsafe \/ size \in 8..9)
          /\ length'=size /\ accepted'=FALSE /\ UNCHANGED <<last,before>>
Complete == \E id \in 0..2:
            /\ Next /\ event'="FrameReady" /\ (Unsafe \/ id>last)
            /\ before'=last /\ last'=id /\ accepted'=TRUE /\ UNCHANGED length
Advance == /\ Next /\ event'="Next" /\ length'=0 /\ accepted'=FALSE
           /\ UNCHANGED <<last,before>>
Fail == /\ Next /\ event'="Fail" /\ accepted'=FALSE
        /\ UNCHANGED <<length,last,before>>
GuardSpec == GuardInit /\ [][Header \/ Complete \/ Advance \/ Fail]_vars
ValidFrame == (state \in {"Body","Ready"} => length \in 8..9) /\ (accepted => last>before)
====
