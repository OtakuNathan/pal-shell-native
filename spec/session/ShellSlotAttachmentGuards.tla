---- MODULE ShellSlotAttachmentGuards ----
EXTENDS ShellSlotAttachment
CONSTANT Unsafe
VARIABLE admitted
vars == <<state,event,admitted>>
GuardInit == Init /\ admitted=FALSE
Detach == Next /\ admitted'=FALSE
Admit == /\ (Unsafe \/ state="Attached") /\ admitted'=TRUE /\ UNCHANGED <<state,event>>
Reset == /\ admitted'=FALSE /\ UNCHANGED <<state,event>>
GuardSpec == GuardInit /\ [][Detach \/ Admit \/ Reset]_vars
OnlyAttached == admitted => state="Attached"
====
