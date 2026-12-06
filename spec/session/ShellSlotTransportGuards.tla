---- MODULE ShellSlotTransportGuards ----
EXTENDS ShellSlotTransport, Naturals
CONSTANT Unsafe
VARIABLES generation, inflight, physical
vars == <<state,event,generation,inflight,physical>>
GuardInit == Init /\ generation=0 /\ inflight=0 /\ physical=0
Publish == /\ Next /\ event'="Publish" /\ generation<2
           /\ generation'=generation+1 /\ physical'=0 /\ UNCHANGED inflight
Admit == /\ state="Open" /\ inflight<2 /\ inflight'=inflight+1
         /\ UNCHANGED <<state,event,generation,physical>>
EndCall == /\ inflight>0 /\ inflight'=inflight-1
           /\ UNCHANGED <<state,event,generation,physical>>
Retire == /\ Next /\ event'="Retire" /\ UNCHANGED <<generation,inflight,physical>>
Graceful == /\ Next /\ event'="Graceful" /\ inflight=0
            /\ UNCHANGED <<generation,inflight,physical>>
Force == /\ Next /\ event'="Force" /\ UNCHANGED <<generation,inflight,physical>>
BeginClose == /\ Next /\ event'="BeginClose" /\ (Unsafe \/ inflight=0)
              /\ physical'=physical+1 /\ UNCHANGED <<generation,inflight>>
Confirm == /\ Next /\ event'="Detached" /\ inflight=0
           /\ UNCHANGED <<generation,inflight,physical>>
Uncertain == /\ Next /\ event'="Uncertain" /\ UNCHANGED <<generation,inflight,physical>>
GuardSpec == GuardInit /\ [][Publish \/ Admit \/ EndCall \/ Retire \/ Graceful \/ Force \/ BeginClose \/ Confirm \/ Uncertain]_vars
QuiescentClose == state="Joining" => inflight=0
CloseOnce == physical<=1
====
