#pragma once

#include "native/contract/receipt.hpp"
#include <portal/rpc.h>

namespace pal::shell::contract::wire_projection {
namespace w = portal::wire;
namespace rpc = portal::typed_rpc;

// The codec fields are owning ABI values, not domain authority. Convert and
// validate at the boundary; never treat a wire string as a trusted identity.
struct SessionWire {
  std::string epoch;
  std::uint64_t session = 0;
};
struct OperationWire {
  std::string epoch;
  std::string operation;
};
struct OutputWire {
  std::string epoch;
  std::string output;
};
struct SnapshotWire {
  SessionWire identity;
  std::uint64_t sequence = 0;
  std::uint64_t watch = 0;
  std::uint8_t state = 0;
  std::uint64_t stdout_bytes = 0;
  std::uint64_t stderr_bytes = 0;
  w::option<std::int32_t> exit_status{};
};
struct FailureWire {
  std::uint8_t extent = 0;
  std::string code;
  std::string diagnostic;
};
struct ObservationWire {
  w::option<SnapshotWire> snapshot{};
  w::option<FailureWire> failure{};
};
struct DeliveryWire {
  OutputWire identity;
  std::uint64_t revision = 0;
  std::uint64_t sequence = 0;
  std::uint64_t stdout_bytes = 0;
  std::uint64_t stderr_bytes = 0;
  std::uint8_t state = 0;
};
struct ReceiptWire {
  w::option<FailureWire> failure{};
};

struct ReadSessionWire {
  SessionWire identity;
  std::uint32_t wait_ms = 0;
};
struct EventCursorWire {
  std::string epoch;
  std::uint64_t cursor = 0;
};
struct EventBatchWire {
  std::uint64_t cursor = 0;
  std::vector<SnapshotWire> observations;
  w::option<FailureWire> failure{};
};

struct SessionIdentity {
  WorkerEpoch epoch;
  SessionId session;
};
struct ScopedObservation {
  SessionIdentity identity;
  Snapshot snapshot;
};

inline std::optional<SessionIdentity> decode_identity(SessionWire input) noexcept {
  auto epoch = WorkerEpoch::parse(std::move(input.epoch));
  if(!epoch || input.session == 0) return std::nullopt;
  return SessionIdentity{std::move(*epoch), SessionId{input.session}};
}
inline std::optional<ScopedObservation> decode_snapshot(SnapshotWire input) noexcept {
  auto identity = decode_identity(std::move(input.identity));
  if(!identity || input.state > static_cast<std::uint8_t>(ProcessState::failed)) return std::nullopt;
  auto state = static_cast<ProcessState>(input.state);
  if(!terminal(state) && input.exit_status.present) return std::nullopt;
  auto exit = input.exit_status.present ? std::optional<std::int32_t>{input.exit_status.value} : std::nullopt;
  Snapshot snapshot{identity->session,
                    EventSequence{input.sequence},
                    WatchGeneration{input.watch},
                    state,
                    {ByteCursor{input.stdout_bytes}, ByteCursor{input.stderr_bytes}},
                    exit};
  return ScopedObservation{std::move(*identity), snapshot};
}
inline bool may_replace(ScopedObservation before, ScopedObservation after, bool owner_still_current, bool retired) noexcept {
  const auto same_identity = before.identity.epoch == after.identity.epoch && before.identity.session == after.identity.session;
  return may_adopt({owner_still_current, retired, same_identity}) && nonregressing(before.snapshot, after.snapshot);
}
inline bool valid_failure(FailureWire input) noexcept {
  return input.extent <= static_cast<std::uint8_t>(Extent::unknown) && !input.code.empty() && input.code.size() <= 128 &&
         input.code.find('\0') == std::string::npos && input.diagnostic.size() <= 8192;
}
inline bool valid_observation(ObservationWire input) noexcept {
  if(input.snapshot.present == input.failure.present) return false;
  return input.snapshot.present ? bool(decode_snapshot(std::move(input.snapshot.value))) : valid_failure(std::move(input.failure.value));
}
} // namespace pal::shell::contract::wire_projection

// Portal requires record declarations at global scope.
namespace shell_wire = pal::shell::contract::wire_projection;
namespace shell_w = portal::wire;
using ShellObservationSequence = shell_w::sequence<shell_w::record<shell_wire::SnapshotWire>, 64>;
#define SHELL_SESSION_FIELDS(X, T) X(T, 1, epoch, shell_w::blob<64>) X(T, 2, session, shell_w::u64)
PORTAL_WIRE_RECORD(shell_wire::SessionWire, 0x5101, 1, SHELL_SESSION_FIELDS);
#define SHELL_OPERATION_FIELDS(X, T) X(T, 1, epoch, shell_w::blob<64>) X(T, 2, operation, shell_w::blob<128>)
PORTAL_WIRE_RECORD(shell_wire::OperationWire, 0x5102, 1, SHELL_OPERATION_FIELDS);
#define SHELL_OUTPUT_FIELDS(X, T) X(T, 1, epoch, shell_w::blob<64>) X(T, 2, output, shell_w::blob<128>)
PORTAL_WIRE_RECORD(shell_wire::OutputWire, 0x5103, 1, SHELL_OUTPUT_FIELDS);
#define SHELL_SNAPSHOT_FIELDS(X, T)                                                                                                                            \
  X(T, 1, identity, shell_w::record<shell_wire::SessionWire>)                                                                                                  \
  X(T, 2, sequence, shell_w::u64)                                                                                                                              \
  X(T, 3, watch, shell_w::u64)                                                                                                                                 \
  X(T, 4, state, shell_w::u8) X(T, 5, stdout_bytes, shell_w::u64) X(T, 6, stderr_bytes, shell_w::u64) X(T, 7, exit_status, shell_w::maybe<shell_w::i32>)
PORTAL_WIRE_RECORD(shell_wire::SnapshotWire, 0x5104, 1, SHELL_SNAPSHOT_FIELDS);
#define SHELL_FAILURE_FIELDS(X, T) X(T, 1, extent, shell_w::u8) X(T, 2, code, shell_w::blob<128>) X(T, 3, diagnostic, shell_w::blob<8192>)
PORTAL_WIRE_RECORD(shell_wire::FailureWire, 0x5105, 1, SHELL_FAILURE_FIELDS);
#define SHELL_OBSERVATION_FIELDS(X, T)                                                                                                                         \
  X(T, 1, snapshot, shell_w::maybe<shell_w::record<shell_wire::SnapshotWire>>) X(T, 2, failure, shell_w::maybe<shell_w::record<shell_wire::FailureWire>>)
PORTAL_WIRE_RECORD(shell_wire::ObservationWire, 0x5106, 1, SHELL_OBSERVATION_FIELDS);
#define SHELL_DELIVERY_FIELDS(X, T)                                                                                                                            \
  X(T, 1, identity, shell_w::record<shell_wire::OutputWire>)                                                                                                   \
  X(T, 2, revision, shell_w::u64)                                                                                                                              \
  X(T, 3, sequence, shell_w::u64) X(T, 4, stdout_bytes, shell_w::u64) X(T, 5, stderr_bytes, shell_w::u64) X(T, 6, state, shell_w::u8)
PORTAL_WIRE_RECORD(shell_wire::DeliveryWire, 0x5107, 1, SHELL_DELIVERY_FIELDS);
#define SHELL_RECEIPT_FIELDS(X, T) X(T, 1, failure, shell_w::maybe<shell_w::record<shell_wire::FailureWire>>)
PORTAL_WIRE_RECORD(shell_wire::ReceiptWire, 0x5108, 1, SHELL_RECEIPT_FIELDS);
#define SHELL_READ_FIELDS(X, T) X(T, 1, identity, shell_w::record<shell_wire::SessionWire>) X(T, 2, wait_ms, shell_w::u32)
PORTAL_WIRE_RECORD(shell_wire::ReadSessionWire, 0x5109, 1, SHELL_READ_FIELDS);
#define SHELL_CURSOR_FIELDS(X, T) X(T, 1, epoch, shell_w::blob<64>) X(T, 2, cursor, shell_w::u64)
PORTAL_WIRE_RECORD(shell_wire::EventCursorWire, 0x510a, 1, SHELL_CURSOR_FIELDS);
#define SHELL_EVENTS_FIELDS(X, T)                                                                                                                              \
  X(T, 1, cursor, shell_w::u64) X(T, 2, observations, ShellObservationSequence) X(T, 3, failure, shell_w::maybe<shell_w::record<shell_wire::FailureWire>>)
PORTAL_WIRE_RECORD(shell_wire::EventBatchWire, 0x510b, 1, SHELL_EVENTS_FIELDS);
#undef SHELL_READ_FIELDS
#undef SHELL_CURSOR_FIELDS
#undef SHELL_EVENTS_FIELDS
#undef SHELL_SESSION_FIELDS
#undef SHELL_OPERATION_FIELDS
#undef SHELL_OUTPUT_FIELDS
#undef SHELL_SNAPSHOT_FIELDS
#undef SHELL_FAILURE_FIELDS
#undef SHELL_OBSERVATION_FIELDS
#undef SHELL_DELIVERY_FIELDS
#undef SHELL_RECEIPT_FIELDS

namespace pal::shell::contract::wire_projection {
#define SHELL_METHOD(Name, Id, Revision, Reply, Request) using Name = rpc::signature_method<Id, Revision, Reply(Request)>;
#include "native/contract/shell_service.def"
#undef SHELL_METHOD
}
