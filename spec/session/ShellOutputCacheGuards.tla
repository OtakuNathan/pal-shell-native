---- MODULE ShellOutputCacheGuards ----
EXTENDS ShellOutputCache
CONSTANT RequireJoin
VARIABLES physical, hostLive, writing, applied, saved, consumerLive, badJoin
vars == <<state,event,physical,hostLive,writing,applied,saved,consumerLive,badJoin>>
GuardInit == Init /\ physical=FALSE /\ hostLive=FALSE /\ writing=FALSE
             /\ applied=FALSE /\ saved=FALSE /\ consumerLive=FALSE /\ badJoin=FALSE
NewIO == event' \in {"Submit","Write"}
Feedback == event'="Feedback" \/ (event'="Fail" /\ state="IO")
FlowStep == /\ Next
  /\ (NewIO => ~physical)
  /\ ((event' \in {"Write","Returned"} \/ (event'="Fail" /\ state="InFlight")) => ~hostLive)
  /\ (Feedback => (~RequireJoin \/ ~physical))
  /\ (event'="Used" => (~RequireJoin \/ ~consumerLive))
  /\ physical'=(physical \/ NewIO)
  /\ hostLive'=(hostLive \/ event'="Accept")
  /\ consumerLive'=(consumerLive \/ event'="Use")
  /\ writing'=(IF NewIO THEN event'="Write" ELSE writing)
  /\ applied'=(IF NewIO THEN FALSE ELSE applied)
  /\ saved'=(saved \/ (Feedback /\ applied))
  /\ badJoin'=(badJoin \/ (Feedback /\ physical) \/ (state'="Joined" /\ (physical \/ hostLive \/ consumerLive)))
PhysicalReturn == /\ physical /\ state \in {"IO","Cancelling"}
                  /\ physical'=FALSE /\ applied'=writing
                  /\ UNCHANGED <<state,event,hostLive,writing,saved,consumerLive,badJoin>>
HostReturn == /\ hostLive /\ state \in {"InFlight","HostDraining"} /\ hostLive'=FALSE
              /\ UNCHANGED <<state,event,physical,writing,applied,saved,consumerLive,badJoin>>
ConsumerReturn == /\ consumerLive /\ state \in {"Using","UseDraining"} /\ consumerLive'=FALSE
                  /\ UNCHANGED <<state,event,physical,hostLive,writing,applied,saved,badJoin>>
GuardSpec == GuardInit /\ [][FlowStep \/ PhysicalReturn \/ HostReturn \/ ConsumerReturn]_vars
GuardType == TypeOK /\ physical \in BOOLEAN /\ hostLive \in BOOLEAN /\ writing \in BOOLEAN
             /\ applied \in BOOLEAN /\ saved \in BOOLEAN /\ consumerLive \in BOOLEAN /\ badJoin \in BOOLEAN
PhysicalJoin == ~badJoin
RetainAppliedPrefix == (state="Joined" /\ applied) => saved
====
