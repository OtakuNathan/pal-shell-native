---- MODULE ShellSessionClockGuards ----
EXTENDS ShellSessionClock, Naturals, FiniteSets

CONSTANTS Horizon, MaxGeneration, CheckGeneration, CheckExpiry
VARIABLES now, started, deadline, wake, generation, fired, duplicate, stale, late

vars == <<state, event, now, started, deadline, wake, generation, fired, duplicate, stale, late>>
Running == state \in {"RunningWatched", "RunningUnwatched"}
Watched == state \in {"Created", "RunningWatched", "StoppedWatched"}
Available == Running /\ (deadline = 0 \/ now < deadline)
Step(e) == Next /\ event' = e

ClockInit == Init /\ now = 0 /\ started = 0 /\ deadline = 0 /\ wake = 0
             /\ generation = 0 /\ fired = {} /\ duplicate = FALSE
             /\ stale = FALSE /\ late = FALSE

Tick == /\ now < Horizon /\ now' = now+1
        /\ UNCHANGED <<state, event, started, deadline, wake, generation, fired, duplicate, stale, late>>

Start == /\ Step("Start")
         /\ \E budget \in 0..2: deadline' = IF budget=0 THEN 0 ELSE now+budget
         /\ started' = now
         /\ UNCHANGED <<now, wake, generation, fired, duplicate, stale, late>>

Watch == /\ Step("Watch") /\ Available /\ generation < MaxGeneration
         /\ \E wait \in 1..2, delta \in 0..2:
              /\ delta=0 \/ deadline>0
              /\ deadline' = deadline+delta
              /\ wake' = now+wait
         /\ generation' = generation+1
         /\ UNCHANGED <<now, started, fired, duplicate, stale, late>>

Extend == /\ Step("Extend") /\ Available /\ deadline>0
          /\ \E delta \in 1..2: deadline' = deadline+delta
          /\ UNCHANGED <<now, started, wake, generation, fired, duplicate, stale, late>>

Unwatch == /\ Step("Unwatch") /\ generation < MaxGeneration
           /\ wake'=0 /\ generation'=generation+1
           /\ UNCHANGED <<now, started, deadline, fired, duplicate, stale, late>>

Stop == /\ Step("Stop") /\ wake'=0
        /\ UNCHANGED <<now, started, deadline, generation, fired, duplicate, stale, late>>

Fire == /\ Step("Fire") /\ Running /\ Watched /\ wake>0 /\ now>=wake
        /\ (~CheckExpiry \/ Available)
        /\ \E captured \in 0..MaxGeneration:
             /\ (~CheckGeneration \/ captured=generation)
             /\ duplicate' = (duplicate \/ captured \in fired)
             /\ stale' = (stale \/ captured # generation)
             /\ late' = (late \/ (deadline>0 /\ now>=deadline))
             /\ fired' = fired \cup {captured}
        /\ wake'=0
        /\ UNCHANGED <<now, started, deadline, generation>>

\* Small bounded abstraction of the owner clock. Invalid inputs do not commit
\* transitions. 64-bit overflow and exact error codes are checked in C++.
ClockNext == Tick \/ Start \/ Watch \/ Extend \/ Unwatch \/ Stop \/ Fire
ClockSpec == ClockInit /\ [][ClockNext]_vars

ClockType == TypeOK /\ now \in 0..Horizon /\ started \in 0..Horizon
             /\ deadline \in Nat /\ wake \in 0..(Horizon+2)
             /\ generation \in 0..MaxGeneration /\ fired \subseteq 0..MaxGeneration
             /\ duplicate \in BOOLEAN /\ stale \in BOOLEAN /\ late \in BOOLEAN
\* Limit cumulative extension in the bounded executable model only.
Bounded == deadline <= Horizon+4
Quiet == (~Running \/ ~Watched) => wake=0
NoDuplicate == ~duplicate
NoStale == ~stale
NoLate == ~late
====
