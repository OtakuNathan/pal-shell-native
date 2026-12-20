# Linux Bash worker validation

Build with matching Bash 5.2 and bash-builtins headers on Linux x86-64.
Set `JACQUARD_ROOT` to the Jacquard checkout and `TLA2TOOLS_JAR` to TLC 1.7.4.
Both the executable and Python extension embed the loadable builtin. Only
tests need the separate clock probe.

```sh
cmake -S . -B build/fork -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=ON \
  -DPAL_BASH_FORK=ON -DJACQUARD_INCLUDE_DIR="$JACQUARD_ROOT/include" -DBASH_INCLUDE_DIR=/usr/include/bash \
  -DLEASE_INCLUDE_DIR="$PWD/../lease/lease"
cmake --build build/fork -j4
ctest --test-dir build/fork --output-on-failure
scripts/check_bash_job.sh "$TLA2TOOLS_JAR"
PAL_TEST_FORK=1 PYTHONPATH="$PWD/build/fork:$PWD/python" python3 tests/test_remote.py
python3 benchmarks/bash_fork/compare.py build/fork
```

The test harness starts a fresh resident-scope worker per measurement and
uses the same local Portal requests for every variant. CPU/job is total
user and system CPU of the reaped worker tree, including startup, one
warmup, replenishment and shutdown, divided by timed jobs. Latencies
include reading output files. Output release and the inter-request gap
are outside the latency measurement. The benchmark never contacts Pal.

## Linux ownership and receipts

One single-threaded login Bash parks in a loadable builtin and calls
standard libc `fork()` per job. The child inherits a copy-on-write snapshot,
creates its own session, updates Bash PID bookkeeping, reseeds RANDOM,
and unloads the builtin before consuming command text. The template never
evaluates a job. The test harness checks the interpreter's own pthread CPU clock
against its current kernel TID before exec, including under a PTY.

The worker borrows output files with a bare Lease during the synchronous
SCM_RIGHTS handoff. The template owns the child PID and pidfd from fork,
even before the worker sees the readiness byte. Each job has a dedicated
SOCK_SEQPACKET pair. Possession of the worker end authorizes cancellation
of exactly this job. The worker never sends a numeric target PID. The
template terminates the foreground and session groups while the leader
is still waitable. Only a successful waitpid produces an exit receipt.
libuv consumes it asynchronously and the worker joins it with output EOF.
A missing receipt produces an explicit failure without a return code or
automatic retry. Dropping the worker end cancels an abandoned preparation.
Children close other jobs' descriptors and request a parent-death signal.

When cwd changes, the old template drains existing jobs while a new one
initializes. A libuv timer reaps drained templates. Numeric slot modes
start cold on misses and replenish ahead of subsequent requests.

## On-demand jobs and terminals

Demand mode is the default on compatible installations.
For eligible ordinary and PTY commands, the first request creates a login
template and subsequent requests fork it as needed. Only the template
remains idle. Preparation is serialized on a libuv work queue. The reactor
can process cancellations, input and window changes during preparation.
Cancellation before admission suppresses the command. Session wait and
execution timeouts start after successful admission.

Each PTY job gets its own 24×80 pair. The worker polls the master.
The template keeps a master duplicate for foreground cancellation and
passes the slave to the child. After setsid, the child maps the slave
to stdin, stdout and stderr, acquires the controlling terminal with
TIOCSCTTY, and checks the foreground group before it signals readiness.
The ordinary session owner handles master polling, resize, input and
termination. The login template itself has no terminal. Startup profiles
that check for a TTY can behave differently. Explicitly executing an
interactive Bash still starts that additional interpreter.

The numeric slot modes retain cold PTY launches. The benchmark includes
both PTY and non-PTY measurements and excludes the first launch from
latency percentiles.

## Limits

* Bash state captured at startup includes profile functions, variables,
  timestamps, traps and potentially inherited file descriptions. Profile
  output stays with the template. Changing profiles does not invalidate a
  ready slot. Variables set by a job stay private, while external resources
  and file offsets inherited from startup scripts can still be shared.
* This depends on Bash internals and Linux pidfd support. The template
  must remain single-threaded. The clock probe covers one specific libc
  regression. It cannot certify arbitrary startup hooks or extensions.
* After the TERM grace period the worker signals the job group through its
  kernel-issued pidfd and resumes the wait parent. A further one-second
  watchdog bounds the wait for a missing exit receipt. A template crash can
  leave detached descendants outside the direct child's parent-death signal.
  There is no persistent receipt journal.
* Preparation is serialized. Numeric modes can pay cold-start latency on bursts.
  Admission has its own handshake timeout. The command deadline starts after
  admission.

## Darwin worker

Darwin support is opt-in. Build the interpreter from a private Bash 5.2.37
source tree. The Apple system Bash 3.2 stays on the cold path. Use a trusted
installation directory owned by the worker operator. Keep both artifacts
unchanged after the build. A SHA-256 check binds the worker to those exact
files. Code signing or stripping them afterward requires regenerating the
worker with the final artifacts.

Set B to the absolute Bash source directory. Use the same Python 3.11+
interpreter for CMake and the tests, with msgpack and cryptography installed.
Run from the repository root.

```sh
(cd "$B" && ./configure --without-bash-malloc --disable-nls --prefix="$B/local" && make -j4 bash)
D=$(mktemp -d)
cmake -S . -B "$D/build" -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=ON \
  -DPython3_EXECUTABLE="$(command -v python3)" -DPAL_BASH_FORK=ON \
  -DPAL_DARWIN_BASH_SOURCE="$B" -DJACQUARD_INCLUDE_DIR="$JACQUARD_ROOT/include" \
  -DLEASE_INCLUDE_DIR="$PWD/../lease/lease"
cmake --build "$D/build" -j4
ctest --test-dir "$D/build" --output-on-failure
cmake --install "$D/build" --prefix "$D/install" --component native
cmake --install "$D/build" --prefix "$D/install" --component bash_pair
export PAL_SHELL_BASH_ROOT="$D/install/libexec/pal-bash"
export PAL_SHELL_BASH_POOL=demand
export PAL_SHELL_LOCAL_WORKER="$D/install/libexec/pal-shell-local-worker"
python3 tests/test_darwin_fork.py
PAL_TEST_FORK=1 PYTHONPATH="$D/install:$PWD/python" python3 tests/test_remote.py
python3 benchmarks/bash_fork/compare.py "$D/install/libexec"
```

The RPC worker's configured shell or the local Portal request must name the
absolute path to `$PAL_SHELL_BASH_ROOT/bash`. Existing requests for
`/bin/bash` remain unchanged. To disable the optimization, set
`PAL_SHELL_BASH_POOL=0` before starting the worker. The optional
`bash_pair` component is separate from the standard wheel.

Each job gets a dedicated wait parent forked from the template. This parent
keeps the leader waitable while signalling the job group. It listens to the
worker's custody socket and a separate socket held by the template. A stopped
template cannot block cancellation. Template loss triggers cleanup and an
unconfirmed result. On a directory change the old template drains its wait
parents. Killing a wait parent itself can still orphan a job. Detached child
sessions and Apple Silicon have not been validated.

On Intel macOS 14.6.1, 100 sequential Portal calls per case, excluding one
warmup, gave median `true` latency of 15.01 ms cold and 4.09 ms with demand.
PTY medians were 15.31 and 4.58 ms. Both used the same private Bash. These
measurements include output reads and exclude network transport.

For a separate microbenchmark outside the worker, build the test adapter
and run the fixed probes. The clean case uses subprocess to skip profile
scripts. Only the direct worker benchmark exercises Portal and the reactor.

```sh
clang++ -std=c++17 -O2 -dynamiclib -I. benchmarks/bash_fork/cold.cpp process_posix.cpp -o "$D/cold.dylib"
python3 benchmarks/bash_fork/portable.py /bin/bash --native "$D/cold.dylib"
python3 benchmarks/bash_fork/portable.py "$PAL_SHELL_BASH_ROOT/bash" "$PAL_SHELL_BASH_ROOT/slot.bundle" --native "$D/cold.dylib"
python3 benchmarks/bash_fork/portable.py "$PAL_SHELL_BASH_ROOT/bash" "$PAL_SHELL_BASH_ROOT/slot.bundle" --clean
```
