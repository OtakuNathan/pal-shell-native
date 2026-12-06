---- MODULE ShellObservationWorkGuards ----
EXTENDS ShellObservationWork
CONSTANT RequireCurrent
VARIABLES current, accepted, dto, published, badPublication
vars == <<state,event,current,accepted,dto,published,badPublication>>
GuardInit == Init /\ current=TRUE /\ accepted=FALSE /\ dto=FALSE /\ published=FALSE /\ badPublication=FALSE
ScopeChange == /\ state \in {"Reserved","Active"} /\ current /\ current'=FALSE
               /\ UNCHANGED <<state,event,accepted,dto,published,badPublication>>
FlowStep == /\ Next
  /\ (IF event'="Complete" THEN accepted'=(~RequireCurrent \/ current) ELSE UNCHANGED accepted)
  /\ UNCHANGED <<current,dto,published,badPublication>>
HostDTO == /\ state="Settled" /\ ~dto /\ dto'=TRUE
           /\ UNCHANGED <<state,event,current,accepted,published,badPublication>>
Publish == /\ state="Settled" /\ accepted /\ dto /\ ~published
           /\ published'=TRUE /\ badPublication'=(badPublication \/ ~current)
           /\ UNCHANGED <<state,event,current,accepted,dto>>
GuardSpec == GuardInit /\ [][ScopeChange \/ FlowStep \/ HostDTO \/ Publish]_vars
GuardType == TypeOK /\ current \in BOOLEAN /\ accepted \in BOOLEAN /\ dto \in BOOLEAN
             /\ published \in BOOLEAN /\ badPublication \in BOOLEAN
CurrentScopePublication == ~badPublication
InvalidatedCannotPublish == state="Invalidated" => ~published
====
