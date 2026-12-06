#pragma once
#include <optional>
namespace pal::shell::contract {
enum class EngineInitStage { invalid_capacity, allocation, thread, loop, executor };
struct EngineInitFailure { EngineInitStage stage; int code = 0; [[nodiscard]] const char* diagnostic() const noexcept; };
using EngineInitOutcome = std::optional<EngineInitFailure>;
enum class EngineBindOutcome { bound, unavailable };
enum class EngineCloseOutcome { closed, from_callback };
}
