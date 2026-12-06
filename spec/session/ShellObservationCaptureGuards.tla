---- MODULE ShellObservationCaptureGuards ----
EXTENDS ShellObservationCapture, Naturals
CONSTANT RequireDTO
VARIABLES dto, published, abandoned
vars == <<state,event,dto,published,abandoned>>
GuardInit == Init /\ dto=FALSE /\ published=FALSE /\ abandoned=FALSE
HostDTO == /\ state="Prepared" /\ ~dto /\ dto'=TRUE
           /\ UNCHANGED <<state,event,published,abandoned>>
Publish == /\ Next /\ event'="Publish" /\ (~RequireDTO \/ dto)
           /\ published'=TRUE /\ UNCHANGED <<dto,abandoned>>
Discard == /\ Next /\ event'="Discard" /\ abandoned'=TRUE
           /\ UNCHANGED <<dto,published>>
GuardNext == HostDTO \/ Publish \/ Discard
GuardSpec == GuardInit /\ [][GuardNext]_vars
GuardType == TypeOK /\ dto \in BOOLEAN /\ published \in BOOLEAN /\ abandoned \in BOOLEAN
NativeRequiresDTO == published => dto
OneSettlement == ~(published /\ abandoned)
DiscardCannotPublish == state="Discarded" => ~published
====
