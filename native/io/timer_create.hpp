#pragma once
#include <optional>
#include <string>
#include <uv.h>
namespace pal::shell::io {
enum class TimerCreateStage { allocation, initialization, registration };
struct TimerCreateFailure {
  TimerCreateStage stage;
  int code;
  std::string diagnostic() const { return uv_strerror(code); }
};
using TimerCreateOutcome = std::optional<TimerCreateFailure>;
}
