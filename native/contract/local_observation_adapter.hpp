#pragma once
#include "native/contract/legacy_observation.hpp"
#include "local_wire_generated.h"

namespace pal::shell::contract {
// LocalEvent is generated from the original, unchanged Local wire schema.
// Epoch comes from the retained bound Hello receipt, never from this event.
inline PassiveSnapshotResult project_local_observation(WorkerEpoch epoch, LocalEvent value) noexcept {
  auto output = value.output ? OutputIdentity{LocalOutputId{value.output}} : OutputIdentity{std::monostate{}};
  auto returncode = value.has_returncode ? std::optional<std::int32_t>{value.returncode} : std::nullopt;
  return snapshot_from_legacy({std::move(epoch),       value.session,           std::move(output),       value.request,          value.event_sequence,
                               value.watch_generation, std::move(value.status), value.stdout_total,      value.stderr_total,     returncode,
                               value.signal,           value.watching,          value.has_deadline,      value.has_wake,         value.truncated,
                               value.elapsed_ms,       value.remaining_ms,      value.wake_remaining_ms, std::move(value.error), std::nullopt});
}
}
