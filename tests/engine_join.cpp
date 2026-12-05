// Direct native fixture. The test harness may wait on a CV; the engine's
#include <algorithm>
// owner loop and close receipts must never wait for the harness.
#include "runtime.h"
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <mutex>

namespace {
using portal::pal_shell::Engine;
using portal::pal_shell::Event;
#define CHECK(x)                                                                                                                                               \
  do {                                                                                                                                                         \
    if(!(x)) {                                                                                                                                                 \
      std::fprintf(stderr, "engine join fixture line %d: %s\n", __LINE__, #x);                                                                                 \
      std::abort();                                                                                                                                            \
    }                                                                                                                                                          \
  } while(false)

class Harness {
  std::mutex mutex_;
  std::condition_variable ready_;
  std::deque<Event> events_;

public:
  void record(const Event& value) {
    {
      std::lock_guard lock(mutex_);
      events_.push_back(value);
    }
    ready_.notify_one();
  }
  Event wait(std::uint64_t request) {
    std::unique_lock lock(mutex_);
    auto find = [&] { return std::find_if(events_.begin(), events_.end(), [&](const Event& event) { return event.request == request; }); };
    CHECK(ready_.wait_for(lock, std::chrono::seconds(20), [&] { return find() != events_.end(); }));
    auto found = find();
    auto value = std::move(*found);
    events_.erase(found);
    return value;
  }
};
}

int main() {
  Harness harness;
  Engine engine(1);
  engine.bind([&](const Event& event) { harness.record(event); });
  std::uint64_t req = 1;
  // Capacity one makes every release immediately followed by another
  // registration, while uv close callbacks may still be pending.
  for(unsigned i = 0; i < 48; ++i) {
    auto run = req++;
    engine.run(run, "/bin/sh", "printf fixture", "", false, 5000, 0, 4096);
    auto terminal = harness.wait(run);
    CHECK(terminal.status == "exited" && terminal.returncode == 0 && terminal.stdout_bytes == "fixture");
    auto release = req++;
    engine.release_output(release, terminal.output);
    CHECK(harness.wait(release).status == "output_released");
  }
  auto initial = req++;
  engine.run(initial, "/bin/sh", "sleep .04; printf fixture", "", false, 0, 0, 4096);
  auto running = harness.wait(initial);
  CHECK(running.status == "running" && running.session);
  auto watch = req++;
  engine.watch(watch, running.session, 5000, 0);
  CHECK(harness.wait(watch).status == "running");
  auto read = req++;
  engine.read(read, running.session, 5000);
  auto terminal = harness.wait(read);
  CHECK(terminal.status == "exited" && terminal.stdout_bytes == "fixture");
  auto release = req++;
  engine.release_output(release, terminal.output);
  CHECK(harness.wait(release).status == "output_released");
  // Shutdown must also drain the handles of an exposed unfinished session.
  auto pending = req++;
  engine.run(pending, "/bin/sh", "sleep .1", "", false, 0, 0, 4096);
  CHECK(harness.wait(pending).status == "running");
  engine.close();
  CHECK(engine.callback_errors() == 0);
}
