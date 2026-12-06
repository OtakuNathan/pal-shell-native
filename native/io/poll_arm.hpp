#pragma once
#include <optional>
#include <string>
#include <uv.h>
namespace pal::shell::io {
struct PollArmFailure {
  int code;
  std::string diagnostic() const { return uv_strerror(code); }
};
enum class PollCreateStage { allocation, nonblocking, initialization, registration };
struct PollCreateFailure {
  PollCreateStage stage;
  int code;
  std::string diagnostic() const {
    if(stage == PollCreateStage::nonblocking) return "nonblocking setup failed";
    return uv_strerror(code);
  }
};
using PollArmOutcome = std::optional<PollArmFailure>;
inline PollArmOutcome poll_arm_outcome(int code) noexcept {
  if(code) return PollArmFailure{code};
  return std::nullopt;
}
}
