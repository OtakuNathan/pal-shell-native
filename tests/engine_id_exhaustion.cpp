// Actual local compatibility-token identity range. No command execution is
// needed to exhaust it; the later launch must be refused before submission.
#include "runtime.h"
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <deque>
#include <mutex>
#include <stdexcept>
#include <string_view>
using portal::pal_shell::Engine;
using portal::pal_shell::Event;
#define CHECK(x)                                                                                                                                               \
  do {                                                                                                                                                         \
    if(!(x)) std::abort();                                                                                                                                     \
  } while(false)
int main() {
  Engine engine(1, 100, 101);
  std::mutex mutex;
  std::condition_variable ready;
  std::deque<Event> events;
  engine.bind([&](const Event& event) {
    {
      std::lock_guard lock(mutex);
      events.push_back(event);
    }
    ready.notify_one();
  });
  auto receive = [&]() {
    std::unique_lock lock(mutex);
    CHECK(ready.wait_for(lock, std::chrono::seconds(10), [&] { return !events.empty(); }));
    auto event = std::move(events.front());
    events.pop_front();
    return event;
  };
  engine.acquire_write(1);
  auto token = receive();
  CHECK(token.request == 1 && token.status == "write_acquired" && token.session == 100);
  engine.release_write(2, 100);
  CHECK(receive().status == "write_released");
  for(unsigned id = 3; id < 6; ++id) {
    engine.acquire_write(id);
    auto event = receive();
    CHECK(event.request == id && event.status == "rejected" && event.error == "local engine ID range exhausted");
  }
  try {
    engine.run(6, "/bin/sh", "printf fixture", "", false, 5000, 0, 4096);
    CHECK(false);
  } catch(const std::runtime_error& error) { CHECK(std::string_view(error.what()) == "local engine ID range exhausted"); }
  engine.close();
  CHECK(engine.callback_errors() == 0 && events.empty());
}
