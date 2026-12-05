#pragma once
#include "native/contract/legacy_observation.hpp"
#include <nlohmann/json.hpp>

namespace pal::shell::contract {
namespace detail {
using Json = nlohmann::json;

// Helpers operate only on the caller's already decoded observation object.
// No transport, authentication, command or output access lives in this codec.
inline std::optional<std::uint64_t> number(const Json& value) noexcept {
  if(value.is_number_unsigned()) return value.get<std::uint64_t>();
  if(value.is_number_integer()) {
    auto signed_value = value.get<std::int64_t>();
    if(signed_value >= 0) return static_cast<std::uint64_t>(signed_value);
  }
  return std::nullopt;
}
inline std::optional<std::int32_t> signed_number(const Json& value) noexcept {
  if(value.is_number_unsigned()) {
    auto n = value.get<std::uint64_t>();
    if(n <= static_cast<std::uint64_t>(std::numeric_limits<std::int32_t>::max())) return static_cast<std::int32_t>(n);
  } else if(value.is_number_integer()) {
    auto n = value.get<std::int64_t>();
    if(n >= std::numeric_limits<std::int32_t>::min() && n <= std::numeric_limits<std::int32_t>::max()) return static_cast<std::int32_t>(n);
  }
  return std::nullopt;
}
inline std::optional<std::uint64_t> optional_number(const Json& value, const char* key, bool nullable = false) noexcept {
  auto field = value.find(key);
  if(field == value.end()) return 0;
  if(field->is_null()) return nullable ? std::optional<std::uint64_t>{0} : std::nullopt;
  return number(*field);
}
inline std::optional<bool> flag(const Json& value, const char* key, bool default_value) noexcept {
  auto field = value.find(key);
  if(field == value.end()) return default_value;
  if(!field->is_boolean()) return std::nullopt;
  return field->get<bool>();
}
inline std::optional<std::string> bounded_text(const Json& value, std::size_t limit) noexcept {
  if(!value.is_string()) return std::nullopt;
  const auto& s = value.get_ref<const std::string&>();
  if(s.size() > limit || s.find('\0') != std::string::npos) return std::nullopt;
  return s;
}
} // namespace detail

// A v3 observation is already authenticated/associated with a retained binding
// by the existing owner. Check the epoch again before returning any facts.
// Opaque snapshot proof, shell metadata, and other unrelated fields are not
// interpreted as authority by this projection.
[[nodiscard]] inline PassiveSnapshotResult project_v3_observation(WorkerEpoch expected, nlohmann::json value) noexcept {
  using namespace detail;
  constexpr auto invalid = SnapshotDecodeCode::invalid_legacy_field;
  if(!value.is_object()) return invalid;
  auto runtime = value.find("runtime_epoch");
  auto session_field = value.find("session_id");
  auto status_field = value.find("status");
  if(runtime == value.end() || session_field == value.end() || status_field == value.end()) return invalid;
  auto epoch_text = bounded_text(*runtime, 64);
  if(!epoch_text) return invalid;
  auto epoch = WorkerEpoch::parse(std::move(*epoch_text));
  if(!epoch) return invalid;
  if(*epoch != expected) return SnapshotDecodeCode::stale_epoch;
  auto session = number(*session_field);
  auto status = bounded_text(*status_field, 32);
  if(!session || !status) return invalid;
  OutputIdentity output;
  auto output_field = value.find("output_id");
  if(output_field != value.end() && !output_field->is_null()) {
    if(output_field->is_string()) {
      auto text = bounded_text(*output_field, 128);
      if(!text) return invalid;
      if(!text->empty()) {
        auto token = OutputToken::parse(std::move(*text));
        if(!token) return invalid;
        output = std::move(*token);
      }
    } else {
      auto id = number(*output_field);
      // A remote worker exports an opaque token, never a local numeric ID.
      if(!id || *id != 0) return invalid;
    }
  }
  auto seq = optional_number(value, "event_sequence");
  auto watch = optional_number(value, "watch_generation");
  auto stdout_bytes = optional_number(value, "stdout_total");
  auto stderr_bytes = optional_number(value, "stderr_total");
  auto elapsed = optional_number(value, "elapsed_ms");
  auto remaining = optional_number(value, "remaining_ms", true);
  auto wake = optional_number(value, "wake_remaining_ms", true);
  auto watching = flag(value, "watching", true);
  auto has_deadline = flag(value, "has_deadline", false);
  auto has_wake = flag(value, "has_wake", false);
  auto truncated = flag(value, "truncated", false);
  if(!seq || !watch || !stdout_bytes || !stderr_bytes || !elapsed || !remaining || !wake || !watching || !has_deadline || !has_wake || !truncated)
    return invalid;
  auto remaining_field = value.find("remaining_ms");
  auto wake_field = value.find("wake_remaining_ms");
  if((*has_deadline && remaining_field != value.end() && remaining_field->is_null()) || (*has_wake && wake_field != value.end() && wake_field->is_null()))
    return invalid;
  std::optional<std::int32_t> rc;
  auto rc_field = value.find("returncode");
  if(rc_field != value.end() && !rc_field->is_null()) {
    rc = signed_number(*rc_field);
    if(!rc) return invalid;
  }
  std::int32_t signal = 0;
  auto signal_field = value.find("signal");
  if(signal_field != value.end() && !signal_field->is_null()) {
    auto decoded = signed_number(*signal_field);
    if(!decoded || *decoded < 0) return invalid;
    signal = *decoded;
  }
  std::optional<std::string> error, observation_error;
  auto error_field = value.find("error");
  if(error_field != value.end() && !error_field->is_null()) {
    error = bounded_text(*error_field, 8192);
    if(!error) return invalid;
  }
  auto observation_field = value.find("observation_error");
  if(observation_field != value.end() && !observation_field->is_null()) {
    observation_error = bounded_text(*observation_field, 8192);
    if(!observation_error) return invalid;
  }
  return snapshot_from_legacy({std::move(*epoch),
                               *session,
                               std::move(output),
                               0,
                               *seq,
                               *watch,
                               std::move(*status),
                               *stdout_bytes,
                               *stderr_bytes,
                               rc,
                               signal,
                               *watching,
                               *has_deadline,
                               *has_wake,
                               *truncated,
                               *elapsed,
                               *remaining,
                               *wake,
                               std::move(error),
                               std::move(observation_error)});
}
} // namespace pal::shell::contract
