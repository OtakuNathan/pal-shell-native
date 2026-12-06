#include "native/service/worker_events.hpp"
#include <cstdlib>
using Events = pal::shell::service::WorkerEvents;
using pal::shell::contract::LocalOutputId;
using pal::shell::contract::WorkerEventCursor;
using pal::shell::contract::ProcessState;
#define CHECK(x) do { if(!(x)) std::abort(); } while(false)
int main() {
  using Result = Events::Publication;
  Events events;
  CHECK(events.publish(LocalOutputId{}, ProcessState::running, true, "invalid", "") == Result::invalid_output);
  CHECK(events.cursor() == 0 && events.count() == 0);
  CHECK(events.publish(LocalOutputId{1}, ProcessState::running, true, "running", "") == Result::retained);
  CHECK(events.after(WorkerEventCursor{}) && events.cursor() == 1);
  CHECK(events.publish(LocalOutputId{1}, ProcessState::running, false, "unwatched", "") == Result::removed);
  CHECK(events.count() == 0 && events.cursor() == 2 && !events.after(WorkerEventCursor{}));
  CHECK(!events.associate(LocalOutputId{1}, "late"));
  CHECK(events.publish(LocalOutputId{1}, ProcessState::exited, false, "terminal", "") == Result::retained);
  CHECK(events.associate(LocalOutputId{1}, "operation"));
  auto page = events.page(WorkerEventCursor{}, 32);
  CHECK(page.size() == 1 && page[0].cursor.value() == 3 && page[0].execution == "operation");
  page[0].payload = "external mutation";
  CHECK(events.page(WorkerEventCursor{}, 32)[0].payload == "terminal");
  CHECK(events.cursor() == 3 && events.discard(LocalOutputId{1}));
  CHECK(!events.discard(LocalOutputId{1}) && !events.associate(LocalOutputId{1}, "stale"));
  CHECK(events.cursor() == 3 && !events.after(WorkerEventCursor{}));
  for(unsigned i = 1; i <= 40; ++i)
    CHECK(events.publish(LocalOutputId{i}, ProcessState::running, true, std::to_string(i), "") == Result::retained);
  CHECK(events.page(WorkerEventCursor{}, 0).empty());
  page = events.page(WorkerEventCursor{}, 32);
  CHECK(page.size() == 32 && page.front().payload == "1" && page.back().payload == "32");
  auto tail = events.page(page.back().cursor, 32);
  CHECK(tail.size() == 8 && tail.back().payload == "40");
  CHECK(events.publish(LocalOutputId{1}, ProcessState::cancelled, false, "new-one", "") == Result::retained);
  page = events.page(WorkerEventCursor{}, 100);
  CHECK(page.size() == 40 && page.front().payload == "2" && page.back().payload == "new-one");
  Events ending(Events::maximum_cursor - 1);
  CHECK(ending.publish(LocalOutputId{1}, ProcessState::failed, false, "last", "") == Result::retained);
  CHECK(ending.publish(LocalOutputId{1}, ProcessState::running, false, "remove", "") == Result::exhausted);
  CHECK(ending.publish(LocalOutputId{2}, ProcessState::exited, true, "overflow", "") == Result::exhausted);
  CHECK(ending.cursor() == Events::maximum_cursor && ending.count() == 1);
  CHECK(ending.page(WorkerEventCursor{}, 32)[0].payload == "last");
}
