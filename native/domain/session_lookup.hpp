#pragma once
#include <cstdint>
#include <optional>
#include <string_view>

namespace pal::shell::domain {
enum class SessionLookupIntent : std::uint8_t { observation, cleanup_retry };
enum class SessionLookupFailure : std::uint8_t { unknown_or_retired, output_cleanup_pending };
struct SessionLookupFacts {
  bool exists;
  bool exposed;
  bool cleanup_started;
  SessionLookupIntent intent;
};
[[nodiscard]] constexpr std::optional<SessionLookupFailure> lookup_failure(SessionLookupFacts facts) noexcept {
  if(!facts.exists || !facts.exposed) return SessionLookupFailure::unknown_or_retired;
  if(facts.cleanup_started && facts.intent != SessionLookupIntent::cleanup_retry) return SessionLookupFailure::output_cleanup_pending;
  return std::nullopt;
}
[[nodiscard]] constexpr std::string_view lookup_diagnostic(SessionLookupFailure failure) noexcept {
  switch(failure) {
  case SessionLookupFailure::unknown_or_retired:
    return "invalid_session: unknown or retired runtime/session";
  case SessionLookupFailure::output_cleanup_pending:
    return "invalid_session: output cleanup pending";
  }
  return "invalid_session: unrecognized lookup failure";
}
}
