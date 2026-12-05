---- MODULE ShellEngineIngressGuards ----
EXTENDS ShellEngineIngress, Naturals
CONSTANTS MaxPublishers, RequireDrain
VARIABLES publishers
vars == <<state,event,publishers>>
GuardInit == Init /\ publishers=0
Step(e) == Next /\ event'=e
Post == /\ Step("Post") /\ publishers<MaxPublishers /\ publishers'=publishers+1
Published == /\ Step("Published") /\ publishers>0 /\ publishers'=publishers-1
Drain == /\ Step("Drain") /\ (~RequireDrain \/ publishers=0) /\ UNCHANGED publishers
Others == /\ Next /\ event' \in {"BeginBind","BindReady","BindEmpty","Close","Join"} /\ UNCHANGED publishers
GuardNext == Post \/ Published \/ Drain \/ Others
GuardSpec == GuardInit /\ [][GuardNext]_vars
Bounded == publishers \in 0..MaxPublishers
PublisherStates == publishers>0 => state \in {"Open","Closing"}
NoEarlyDrain == state \in {"Draining","Joined"} => publishers=0
====
