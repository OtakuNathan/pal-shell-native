---- MODULE ShellSessionPolicyGuards ----
EXTENDS ShellObservationDelivery
CONSTANT RequirePolicy
VARIABLES committed, transient, watching, current, failed, badClaim
vars == <<state,event,committed,transient,watching,current,failed,badClaim>>
Eligible == committed /\ ~transient /\ watching /\ current /\ ~failed
GuardInit == Init /\ committed \in BOOLEAN /\ transient \in BOOLEAN
  /\ watching \in BOOLEAN /\ current \in BOOLEAN /\ failed \in BOOLEAN /\ badClaim=FALSE
FlowStep == /\ Next
  /\ (IF event'="Claim" THEN /\ (~RequirePolicy \/ Eligible) /\ badClaim'=(badClaim \/ ~Eligible)
      ELSE UNCHANGED badClaim)
  /\ UNCHANGED <<committed,transient,watching,current,failed>>
PolicyChange == /\ state \in {"Pending","Prepared","Claimed"}
  /\ committed' \in BOOLEAN /\ transient' \in BOOLEAN /\ watching' \in BOOLEAN
  /\ current' \in BOOLEAN /\ failed' \in BOOLEAN
  /\ UNCHANGED <<state,event,badClaim>>
GuardSpec == GuardInit /\ [][FlowStep \/ PolicyChange]_vars
GuardType == TypeOK /\ committed \in BOOLEAN /\ transient \in BOOLEAN
  /\ watching \in BOOLEAN /\ current \in BOOLEAN /\ failed \in BOOLEAN /\ badClaim \in BOOLEAN
ClaimRequiresPolicy == ~badClaim
====
