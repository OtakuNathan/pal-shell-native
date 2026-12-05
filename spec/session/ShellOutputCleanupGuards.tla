---- MODULE ShellOutputCleanupGuards ----
EXTENDS ShellOutputCleanup, Naturals
CONSTANTS Maximum, RequireEvidence
VARIABLES attempts, covered, confirmed, delivered
vars == <<state,event,attempts,covered,confirmed,delivered>>
GuardInit == Init /\ attempts=0 /\ covered=FALSE /\ confirmed=FALSE /\ delivered="pending"
Step(e) == Next /\ event'=e
Commit == /\ (Step("CommitSuccess") \/ Step("CommitFailure"))
          /\ delivered'=IF event'="CommitSuccess" THEN "success" ELSE "failed"
          /\ covered'=(event'="CommitSuccess")
          /\ UNCHANGED <<attempts,confirmed>>
Confirm == /\ Step("Confirmed") /\ attempts<Maximum /\ attempts'=attempts+1
           /\ \E evidence \in BOOLEAN: (~RequireEvidence \/ evidence) /\ confirmed'=evidence
           /\ UNCHANGED <<covered,delivered>>
Retry == /\ Step("Retry") /\ attempts<Maximum /\ attempts'=attempts+1
         /\ state'=IF attempts'=Maximum THEN "Exhausted" ELSE "Pending"
         /\ UNCHANGED <<covered,confirmed,delivered>>
Exhaust == /\ Step("Exhaust") /\ attempts<Maximum /\ attempts'=attempts+1
           /\ UNCHANGED <<covered,confirmed,delivered>>
Close == /\ Step("Close") /\ UNCHANGED <<attempts,covered,confirmed,delivered>>
GuardNext == Commit \/ Confirm \/ Retry \/ Exhaust \/ Close
GuardSpec == GuardInit /\ [][GuardNext]_vars
GuardType == TypeOK /\ attempts \in 0..Maximum /\ covered \in BOOLEAN /\ confirmed \in BOOLEAN
             /\ delivered \in {"pending","success","failed"}
HonestCoverage == covered <=> delivered="success"
OnlyCommitted == state#"Idle" => delivered#"pending"
ConfirmedRelease == state="Released" => confirmed
====
