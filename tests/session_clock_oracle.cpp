// This translation unit is the old throw-based oracle, not the native domain.
#include "session_clock_oracle.hpp"
#include "session_lifecycle.h"
#include <string_view>

namespace shell_clock_test {
std::vector<Record> legacy_trace(MonotonicTime start, Duration budget, std::span<const Step> steps) {
  portal::pal_shell::SessionLifecycle old;
  old.start(start.value(), budget.value());
  std::vector<Record> records;
  records.reserve(steps.size());
  for(auto step : steps) {
    ClockCode code = ClockCode::applied;
    try {
      switch(step.action) {
      case Action::watch:
        old.watch(step.now.value(), step.wait.value(), step.delta.value());
        break;
      case Action::unwatch:
        old.unwatch();
        break;
      case Action::extend:
        old.extend(step.now.value(), step.delta.value());
        break;
      case Action::fire:
        if(!old.fire(step.now.value(), step.captured.value())) code = ClockCode::stale_wake;
        break;
      case Action::stop:
        old.stop();
        break;
      }
    } catch(const std::runtime_error& failure) {
      std::string_view text = failure.what();
      if(text.starts_with("session_not_running:")) code = ClockCode::not_running;
      else if(text.starts_with("no_deadline:")) code = ClockCode::no_deadline;
      else if(text.starts_with("invalid_extension:")) code = ClockCode::invalid_extension;
      else if(text.starts_with("invalid_wait:")) code = ClockCode::invalid_wait;
      else throw;
    }
    records.push_back(
        {code, {MonotonicTime{old.started}, MonotonicTime{old.deadline}, MonotonicTime{old.wake}, WatchGeneration{old.generation}, old.watching, old.stopped}});
  }
  return records;
}
}
