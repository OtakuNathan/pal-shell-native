---- MODULE ShellNoticePumpGuards ----
EXTENDS ShellNoticePump, Naturals
CONSTANT Unsafe
VARIABLE depth
vars == <<state,event,depth>>
GuardInit == Init /\ depth=0
Kick == /\ Next /\ event'="Kick" /\ depth'=1
Submit == /\ Next /\ event'="Submit" /\ UNCHANGED depth
\* Inline completion resumes the existing pump frame. Recursively entering
\* another drain would nest a frame for each immediate failure/completion.
InlineDone == /\ Next /\ event'="InlineDone" /\ depth'=IF Unsafe THEN depth+1 ELSE depth
Suspended == /\ Next /\ event'="Suspended" /\ depth'=0
AsyncDone == /\ Next /\ event'="AsyncDone" /\ depth'=1
Empty == /\ Next /\ event'="Empty" /\ depth'=0
Stop == /\ Next /\ event'="Stop" /\ UNCHANGED depth
GuardSpec == GuardInit /\ [][Kick \/ Submit \/ InlineDone \/ Suspended \/ AsyncDone \/ Empty \/ Stop]_vars
NoRecursiveDrain == /\ depth<=1
                    /\ (state \in {"Pumping","Submitting"} => depth=1)
                    /\ (state \in {"Idle","Waiting","Closed"} => depth=0)
====
