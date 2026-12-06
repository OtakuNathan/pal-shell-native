#include "runtime.h"
#include <atomic>
#include <cstdlib>
#include <latch>
using namespace portal::pal_shell;
using pal::shell::contract::ControlInputFailure;
using pal::shell::domain::PostAdmission;
#define CHECK(x) do { if(!(x)) std::abort(); } while(false)
int main() {
  CHECK(std::get<EngineInitFailure>(Engine::create(0)).stage == EngineInitStage::invalid_capacity);
  CHECK(std::get<EngineInitFailure>(Engine::create(33)).stage == EngineInitStage::invalid_capacity);
  auto created = Engine::create(1);
  CHECK(std::holds_alternative<std::unique_ptr<Engine>>(created));
  auto& engine = *std::get<std::unique_ptr<Engine>>(created);
  auto unbound = engine.try_read(1, 42, 0);
  CHECK(std::get<PostAdmission>(unbound.result()) == PostAdmission::unbound);
  auto invalid = engine.try_read(2, 42, -1);
  CHECK(std::get<ControlInputFailure>(invalid.result()) == ControlInputFailure::read_wait);
  CHECK(engine.try_watch(3, 42, 0, 0).invalid_argument());
  CHECK(engine.try_watch(4, 42, 300001, 0).invalid_argument());
  CHECK(engine.try_extend(5, 42, 0).invalid_argument());
  CHECK(engine.try_resize(6, 42, 0, 80).invalid_argument());
  std::atomic<int> events{0};
  std::latch received{1};
  CHECK(engine.try_bind([&](const Event& event) {
    CHECK(event.request == 7 && event.status == "rejected");
    CHECK(engine.try_close() == EngineCloseOutcome::from_callback);
    ++events;
    received.count_down();
  }) == EngineBindOutcome::bound);
  CHECK(engine.try_bind([](const Event&) {}) == EngineBindOutcome::unavailable);
  // Admission is distinct from asynchronous business rejection: an unknown
  // session is a valid lookup request, and must still get its own Event.
  CHECK(engine.try_read(7, 42, 0).accepted());
  received.wait();
  CHECK(engine.try_close() == EngineCloseOutcome::closed);
  CHECK(engine.try_close() == EngineCloseOutcome::closed);
  CHECK(engine.try_bind([](const Event&) {}) == EngineBindOutcome::unavailable);
  CHECK(events == 1);
  auto closed = engine.try_terminate(8, 42);
  CHECK(std::get<PostAdmission>(closed.result()) == PostAdmission::closed);
}
