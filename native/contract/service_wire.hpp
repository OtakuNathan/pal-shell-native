#pragma once

#include "native/contract/legacy_observation.hpp"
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
  std::uint32_t wait_ms = 0;
};
struct OutputWire {
  std::string epoch;
  w::option<std::uint64_t> local{};
  w::option<std::string> remote{};
};
// Ordinary process intent, separate from protected authorization grants.
// The matched native Worker dispatches these owning Portal records.
struct SubmitWire {
  OperationWire identity;
  std::string command;
  std::string cwd;
  w::option<std::string> stdin_text{};
  bool tty = false;
  std::uint32_t wait_ms = 0;
  w::option<std::uint32_t> timeout_ms{};
};
struct SessionControlWire {
  OperationWire operation;
  SessionWire session;
};
struct WatchWire {
  SessionControlWire identity;
  std::uint32_t wait_ms = 0;
  std::uint32_t extend_ms = 0;
};
struct ExtendWire {
  SessionControlWire identity;
  std::uint32_t extend_ms = 0;
};
struct ResizeWire {
  SessionControlWire identity;
  std::uint16_t rows = 0;
  std::uint16_t columns = 0;
};
struct InputWire {
  SessionControlWire identity;
  std::string text;
};
struct ReadOutputWire {
  OutputWire identity;
  std::uint8_t stream = 0;
  std::uint64_t offset = 0;
  std::uint32_t max_bytes = 0;
  std::string snapshot_proof;
};
struct OutputChunkWire {
  std::uint64_t offset = 0;
  std::string bytes;
  bool eof = false;
  std::uint64_t total = 0;
};
struct SnapshotWire {
  SessionWire identity;
  std::uint64_t sequence = 0;
  std::uint64_t watch = 0;
  std::uint8_t state = 0;
  std::uint64_t stdout_bytes = 0;
  std::uint64_t stderr_bytes = 0;
  w::option<std::int32_t> exit_status{};
  std::uint64_t session_id = 0;
  std::uint64_t output_id = 0;
  std::string output_token;
  std::string proof;
  std::string execution;
  std::string event_kind;
  std::uint64_t elapsed_ms = 0, remaining_ms = 0, wake_remaining_ms = 0;
  bool has_deadline = false, has_wake = false, watching = true, tty = false, truncated = false;
  std::int32_t signal = 0;
  std::string error;
  std::string observation_error;
  std::uint64_t event_cursor = 0;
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
// A foreground terminal result does not have to expose a live session.
// A pending operation has no process result yet.
enum class QueryState : std::uint8_t { pending, complete, failed };
enum class ControlReceiptKind : std::uint8_t {
  input_accepted,
  released,
  output_released,
  acknowledged,
  wait_cancelled,
  cancel_requested,
  write_acquired,
  write_released
};
struct ControlReceiptWire {
  std::uint8_t kind = 0;
};
struct OutputReadReplyWire {
  w::option<OutputChunkWire> chunk{};
  w::option<FailureWire> failure{};
};
struct QueryWire {
  OperationWire identity;
  std::uint8_t state = 0;
  w::option<SnapshotWire> snapshot{};
  w::option<FailureWire> failure{};
  w::option<ControlReceiptWire> control{};
};

struct ReadSessionWire {
  SessionWire identity;
  std::uint32_t wait_ms = 0;
  std::string operation;
};
struct EventCursorWire {
  std::string epoch;
  std::uint64_t cursor = 0;
  std::uint32_t wait_ms = 0;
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
// Pure shape/admission facts only. Passing these checks does not authorize
// the underlying operation. Each existing backend still applies its own
// tighter limits and its existing policy before any effect.
inline bool valid_operation_identity(OperationWire input) noexcept {
  return bool(WorkerEpoch::parse(std::move(input.epoch))) && bool(OperationId::parse(std::move(input.operation)));
}
inline bool valid_control_identity(SessionControlWire input) noexcept {
  return input.operation.epoch == input.session.epoch && valid_operation_identity(std::move(input.operation)) &&
         bool(decode_identity(std::move(input.session)));
}
inline bool valid_submission_shape(SubmitWire input) noexcept {
  return valid_operation_identity(std::move(input.identity)) && !input.command.empty() && input.command.size() <= 262144 &&
         input.command.find('\0') == std::string::npos && input.cwd.size() <= 65536 && input.cwd.find('\0') == std::string::npos &&
         (!input.stdin_text.present || (!input.tty && input.stdin_text.value.size() <= 1048576)) && input.wait_ms <= 300000 &&
         (!input.timeout_ms.present || (input.timeout_ms.value > 0 && input.timeout_ms.value <= 2147483647));
}
inline bool valid_watch_shape(WatchWire value) noexcept {
  return valid_control_identity(std::move(value.identity)) && value.wait_ms > 0 && value.wait_ms <= 300000 && value.extend_ms <= 2147483647;
}
inline bool valid_extend_shape(ExtendWire value) noexcept {
  return valid_control_identity(std::move(value.identity)) && value.extend_ms > 0 && value.extend_ms <= 2147483647;
}
inline bool valid_resize_shape(ResizeWire value) noexcept { return valid_control_identity(std::move(value.identity)) && value.rows > 0 && value.columns > 0; }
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
// The host binding is supplied by the caller's retained owner, never by the
// observation frame. A numerically equal session on a different target is
// not the same session.
struct BoundObservation {
  TargetId target;
  BindingId binding;
  ScopedObservation value;
};
inline bool may_replace(BoundObservation before, BoundObservation after, bool owner_still_current, bool retired) noexcept {
  const auto same_identity = before.target == after.target && before.binding == after.binding && before.value.identity.epoch == after.value.identity.epoch &&
                             before.value.identity.session == after.value.identity.session;
  return may_adopt({owner_still_current, retired, same_identity}) && nonregressing(before.value.snapshot, after.value.snapshot);
}
struct BoundOutputIdentity {
  WorkerEpoch epoch;
  OutputIdentity value;
};
inline std::optional<BoundOutputIdentity> decode_output(OutputWire input) noexcept {
  auto epoch = WorkerEpoch::parse(std::move(input.epoch));
  if(!epoch || input.local.present == input.remote.present) return std::nullopt;
  if(input.local.present) {
    if(!input.local.value) return std::nullopt;
    return BoundOutputIdentity{std::move(*epoch), LocalOutputId{input.local.value}};
  }
  auto token = OutputToken::parse(std::move(input.remote.value));
  if(!token) return std::nullopt;
  return BoundOutputIdentity{std::move(*epoch), std::move(*token)};
}
inline bool valid_failure(FailureWire input) noexcept {
  return input.extent <= static_cast<std::uint8_t>(Extent::unknown) && !input.code.empty() && input.code.size() <= 128 &&
         input.code.find('\0') == std::string::npos && input.diagnostic.size() <= 8192;
}
inline bool valid_observation(ObservationWire input) noexcept {
  if(input.snapshot.present == input.failure.present) return false;
  return input.snapshot.present ? bool(decode_snapshot(std::move(input.snapshot.value))) : valid_failure(std::move(input.failure.value));
}
inline bool valid_query(QueryWire input) noexcept {
  auto epoch = WorkerEpoch::parse(std::move(input.identity.epoch));
  auto operation = OperationId::parse(std::move(input.identity.operation));
  if(!epoch || !operation || input.state > static_cast<std::uint8_t>(QueryState::failed)) return false;
  switch(static_cast<QueryState>(input.state)) {
  case QueryState::pending:
    return !input.snapshot.present && !input.failure.present && !input.control.present;
  case QueryState::failed:
    return !input.snapshot.present && !input.control.present && input.failure.present && valid_failure(std::move(input.failure.value));
  case QueryState::complete:
    if(input.failure.present || input.snapshot.present == input.control.present) return false;
    if(input.control.present) return input.control.value.kind <= static_cast<std::uint8_t>(ControlReceiptKind::write_released);
    auto value = std::move(input.snapshot.value);
    auto snapshot_epoch = WorkerEpoch::parse(value.identity.epoch);
    if(!snapshot_epoch || *snapshot_epoch != *epoch || value.state > static_cast<std::uint8_t>(ProcessState::failed)) return false;
    if(!value.identity.session) return terminal(static_cast<ProcessState>(value.state));
    return bool(decode_snapshot(std::move(value)));
  }
  return false;
}
inline bool valid_delivery(DeliveryWire input) noexcept {
  return bool(decode_output(std::move(input.identity))) && input.state <= static_cast<std::uint8_t>(DeliveryState::failed);
}
} // namespace pal::shell::contract::wire_projection

// Portal requires record declarations at global scope.
namespace shell_wire = pal::shell::contract::wire_projection;
namespace shell_w = portal::wire;
using ShellObservationSequence = shell_w::sequence<shell_w::record<shell_wire::SnapshotWire>, 64>;
#define SHELL_SESSION_FIELDS(X, T) X(T, 1, epoch, shell_w::blob<64>) X(T, 2, session, shell_w::u64)
PORTAL_WIRE_RECORD(shell_wire::SessionWire, 0x5101, 1, SHELL_SESSION_FIELDS);
#define SHELL_OPERATION_FIELDS(X, T) X(T, 1, epoch, shell_w::blob<64>) X(T, 2, operation, shell_w::blob<128>) X(T, 3, wait_ms, shell_w::u32)
PORTAL_WIRE_RECORD(shell_wire::OperationWire, 0x5102, 1, SHELL_OPERATION_FIELDS);
#define SHELL_OUTPUT_FIELDS(X, T)                                                                                                                              \
  X(T, 1, epoch, shell_w::blob<64>) X(T, 2, local, shell_w::maybe<shell_w::u64>) X(T, 3, remote, shell_w::maybe<shell_w::blob<128>>)
PORTAL_WIRE_RECORD(shell_wire::OutputWire, 0x5103, 1, SHELL_OUTPUT_FIELDS);
#define SHELL_SNAPSHOT_FIELDS(X, T)                                                                                                                            \
  X(T, 1, identity, shell_w::record<shell_wire::SessionWire>)                                                                                                  \
  X(T, 2, sequence, shell_w::u64)                                                                                                                              \
  X(T, 3, watch, shell_w::u64)                                                                                                                                 \
  X(T, 4, state, shell_w::u8) X(T, 5, stdout_bytes, shell_w::u64) X(T, 6, stderr_bytes, shell_w::u64) X(T, 7, exit_status, shell_w::maybe<shell_w::i32>) \
  X(T, 8, session_id, shell_w::u64) X(T, 9, output_id, shell_w::u64) X(T, 10, output_token, shell_w::blob<128>) \
  X(T, 11, proof, shell_w::blob<2048>) X(T, 12, execution, shell_w::blob<128>) X(T, 13, event_kind, shell_w::blob<128>) \
  X(T, 14, elapsed_ms, shell_w::u64) X(T, 15, remaining_ms, shell_w::u64) X(T, 16, wake_remaining_ms, shell_w::u64) \
  X(T, 17, has_deadline, shell_w::boolean) X(T, 18, has_wake, shell_w::boolean) X(T, 19, watching, shell_w::boolean) \
  X(T, 20, tty, shell_w::boolean) X(T, 21, truncated, shell_w::boolean) X(T, 22, signal, shell_w::i32) \
  X(T, 23, error, shell_w::blob<8192>) X(T, 24, observation_error, shell_w::blob<8192>) X(T, 25, event_cursor, shell_w::u64)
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
#define SHELL_READ_FIELDS(X, T) X(T, 1, identity, shell_w::record<shell_wire::SessionWire>) X(T, 2, wait_ms, shell_w::u32) X(T, 3, operation, shell_w::blob<128>)
PORTAL_WIRE_RECORD(shell_wire::ReadSessionWire, 0x5109, 1, SHELL_READ_FIELDS);
#define SHELL_CURSOR_FIELDS(X, T) X(T, 1, epoch, shell_w::blob<64>) X(T, 2, cursor, shell_w::u64) X(T, 3, wait_ms, shell_w::u32)
PORTAL_WIRE_RECORD(shell_wire::EventCursorWire, 0x510a, 1, SHELL_CURSOR_FIELDS);
#define SHELL_EVENTS_FIELDS(X, T)                                                                                                                              \
  X(T, 1, cursor, shell_w::u64) X(T, 2, observations, ShellObservationSequence) X(T, 3, failure, shell_w::maybe<shell_w::record<shell_wire::FailureWire>>)
PORTAL_WIRE_RECORD(shell_wire::EventBatchWire, 0x510b, 1, SHELL_EVENTS_FIELDS);
#define SHELL_SUBMIT_FIELDS(X, T)                                                                                                                              \
  X(T, 1, identity, shell_w::record<shell_wire::OperationWire>)                                                                                                \
  X(T, 2, command, shell_w::blob<262144>)                                                                                                                      \
  X(T, 3, cwd, shell_w::blob<65536>) X(T, 4, stdin_text, shell_w::maybe<shell_w::blob<1048576>>) X(T, 5, tty, shell_w::boolean) X(T, 6, wait_ms, shell_w::u32) \
      X(T, 7, timeout_ms, shell_w::maybe<shell_w::u32>)
PORTAL_WIRE_RECORD(shell_wire::SubmitWire, 0x510d, 1, SHELL_SUBMIT_FIELDS);
#define SHELL_SESSION_CONTROL_FIELDS(X, T)                                                                                                                     \
  X(T, 1, operation, shell_w::record<shell_wire::OperationWire>) X(T, 2, session, shell_w::record<shell_wire::SessionWire>)
PORTAL_WIRE_RECORD(shell_wire::SessionControlWire, 0x510e, 1, SHELL_SESSION_CONTROL_FIELDS);
#define SHELL_WATCH_FIELDS(X, T)                                                                                                                               \
  X(T, 1, identity, shell_w::record<shell_wire::SessionControlWire>) X(T, 2, wait_ms, shell_w::u32) X(T, 3, extend_ms, shell_w::u32)
PORTAL_WIRE_RECORD(shell_wire::WatchWire, 0x510f, 1, SHELL_WATCH_FIELDS);
#define SHELL_EXTEND_FIELDS(X, T) X(T, 1, identity, shell_w::record<shell_wire::SessionControlWire>) X(T, 2, extend_ms, shell_w::u32)
PORTAL_WIRE_RECORD(shell_wire::ExtendWire, 0x5110, 1, SHELL_EXTEND_FIELDS);
#define SHELL_RESIZE_FIELDS(X, T) X(T, 1, identity, shell_w::record<shell_wire::SessionControlWire>) X(T, 2, rows, shell_w::u16) X(T, 3, columns, shell_w::u16)
PORTAL_WIRE_RECORD(shell_wire::ResizeWire, 0x5111, 1, SHELL_RESIZE_FIELDS);
#define SHELL_INPUT_FIELDS(X, T) X(T, 1, identity, shell_w::record<shell_wire::SessionControlWire>) X(T, 2, text, shell_w::blob<65536>)
PORTAL_WIRE_RECORD(shell_wire::InputWire, 0x5112, 1, SHELL_INPUT_FIELDS);
#define SHELL_READ_OUTPUT_FIELDS(X, T)                                                                                                                         \
  X(T, 1, identity, shell_w::record<shell_wire::OutputWire>) X(T, 2, stream, shell_w::u8) X(T, 3, offset, shell_w::u64) X(T, 4, max_bytes, shell_w::u32) \
  X(T, 5, snapshot_proof, shell_w::blob<2048>)
PORTAL_WIRE_RECORD(shell_wire::ReadOutputWire, 0x5113, 1, SHELL_READ_OUTPUT_FIELDS);
#define SHELL_CHUNK_FIELDS(X, T) X(T, 1, offset, shell_w::u64) X(T, 2, bytes, shell_w::blob<262144>) X(T, 3, eof, shell_w::boolean) X(T, 4, total, shell_w::u64)
PORTAL_WIRE_RECORD(shell_wire::OutputChunkWire, 0x5114, 1, SHELL_CHUNK_FIELDS);
#define SHELL_CONTROL_RECEIPT_FIELDS(X, T) X(T, 1, kind, shell_w::u8)
PORTAL_WIRE_RECORD(shell_wire::ControlReceiptWire, 0x5115, 1, SHELL_CONTROL_RECEIPT_FIELDS);
#define SHELL_OUTPUT_READ_REPLY_FIELDS(X, T)                                                                                                                   \
  X(T, 1, chunk, shell_w::maybe<shell_w::record<shell_wire::OutputChunkWire>>) X(T, 2, failure, shell_w::maybe<shell_w::record<shell_wire::FailureWire>>)
PORTAL_WIRE_RECORD(shell_wire::OutputReadReplyWire, 0x5116, 1, SHELL_OUTPUT_READ_REPLY_FIELDS);
#undef SHELL_SUBMIT_FIELDS
#undef SHELL_SESSION_CONTROL_FIELDS
#undef SHELL_WATCH_FIELDS
#undef SHELL_EXTEND_FIELDS
#undef SHELL_RESIZE_FIELDS
#undef SHELL_INPUT_FIELDS
#undef SHELL_READ_OUTPUT_FIELDS
#undef SHELL_CHUNK_FIELDS
#undef SHELL_CONTROL_RECEIPT_FIELDS
#undef SHELL_OUTPUT_READ_REPLY_FIELDS
#define SHELL_QUERY_FIELDS(X, T)                                                                                                                               \
  X(T, 1, identity, shell_w::record<shell_wire::OperationWire>)                                                                                                \
  X(T, 2, state, shell_w::u8)                                                                                                                                  \
  X(T, 3, snapshot, shell_w::maybe<shell_w::record<shell_wire::SnapshotWire>>) X(T, 4, failure, shell_w::maybe<shell_w::record<shell_wire::FailureWire>>)      \
      X(T, 5, control, shell_w::maybe<shell_w::record<shell_wire::ControlReceiptWire>>)
PORTAL_WIRE_RECORD(shell_wire::QueryWire, 0x510c, 1, SHELL_QUERY_FIELDS);
#undef SHELL_QUERY_FIELDS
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
