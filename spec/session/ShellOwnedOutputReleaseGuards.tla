---- MODULE ShellOwnedOutputReleaseGuards ----
EXTENDS ShellOwnedOutputRelease
CONSTANT RequireReceipt
VARIABLE receipt
vars == <<state,event,receipt>>
GuardInit == Init /\ receipt=FALSE
Attempt == /\ Next /\ event'="Attempt" /\ receipt'=FALSE
Evidence == /\ state="Releasing" /\ ~receipt /\ receipt'=TRUE /\ UNCHANGED <<state,event>>
Confirm == /\ Next /\ event'="Confirm" /\ (~RequireReceipt \/ receipt) /\ UNCHANGED receipt
GuardNext == Attempt \/ Evidence \/ Confirm
GuardSpec == GuardInit /\ [][GuardNext]_vars
ConfirmedRelease == state="Released" => receipt
====
