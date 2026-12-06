---- MODULE ShellClientWaiterGuards ----
EXTENDS ShellClientWaiter, Naturals
CONSTANT Unsafe
VARIABLES generation, requested, applied
vars == <<state,event,generation,requested,applied>>
GuardInit == Init /\ generation=1 /\ requested=1 /\ applied=FALSE
Apply == \E g \in 1..2:
          /\ Next
          /\ (Unsafe \/ g=generation)
          /\ requested'=g /\ applied'=TRUE
          /\ UNCHANGED generation
Reject == \E g \in 1..2:
           /\ g # generation
           /\ requested'=g /\ applied'=FALSE
           /\ UNCHANGED <<state,event,generation>>
\* A retired legacy ID 0 is followed by a new request generation.
Replace == /\ state="Retired" /\ generation=1 /\ generation'=2
           /\ state'="Awaiting" /\ event'="NONE"
           /\ requested'=2 /\ applied'=FALSE
GuardSpec == GuardInit /\ [][Apply \/ Reject \/ Replace]_vars
OnlyCurrent == applied => requested=generation
====
