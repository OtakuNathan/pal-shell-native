---- MODULE ShellLocalHostChannelGuards ----
EXTENDS ShellLocalHostChannel
CONSTANTS RequireHandleClose
VARIABLES handle_open
vars == <<state,event,handle_open>>
GuardInit == Init /\ handle_open=FALSE
Attach == /\ Next /\ event'="Attach" /\ ~handle_open /\ handle_open'=TRUE
FailOpening == /\ state="Opening" /\ Next /\ event'="Fail" /\ ~handle_open /\ UNCHANGED handle_open
FailOpen == /\ state="Open" /\ Next /\ event'="Fail" /\ handle_open /\ UNCHANGED handle_open
OSClose == /\ state="Closing" /\ handle_open /\ handle_open'=FALSE /\ UNCHANGED <<state,event>>
HandleClosed == /\ Next /\ event'="HandleClosed" /\ (~RequireHandleClose \/ ~handle_open) /\ UNCHANGED handle_open
GuardNext == Attach \/ FailOpening \/ FailOpen \/ OSClose \/ HandleClosed
GuardSpec == GuardInit /\ [][GuardNext]_vars
OpenHasHandle == state="Open" => handle_open
NoEarlyJoin == state="Joined" => ~handle_open
====
