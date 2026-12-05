#pragma once
#include "native/contract/session_clock.hpp"
#include <span>
#include <vector>

namespace shell_clock_test {
using namespace pal::shell::contract;
using namespace pal::shell::domain;

enum class Action { watch, unwatch, extend, fire, stop };
struct Step {
  Action action;
  MonotonicTime now;
  Duration wait;
  Duration delta;
  WatchGeneration captured;
};
struct Record {
  ClockCode code;
  ClockSnapshot clock;
  bool operator==(const Record&) const noexcept = default;
};
std::vector<Record> legacy_trace(MonotonicTime start, Duration budget, std::span<const Step> steps);
}
