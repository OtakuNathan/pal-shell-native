#include "native/domain/session_clock.hpp"
#include "session_clock_oracle.hpp"
#include <cstdlib>
#include <type_traits>
#include <limits>
#include <cstdio>
#include <random>

using namespace pal::shell::contract;
using namespace pal::shell::domain;

static_assert(!std::is_convertible_v<RequestId, SessionId>);
static_assert(!std::is_convertible_v<WorkerEpoch, WatchGeneration>);
static_assert(!std::is_convertible_v<Duration, MonotonicTime>);
static_assert(!std::is_convertible_v<std::uint64_t, OperationId>);
static_assert(!std::is_convertible_v<OperationId, WorkerEpoch>);
#if !defined(_MSC_VER) && defined(__cpp_exceptions)
#error The native session clock must be tested without exceptions.
#endif

#define CHECK(x)                                                                                                                                               \
  do {                                                                                                                                                         \
    if(!(x)) {                                                                                                                                                 \
      std::fprintf(stderr, "clock contract at line %d: %s\n", __LINE__, #x);                                                                                   \
      std::abort();                                                                                                                                            \
    }                                                                                                                                                          \
  } while(false)

static void compare_traces() {
  using namespace shell_clock_test;
  std::mt19937 gen(312720);
  for(unsigned sample = 0; sample < 1000; ++sample) {
    MonotonicTime start{gen() % 10};
    Duration budget{sample % 3 == 0 ? 0u : 10u + gen() % 200};
    SessionClock clock;
    CHECK(clock.start(start, budget) == ClockCode::applied);
    std::vector<Step> steps;
    std::vector<Record> actual;
    steps.reserve(48);
    actual.reserve(48);
    auto now = start.value();
    for(unsigned index = 0; index < 48; ++index) {
      now += gen() % 5;
      Step step{static_cast<Action>(index > 35 ? gen() % 5 : gen() % 4), MonotonicTime{now}, Duration{gen() % 8}, Duration{gen() % 9},
                WatchGeneration{(gen() % 3 == 0) ? gen() % 20 : clock.snapshot().generation.value()}};
      steps.push_back(step);
      ClockCode code = ClockCode::invalid_transition;
      switch(step.action) {
      case Action::watch:
        code = clock.watch(step.now, step.wait, step.delta);
        break;
      case Action::unwatch:
        code = clock.unwatch();
        break;
      case Action::extend:
        code = clock.extend(step.now, step.delta);
        break;
      case Action::fire:
        code = clock.fire(step.now, step.captured);
        break;
      case Action::stop:
        code = clock.stop();
        break;
      }
      actual.push_back({code, clock.snapshot()});
    }
    CHECK(actual == legacy_trace(start, budget, steps));
  }
}

int main() {
  compare_traces();
  constexpr auto ok = ClockCode::applied;
  SessionClock c;
  SessionClock failed_before_start;
  CHECK(failed_before_start.snapshot().watching);
  CHECK(failed_before_start.stop() == ok);
  CHECK(failed_before_start.snapshot().stopped && failed_before_start.snapshot().watching);
  CHECK(failed_before_start.start(MonotonicTime{1}, Duration{1}) == ClockCode::already_started);
  CHECK(c.start(MonotonicTime{100}, Duration{100}) == ok);
  CHECK(c.start(MonotonicTime{105}, Duration{100}) == ClockCode::already_started);
  CHECK(c.watch(MonotonicTime{110}, Duration{10}, Duration{50}) == ok);
  CHECK(c.snapshot().deadline == MonotonicTime{250});
  auto old = c.snapshot().generation;
  CHECK(c.watch(MonotonicTime{115}, Duration{20}) == ok);
  auto before = c.snapshot();
  CHECK(c.fire(MonotonicTime{140}, old) == ClockCode::stale_wake);
  CHECK(c.snapshot() == before);
  CHECK(c.fire(MonotonicTime{140}, before.generation) == ok);
  CHECK(c.fire(MonotonicTime{141}, before.generation) == ClockCode::stale_wake);
  CHECK(c.unwatch() == ok);
  CHECK(!c.snapshot().watching && !c.snapshot().wake.present() && c.snapshot().deadline == MonotonicTime{250});
  CHECK(c.watch(MonotonicTime{150}, Duration{20}) == ok);
  CHECK(c.stop() == ok);
  CHECK(c.stop() == ok); // idempotent physical termination request
  CHECK(c.snapshot().stopped && c.snapshot().watching);
  before = c.snapshot();
  CHECK(c.extend(MonotonicTime{180}, Duration{20}) == ClockCode::not_running);
  CHECK(c.fire(MonotonicTime{180}, before.generation) == ClockCode::stale_wake);
  CHECK(c.snapshot() == before);
  CHECK(c.unwatch() == ok);
  CHECK(!c.snapshot().watching && c.snapshot().stopped);

  SessionClock infinite;
  CHECK(infinite.start(MonotonicTime{10}, Duration{}) == ok);
  before = infinite.snapshot();
  CHECK(infinite.watch(MonotonicTime{20}, Duration{10}, Duration{20}) == ClockCode::no_deadline);
  CHECK(infinite.watch(MonotonicTime{20}, Duration{}) == ClockCode::invalid_wait);
  CHECK(infinite.watch(MonotonicTime{20}, Duration{300001}) == ClockCode::invalid_wait);
  CHECK(infinite.snapshot() == before);
  CHECK(infinite.watch(MonotonicTime{20}, Duration{10}) == ok);
  CHECK(infinite.fire(MonotonicTime{29}, infinite.snapshot().generation) == ClockCode::stale_wake);
  CHECK(infinite.fire(MonotonicTime{30}, infinite.snapshot().generation) == ok);

  SessionClock expired;
  CHECK(expired.start(MonotonicTime{}, Duration{10}) == ok);
  CHECK(expired.watch(MonotonicTime{5}, Duration{10}) == ok);
  before = expired.snapshot();
  CHECK(expired.extend(MonotonicTime{10}, Duration{20}) == ClockCode::not_running);
  CHECK(expired.watch(MonotonicTime{10}, Duration{5}) == ClockCode::not_running);
  CHECK(expired.fire(MonotonicTime{15}, before.generation) == ClockCode::stale_wake);
  CHECK(expired.snapshot() == before);

  constexpr auto max = std::numeric_limits<std::uint64_t>::max();
  SessionClock overflow;
  CHECK(overflow.start(MonotonicTime{max - 1}, Duration{2}) == ClockCode::overflow);
  CHECK(overflow.start(MonotonicTime{max - 5}, Duration{4}) == ok);
  before = overflow.snapshot();
  CHECK(overflow.extend(MonotonicTime{max - 5}, Duration{2}) == ClockCode::invalid_extension);
  CHECK(overflow.watch(MonotonicTime{max - 5}, Duration{6}, Duration{1}) == ClockCode::overflow);
  CHECK(overflow.snapshot() == before);
}
