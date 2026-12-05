// Local acquired-output cleanup fault; no remote or authority changes.
#include "runtime.h"
#include "output_files.h"
#include <fcntl.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <filesystem>
#include <mutex>
#include <string>
#include <unistd.h>

namespace {
using portal::pal_shell::Engine;
using portal::pal_shell::Event;
std::atomic<bool> deny{false};
std::atomic<int> close_fault_fd{-1};
std::atomic<unsigned> close_faults{0};
std::string denied_path;
#define CHECK(x)                                                                                                                                               \
  do {                                                                                                                                                         \
    if(!(x)) {                                                                                                                                                 \
      std::fprintf(stderr, "owned output release line %d: %s\n", __LINE__, #x);                                                                                \
      std::abort();                                                                                                                                            \
    }                                                                                                                                                          \
  } while(false)
struct Harness {
  std::mutex mutex;
  std::condition_variable ready;
  std::deque<Event> events;
  void record(Event event) {
    {
      std::lock_guard lock(mutex);
      events.push_back(std::move(event));
    }
    ready.notify_one();
  }
  Event take(std::uint64_t request) {
    std::unique_lock lock(mutex);
    auto find = [&] { return std::find_if(events.begin(), events.end(), [&](const Event& event) { return event.request == request; }); };
    CHECK(ready.wait_for(lock, std::chrono::seconds(10), [&] { return find() != events.end(); }));
    auto found = find();
    auto result = std::move(*found);
    events.erase(found);
    return result;
  }
};
}
extern "C" int __real_close(int);
extern "C" int __wrap_close(int fd) {
  auto target = close_fault_fd.load(std::memory_order_acquire);
  if(target >= 0 && fd == target && close_fault_fd.compare_exchange_strong(target, -1)) {
    CHECK(__real_close(fd) == 0);
    ++close_faults;
    errno = EIO;
    return -1;
  }
  return __real_close(fd);
}
extern "C" int __real_unlink(const char*);
extern "C" int __wrap_unlink(const char* path) {
  if(deny.load(std::memory_order_acquire) && denied_path == path) {
    errno = EACCES;
    return -1;
  }
  return __real_unlink(path);
}
int main() {
  {
    // A reported close error does not authorize retrying that numeric fd.
    // The fixture really closes it, then deliberately reuses the descriptor.
    auto result = portal::pal_shell::OutputFiles::create({}, false);
    CHECK(std::holds_alternative<std::unique_ptr<portal::pal_shell::OutputFiles>>(result));
    auto owner = std::get<std::unique_ptr<portal::pal_shell::OutputFiles>>(std::move(result));
    int old = owner->out;
    close_fault_fd.store(old, std::memory_order_release);
    auto failure = owner->release();
    CHECK(failure && failure->stage == pal::shell::io::OutputReleaseStage::stdout_close && close_faults == 1);
    int unrelated = open("/dev/null", O_RDONLY | O_CLOEXEC);
    CHECK(unrelated == old);
    CHECK(owner->release().has_value() && close_faults == 1);
    CHECK(fcntl(unrelated, F_GETFD) >= 0);
    CHECK(close(unrelated) == 0);
  }
  Harness harness;
  Engine engine(1);
  engine.bind([&](const Event& event) { harness.record(event); });
  engine.run(1, "/bin/sh", "printf fixture; printf error >&2", "", false, 5000, 0, 4096);
  auto first = harness.take(1);
  CHECK(first.status == "exited" && first.returncode == 0);
  denied_path = first.stderr_path;
  deny.store(true, std::memory_order_release);
  engine.release_output(2, first.output);
  auto failure = harness.take(2);
  CHECK(failure.status == "rejected" && failure.error.starts_with("output cleanup failed (stderr unlink)"));
  CHECK(!std::filesystem::exists(first.stdout_path) && std::filesystem::exists(first.stderr_path));
  // The exact old output identity remains pending; no missing-ID success.
  engine.release_output(3, first.output);
  CHECK(harness.take(3).status == "rejected");
  deny.store(false, std::memory_order_release);
  engine.release_output(4, first.output);
  CHECK(harness.take(4).status == "output_released");
  CHECK(!std::filesystem::exists(std::filesystem::path(first.stderr_path).parent_path()));
  engine.release_output(5, first.output);
  CHECK(harness.take(5).status == "output_released");

  engine.run(6, "/bin/sh", "sleep .04; printf fixture", "", false, 0, 0, 4096);
  auto running = harness.take(6);
  CHECK(running.status == "running" && running.session);
  engine.read(7, running.session, 5000);
  auto terminal = harness.take(7);
  CHECK(terminal.status == "exited");
  engine.acknowledge(8, running.session, true);
  CHECK(harness.take(8).status == "acknowledged");
  denied_path = terminal.stderr_path;
  deny.store(true, std::memory_order_release);
  // Capacity eviction of a previously delivered result must not erase a
  // cleanup owner whose path removal was unconfirmed.
  engine.run(9, "/bin/sh", "printf fixture", "", false, 5000, 0, 4096);
  CHECK(harness.take(9).error.starts_with("result_capacity: output cleanup failed"));
  engine.read(10, running.session, 0);
  CHECK(harness.take(10).error == "invalid_session: output cleanup pending");
  deny.store(false, std::memory_order_release);
  engine.release(11, running.session);
  CHECK(harness.take(11).status == "released");
  CHECK(!std::filesystem::exists(std::filesystem::path(terminal.stderr_path).parent_path()));
  engine.run(12, "/bin/sh", "printf fixture", "", false, 5000, 0, 4096);
  auto next = harness.take(12);
  CHECK(next.status == "exited" && next.stdout_bytes == "fixture");
  engine.close();
  CHECK(engine.callback_errors() == 0);
}
