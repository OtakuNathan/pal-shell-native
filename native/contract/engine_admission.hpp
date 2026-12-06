#pragma once
#include "native/domain/engine_admission_outcome.hpp"
#include <variant>
#include "native/domain/launch_admission.hpp"
namespace pal::shell::contract {
enum class ControlInputFailure { read_wait, watch_budget, extension, terminal_size, output_chunk_range };
enum class LaunchResourceFailure { identity_exhausted, allocation };
class EngineAdmission {
  std::variant<domain::PostAdmission, ControlInputFailure, domain::LaunchAdmission, LaunchResourceFailure> result_;
public:
  EngineAdmission(domain::PostAdmission result) noexcept : result_(result) {}
  EngineAdmission(ControlInputFailure result) noexcept : result_(result) {}
  EngineAdmission(domain::LaunchAdmission result) noexcept : result_(result) {}
  EngineAdmission(LaunchResourceFailure result) noexcept : result_(result) {}
  [[nodiscard]] bool accepted() const noexcept {
    auto result = std::get_if<domain::PostAdmission>(&result_);
    return result && *result == domain::PostAdmission::accepted;
  }
  [[nodiscard]] bool invalid_argument() const noexcept { return std::holds_alternative<ControlInputFailure>(result_) || std::holds_alternative<domain::LaunchAdmission>(result_); }
  [[nodiscard]] const auto& result() const noexcept { return result_; }
  [[nodiscard]] std::string_view diagnostic() const noexcept {
    if(auto result = std::get_if<domain::PostAdmission>(&result_)) return domain::post_diagnostic(*result);
    if(auto result = std::get_if<domain::LaunchAdmission>(&result_)) return domain::launch_diagnostic(*result);
    if(auto result = std::get_if<LaunchResourceFailure>(&result_))
      return *result == LaunchResourceFailure::identity_exhausted ? "local engine ID range exhausted" : "session owner allocation failed";
    switch(std::get<ControlInputFailure>(result_)) {
    case ControlInputFailure::read_wait: return "negative wait budget";
    case ControlInputFailure::watch_budget: return "invalid watch budget";
    case ControlInputFailure::extension: return "positive extension required";
    case ControlInputFailure::terminal_size: return "invalid terminal size";
    case ControlInputFailure::output_chunk_range: return "invalid output chunk range";
    }
    return "invalid control input";
  }
};
}
