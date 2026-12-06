// Direct native Engine fixture for result settlement races. The harness may
// wait; the engine's owner loop never waits for the harness.
//
//   A. A cancel request arrives after the child has exited but before the
//      engine observes the exit (the waiter's waitid is held by the wrapper).
//      The result must settle exactly once and keep the real exit status.
//   B. Exit observation is queued while stdout is still unread (another
//      session's read is held). The terminal event must carry the complete
//      stream, never a published prefix.
//   C. A cancel request after the terminal result must not publish a second
//      terminal event.
#include "runtime.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <mutex>
#include <sys/wait.h>
#include <signal.h>
#include <thread>

namespace {
using portal::pal_shell::Engine;
using portal::pal_shell::Event;
using Clock = std::chrono::steady_clock;
#define CHECK(x)                                                                                                                                               \
  do {                                                                                                                                                         \
    if(!(x)) {                                                                                                                                                 \
      std::fprintf(stderr, "engine exit race fixture line %d: %s\n", __LINE__, #x);                                                                            \
      std::abort();                                                                                                                                            \
    }                                                                                                                                                          \
  } while(false)

std::atomic<bool> hold_once{false};
std::atomic<bool> entered{false};
std::atomic<unsigned> held{0};
// Scenario B holds the engine's first stdout read so the child certainly exits
// while the stream is undrained. Only the engine's fixed 8192-byte buffer read
// is held, and only once.
std::atomic<bool> hold_read{false};
std::atomic<unsigned> read_released{0};

class Harness {
  std::mutex mutex_;
  std::condition_variable ready_;
  std::deque<std::pair<Event, Clock::time_point>> events_;

public:
  void record(const Event& value) {
    {
      std::lock_guard lock(mutex_);
      events_.emplace_back(value, Clock::now());
    }
    ready_.notify_one();
  }
  template <class Pred> std::pair<Event, Clock::time_point> wait(Pred done) {
    std::unique_lock lock(mutex_);
    auto find = [&] { return std::find_if(events_.begin(), events_.end(), [&](const auto& item) { return done(item.first); }); };
    if(!ready_.wait_for(lock, std::chrono::seconds(20), [&] { return find() != events_.end(); })) { std::abort(); }
    auto found = find();
    auto value = std::move(*found);
    events_.erase(found);
    return value;
  }
  // Everything recorded for the session since `since`.
  std::vector<Event> drain(Clock::time_point since) {
    std::lock_guard lock(mutex_);
    std::vector<Event> out;
    for(auto& [event, at] : events_)
      if(at >= since) out.push_back(event);
    events_.clear();
    return out;
  }
};

} // namespace

// The engine's waiter observes exit with waitid(WNOWAIT); the terminal reap
// happens later on the owner lane. Holding the observation once places the
// cancel request deterministically between the real exit and its observation.
extern "C" int __real_waitid(idtype_t, id_t, siginfo_t*, int);
extern "C" int __wrap_waitid(idtype_t type, id_t id, siginfo_t* info, int options) {
  const int result = __real_waitid(type, id, info, options);
  if(hold_once.exchange(false)) {
    // The child has really exited; only the engine's observation is delayed.
    entered = true;
    while(held.load() == 0) std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  return result;
}
extern "C" ssize_t __real_read(int, void*, size_t);
extern "C" ssize_t __wrap_read(int fd, void* buffer, size_t count) {
  if(count == 8192 && hold_read.exchange(false)) {
    entered = true;
    while(read_released.load() == 0) std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  return __real_read(fd, buffer, count);
}

int main() {
  Harness harness;
  Engine engine(4);
  engine.bind([&](const Event& event) { harness.record(event); });
  std::uint64_t req = 1;

  // A. Cancel lands between the real exit and the engine's observation.
  for(unsigned round = 0; round < 20; ++round) {
    held = 0;
    hold_once = true;
    entered = false;
    auto run = req++;
    engine.run(run, "/bin/sh", "exit 3", "", false, 5000, 0, 4096);
    while(!entered) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    auto cancel = req++;
    engine.cancel_request(cancel, run);
    CHECK(harness.wait([&](const Event& e) { return e.request == cancel; }).first.status == "cancel_requested");
    held = 1;
    auto [terminal, at] = harness.wait([&](const Event& e) { return e.request == run; });
    // The real exit status is kept; the stop cause is reported honestly.
    CHECK(terminal.status == "cancelled");
    CHECK(terminal.has_returncode && terminal.returncode == 3 && terminal.signal == 0);
    CHECK(terminal.error.empty());
    auto release = req++;
    engine.release_output(release, terminal.output);
    CHECK(harness.wait([&](const Event& e) { return e.request == release; }).first.status == "output_released");
    // Outlive the kill timer: nothing else may be published for this session.
    std::this_thread::sleep_for(std::chrono::milliseconds(1200));
    for(const auto& event : harness.drain(at)) CHECK(event.session != terminal.session && event.request != run);
    CHECK(engine.callback_errors() == 0);
  }

  // B. Exit observation precedes the drain. Session Y writes a pipe-buffered
  // stream and exits while the owner lane is blocked inside another
  // session's first read (held by the wrapper). When the lane resumes, the
  // queued exit observation and Y's readable pipe are both pending; whatever
  // internal order the loop picks, Y's terminal event must carry the complete
  // stream. (Surviving group members are killed at exit observation by
  // design, so a holder process cannot be used here.)
  constexpr std::size_t volume = 40000;
  for(unsigned round = 0; round < 10; ++round) {
    entered = false;
    read_released = 0;
    auto late = req++;
    engine.run_limited(late, "/bin/sh", "sleep 0.5; head -c 40000 /dev/zero | tr '\\0' b; exit 6", "", false, 5000, 0, 65536, 2 * 1024 * 1024);
    hold_read = true;
    auto blocker = req++;
    engine.run_limited(blocker, "/bin/sh", "printf blocker", "", false, 5000, 0, 4096, 2 * 1024 * 1024);
    while(!entered) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    // The leader of Y exits and is observed while the owner lane is parked.
    std::this_thread::sleep_for(std::chrono::milliseconds(900));
    read_released = 1;
    auto [blocked, blocked_at] = harness.wait([&](const Event& e) { return e.request == blocker; });
    CHECK(blocked.status == "exited" && blocked.stdout_bytes == "blocker");
    {
      auto release = req++;
      engine.release_output(release, blocked.output);
      CHECK(harness.wait([&](const Event& e) { return e.request == release; }).first.status == "output_released");
    }
    auto [drained, drained_at] = harness.wait([&](const Event& e) { return e.request == late; });
    CHECK(drained.status == "exited" && drained.has_returncode && drained.returncode == 6 && drained.signal == 0);
    CHECK(drained.stdout_bytes.size() == volume && drained.stdout_bytes.back() == 'b');
    CHECK(drained.stderr_bytes.empty() && drained.error.empty() && !drained.truncated);
    CHECK(drained.stdout_total.value_or(0) == volume);
    {
      auto release = req++;
      engine.release_output(release, drained.output);
      CHECK(harness.wait([&](const Event& e) { return e.request == release; }).first.status == "output_released");
    }
  }

  // C. Cancel after the terminal result cannot resurrect the session.
  for(unsigned round = 0; round < 5; ++round) {
    auto done = req++;
    engine.run(done, "/bin/sh", "exit 0", "", false, 5000, 0, 4096);
    auto [terminal, at] = harness.wait([&](const Event& e) { return e.request == done; });
    CHECK(terminal.status == "exited" && terminal.returncode == 0);
    auto release = req++;
    engine.release_output(release, terminal.output);
    CHECK(harness.wait([&](const Event& e) { return e.request == release; }).first.status == "output_released");
    auto cancel = req++;
    engine.cancel_request(cancel, done);
    CHECK(harness.wait([&](const Event& e) { return e.request == cancel; }).first.status == "cancel_requested");
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    for(const auto& event : harness.drain(at)) CHECK(event.session != terminal.session && event.request != done);
  }
  engine.close();
  CHECK(engine.callback_errors() == 0);
  std::puts("engine exit races ok");
  return 0;
}
