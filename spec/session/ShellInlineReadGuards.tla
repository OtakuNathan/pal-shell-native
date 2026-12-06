---- MODULE ShellInlineReadGuards ----
EXTENDS ShellInlineRead, FiniteSets, Naturals
CONSTANT Unsafe
VARIABLES out, err, pending
vars == <<state,event,out,err,pending>>
GuardInit == Init /\ out=TRUE /\ err=TRUE /\ pending={}
\* Positive stdout/stderr lengths model backend lifetime. Native fixtures
\* also cover empty streams and the actual 256KiB submission boundary.
Start == /\ Next /\ event'="Start" /\ pending'={"readOut"} /\ UNCHANGED <<out,err>>
Callback == /\ pending#{} /\ \E request \in pending: pending'=pending\{request}
            /\ UNCHANGED <<state,event,out,err>>
Progress == /\ Next /\ event'="Progress" /\ pending={}
            /\ pending'={IF state="Out" THEN "readOut" ELSE "readErr"} /\ UNCHANGED <<out,err>>
Advance == /\ Next /\ event'="Next" /\ pending={}
           /\ pending'={IF state="Out" THEN "readErr" ELSE "closeOut"} /\ UNCHANGED <<out,err>>
Fail == /\ Next /\ event'="Fail" /\ pending={} /\ pending'={"closeOut"} /\ UNCHANGED <<out,err>>
CloseOut == /\ Next /\ state="ClosingOut" /\ event'="Close" /\ (Unsafe \/ pending={})
            /\ out'=FALSE /\ pending'=pending\cup{"closeErr"} /\ UNCHANGED err
CloseErr == /\ Next /\ state="ClosingErr" /\ event'="Close" /\ (Unsafe \/ pending={})
            /\ err'=FALSE /\ UNCHANGED <<out,pending>>
Join == /\ Next /\ event'="Join" /\ UNCHANGED <<out,err,pending>>
GuardSpec == GuardInit /\ [][Start \/ Callback \/ Progress \/ Advance \/ Fail \/ CloseOut \/ CloseErr \/ Join]_vars
PhysicalSnapshot == /\ Cardinality(pending)<=1
                    /\ (("readOut" \in pending \/ "closeOut" \in pending) => out)
                    /\ (("readErr" \in pending \/ "closeErr" \in pending) => err)
                    /\ (state \in {"Ready","Joined"} => ~out /\ ~err /\ pending={})
====
