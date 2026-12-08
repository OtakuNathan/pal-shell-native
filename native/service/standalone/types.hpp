#pragma once
#ifndef _WIN32
#include "native/contract/auth_wire.hpp"
#include "native/contract/service_wire.hpp"
#include "native/io/local_host_channel.hpp"
#include "native/service/common_worker.hpp"
#include "runtime.h"
#include <array>
#include <cstdint>
#include <cstring>
#include <lease/lease.hpp>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace pal::shell::service::standalone_worker {
namespace channel_io = io::local_host;
namespace wire = contract::wire_projection;
namespace auth = contract::auth_wire;
namespace w = portal::wire;
namespace rpc = portal::typed_rpc;
namespace recovery = host_recovery;
namespace ff = flux_foundry;
namespace cancellation = ::pal::native_v1::execution::file_cancellation;

struct AuthPolicy {
  bool require_auth = false;
  std::string worker_id;
  std::map<std::string, std::array<std::uint8_t, 32>> authorized_clients;
};
struct BoundaryRequest {
  std::uint64_t id;
  std::string method;
  std::string payload;
};
struct BoundaryRoute {
  void* target = nullptr;
  void (*request)(void*, BoundaryRequest) = nullptr;
};
struct OutputInspection {
  std::optional<wire::SnapshotWire> snapshot;
  std::string stdout_path, stderr_path;
};

struct SessionRecord {
  std::uint64_t session_id = 0; // Live Engine session ID (0 for foreground-exited)
  std::uint64_t output_id = 0;  // Engine output ID (retained until ReleaseOutput)
  std::uint64_t identity_id = 0;
  std::string operation_id;
  std::string token;
  std::uint64_t sequence = 0;
  std::uint64_t watch = 0;
  std::uint64_t stdout_bytes = 0;
  std::uint64_t stderr_bytes = 0;
  std::uint8_t state = static_cast<std::uint8_t>(contract::ProcessState::running);
  w::option<std::int32_t> exit_status{};
  bool live_session = false;
  bool output_released = false;
  bool session_released = false;
  portal::pal_shell::Event observed;
  bool measured = false;

  void apply_event(lease::access::shared_access<portal::pal_shell::Event> event_ref) noexcept {
    event_ref.read([&](portal::pal_shell::Event const& ev) noexcept {
      // A late receipt cannot regress a terminal record or a newer watch/event.
      if(ev.watch_generation < watch || ev.event_sequence < sequence) return;
      auto parsed_state = contract::parse_process_status(ev.status);
      if(contract::terminal(static_cast<contract::ProcessState>(state)) && parsed_state && !contract::terminal(*parsed_state)) return;
      observed = ev;
      measured = ev.stdout_total.has_value() && ev.stderr_total.has_value();
      if(auto parsed = contract::parse_process_status(ev.status)) {
        state = static_cast<std::uint8_t>(*parsed);
        if(contract::terminal(*parsed)) live_session = false;
      }
      if(ev.event_sequence > sequence) sequence = ev.event_sequence;
      watch = ev.watch_generation;
      if(ev.stdout_total) stdout_bytes = *ev.stdout_total;
      if(ev.stderr_total) stderr_bytes = *ev.stderr_total;
      if(ev.has_returncode) {
        exit_status = w::option<std::int32_t>{true, ev.returncode};
      } else if(ev.signal > 0) {
        exit_status = w::option<std::int32_t>{true, -ev.signal};
      }
    });
  }

  wire::SnapshotWire to_snapshot(std::string epoch, std::string proof) const {
    wire::SnapshotWire result{
        {std::move(epoch), identity_id}, sequence, watch, state, stdout_bytes, stderr_bytes, exit_status,
    };
    result.session_id = session_id;
    result.output_id = output_id;
    result.output_token = token;
    result.proof = std::move(proof);
    result.execution = operation_id;
    auto const& ev = observed;
    result.event_kind = ev.event_kind;
    result.elapsed_ms = ev.elapsed_ms;
    result.remaining_ms = ev.remaining_ms;
    result.wake_remaining_ms = ev.wake_remaining_ms;
    result.has_deadline = ev.has_deadline;
    result.has_wake = ev.has_wake;
    result.watching = ev.watching;
    result.tty = ev.tty;
    result.truncated = ev.truncated;
    result.signal = ev.signal;
    result.error = ev.error;
    result.observation_error = ev.observation_error;
    return result;
  }
};

struct PendingEngineCall {
  std::uint64_t frame_id = 0;
  std::uint64_t method_id = 0;
  std::string operation_id;
  std::uint64_t session_id = 0;
  std::uint64_t output_id = 0;
  std::uint64_t read_offset = 0;
  std::uint32_t read_max = 0;
  std::uint64_t read_total = 0;
  bool read_stderr = false;
  bool read_eof = false;
  bool counted = false;
  std::string remote_token;
};

struct ReadWait {
  channel_io::Frame frame;
  std::string operation;
  std::uint64_t cursor = 0;
  bool events = false;
  recovery::Handle endpoint;
  cancellation::Control control;
  std::uint64_t auth_peer = 0;
};

inline channel_io::Bytes frame_envelope(std::uint64_t id, w::bytes body) {
  const std::uint32_t length = static_cast<std::uint32_t>(body.size() + 8);
  channel_io::Bytes out(body.size() + 12);
  for(unsigned i = 0; i < 4; ++i) out[i] = static_cast<std::uint8_t>(length >> ((3 - i) * 8));
  for(unsigned i = 0; i < 8; ++i) out[4 + i] = static_cast<std::uint8_t>(id >> ((7 - i) * 8));
  if(!body.empty()) std::memcpy(out.data() + 12, body.data(), body.size());
  return out;
}

inline wire::FailureWire make_failure(contract::Extent extent, std::string code, std::string diagnostic) {
  return wire::FailureWire{static_cast<std::uint8_t>(extent), std::move(code), std::move(diagnostic)};
}

inline std::string hex_digest64(std::string_view input) {
  static constexpr char hex[] = "0123456789abcdef";
  const auto d = common_worker::crypto::sha256(input);
  std::string out;
  out.reserve(64);
  for(auto b : d) {
    out.push_back(hex[(b >> 4) & 0xfu]);
    out.push_back(hex[b & 0xfu]);
  }
  return out;
}
} // namespace pal::shell::service::standalone_worker
#endif
