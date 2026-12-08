#pragma once
#ifndef _WIN32
#include "native/contract/auth_wire.hpp"
#include "native/contract/service_wire.hpp"
#include "native/service/hub_registry.hpp"
#include "native/service/remote_gate.hpp"
#include "native/service/slot_requests.hpp"
#include "native/service/typed_rpc_transport.hpp"
#include <array>
#include <cstdint>
#include <cstring>
#include <functional>
#include <lease/lease.hpp>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <utility>
#include <vector>

namespace pal::shell::service::hub_sidecar {
namespace wire = contract::wire_projection;
namespace auth = contract::auth_wire;
namespace trpc = typed_rpc_transport;
namespace w = portal::wire;
namespace rpc = portal::typed_rpc;

struct AuthCredentials {
  std::string worker_id;
  std::string client_id;
  std::array<std::uint8_t, 32> private_key{};
};

inline int connect_unix_socket(std::string path) noexcept {
  if(path.empty() || path.size() >= sizeof(sockaddr_un::sun_path)) return -1;
  int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if(fd < 0) return -1;
  sockaddr_un addr{};
  addr.sun_family = AF_UNIX;
  std::memcpy(addr.sun_path, path.data(), path.size());
  if(::connect(fd, reinterpret_cast<sockaddr const*>(&addr), sizeof(addr)) != 0) {
    ::close(fd);
    return -1;
  }
  return fd;
}

// Pure C++ Native Hub Sidecar combining HubRegistry + per-target RemoteGate +
// SlotRequests + Portal TypedRpcTransport over FF/libuv (-fno-exceptions).
// Owns connection generation, reconnect/epoch transitions, mid-flight disconnect
// -> unknown outcome reconciliation, explicit cancellation, late-reply absorption,
// and deterministic join/shutdown with zero shared_ptr or mutexes.
class Sidecar final {
  struct InFlightOp {
    std::uint64_t generation = 0;
    std::uint64_t scope_id = 0;
    std::string operation_id;
    std::string epoch;
    bool tracked_gate = false;
    bool settled = false;
    std::function<void(portal::async_result<wire::QueryWire>)> query_cb;
  };

  struct Slot {
    std::int64_t target = 0;
    std::uint64_t generation = 1;
    std::string epoch;
    std::optional<std::string> previous_epoch;
    RemoteGate gate;
    SlotRequests requests;
    std::unique_ptr<trpc::Transport> transport;
    std::map<std::string, InFlightOp> inflight;
    std::uint64_t absorbed_late_replies = 0;

    Slot(std::int64_t id, std::string ep, uv_loop_t* loop, flux_foundry::uv_executor* exec, int fd)
        : target(id), generation(1), epoch(std::move(ep)), gate(), requests(32, 128),
          transport(fd >= 0 ? std::make_unique<trpc::Transport>(loop, exec, fd) : nullptr) {
      if(!epoch.empty()) gate.connected(epoch);
    }
  };

  struct State {
    std::map<std::int64_t, std::unique_ptr<Slot>> slots;
  };

  hub_registry::Service registry_;
  std::unique_ptr<State> state_;
  lease::access::exclusive_access<State> owner_;
  uv_loop_t* loop_ = nullptr;
  flux_foundry::uv_executor* executor_ = nullptr;

  template <class Result>
  void finish_query_inflight(std::int64_t target_id, std::uint64_t expected_gen, std::string op_id, portal::async_result<Result> result) {
    std::function<void(portal::async_result<wire::QueryWire>)> cb;
    bool counted_dispatch = false;
    owner_.write([&](State& s) {
      auto it = s.slots.find(target_id);
      if(it == s.slots.end()) return;
      auto& slot = *it->second;
      auto op_it = slot.inflight.find(op_id);
      if(op_it == slot.inflight.end() || op_it->second.generation != expected_gen || op_it->second.settled) {
        ++slot.absorbed_late_replies;
        return;
      }
      auto op = std::move(op_it->second);
      slot.inflight.erase(op_it);
      counted_dispatch = true;
      cb = std::move(op.query_cb);

      if(op.tracked_gate) {
        if(bool(result.value) && result.value->state == static_cast<std::uint8_t>(wire::QueryState::complete) && result.value->snapshot.present) {
          RemoteGate::Snapshot snap{};
          snap.operation = op.operation_id;
          snap.epoch = op.epoch;
          snap.session = result.value->snapshot.value.identity.session;
          const auto st = static_cast<contract::ProcessState>(result.value->snapshot.value.state);
          snap.event = contract::terminal(st) ? RemoteGate::Event::terminal : RemoteGate::Event::running;
          slot.gate.snapshot(snap, op.epoch);
        } else if(bool(result.value) && result.value->failure.present &&
                  result.value->failure.value.extent == static_cast<std::uint8_t>(contract::Extent::not_started)) {
          (void)slot.gate.failed(op.operation_id, true, op.epoch);
        } else {
          // Transport error / disconnect / unknown failure extent -> record UNKNOWN outcome!
          (void)slot.gate.failed(op.operation_id, false, op.epoch);
        }
      }
      (void)slot.requests.finish(op.scope_id);
    });
    if(counted_dispatch) (void)registry_.end_dispatch();
    if(cb) cb(std::move(result));
  }

public:
  Sidecar(uv_loop_t* loop, flux_foundry::uv_executor* executor)
      : state_(std::make_unique<State>()), owner_(lease::access::make_rw(*state_)), loop_(loop), executor_(executor) {}
  Sidecar(Sidecar const&) = delete;
  Sidecar& operator=(Sidecar const&) = delete;
  ~Sidecar() { close_all(); }

  int register_target(hub_registry::TargetEntry entry, std::string epoch, int fd) {
    const auto id = entry.target;
    const int rc = registry_.add_target(std::move(entry));
    if(rc != 0) return rc;
    auto slot = std::make_unique<Slot>(id, std::move(epoch), loop_, executor_, fd);
    owner_.write([&](State& s) { s.slots.emplace(id, std::move(slot)); });
    return 0;
  }

  bool freeze() noexcept { return registry_.freeze(); }
  std::string epoch(std::int64_t id) const {
    return owner_.borrow_ro().read([&](State const& s) {
      auto it = s.slots.find(id);
      return it == s.slots.end() ? std::string{} : it->second->epoch;
    });
  }

  bool connected(std::int64_t id) const {
    return owner_.borrow_ro().read([&](State const& s) {
      auto it = s.slots.find(id);
      return it != s.slots.end() && it->second->transport && it->second->transport->open();
    });
  }
  bool round_trip(std::int64_t id, rpc::bytes request, std::function<void(rpc::bytes, portal::async_error)> completion) {
    if(!registry_.begin_dispatch()) return false;
    trpc::Transport* transport = owner_.borrow_ro().read([&](State const& s) -> trpc::Transport* {
      auto it = s.slots.find(id);
      return it == s.slots.end() ? nullptr : it->second->transport.get();
    });
    if(!transport || !transport->open()) {
      (void)registry_.end_dispatch();
      return false;
    }
    auto submitted =
        transport->async_round_trip(std::move(request), [this, cb = std::move(completion)](rpc::bytes response, portal::async_error error) mutable {
          (void)registry_.end_dispatch();
          cb(std::move(response), std::move(error));
        });
    if(!submitted.accepted) (void)registry_.end_dispatch();
    return submitted.accepted;
  }

#ifdef PAL_SHELL_HAS_OPENSSL
  // Performs full mutual cryptographic Hello -> Ed25519 Sign -> Authenticate
  // handshake over Portal Typed RPC, verifying worker_id and protocol_version.
  bool authenticate_target(std::int64_t target_id, AuthCredentials creds, std::function<void(bool, std::string)> callback) {
    if(!registry_.begin_dispatch()) return false;
    const bool started = owner_.write([&](State& s) -> bool {
      auto it = s.slots.find(target_id);
      if(it == s.slots.end() || !it->second->transport || !it->second->transport->open()) return false;
      auto& slot = *it->second;
      const std::uint64_t expected_gen = slot.generation;
      std::string expected_epoch = slot.epoch;
      auto sub = slot.transport->invoke<auth::Hello>(
          w::limits{},
          [this, target_id, expected_gen, creds = std::move(creds), expected_epoch = std::move(expected_epoch),
           cb = std::move(callback)](portal::async_result<auth::HelloReplyWire> hello_res) mutable {
            if(!bool(hello_res.value)) {
              (void)registry_.end_dispatch();
              if(cb) cb(false, "hello_failed");
              return;
            }
            auto const& h = *hello_res.value;
            if(h.protocol_version != auth::protocol_version) {
              (void)registry_.end_dispatch();
              if(cb) cb(false, "protocol_mismatch");
              return;
            }
            if(!creds.worker_id.empty() && h.worker_id != creds.worker_id) {
              (void)registry_.end_dispatch();
              if(cb) cb(false, "worker_identity_mismatch");
              return;
            }
            if(!expected_epoch.empty() && h.epoch != expected_epoch) {
              (void)registry_.end_dispatch();
              if(cb) cb(false, "runtime_changed");
              return;
            }
            auto msg = auth::canonical_auth_message(h.nonce, h.worker_id, h.epoch, creds.client_id);
            auto sig = msg ? auth::ed25519_sign_hex(creds.private_key, *msg) : std::nullopt;
            if(!sig) {
              (void)registry_.end_dispatch();
              if(cb) cb(false, "sign_failed");
              return;
            }
            const std::string negotiated_epoch = h.epoch;
            const bool sent_auth = owner_.write([&](State& s2) -> bool {
              auto it2 = s2.slots.find(target_id);
              if(it2 == s2.slots.end() || it2->second->generation != expected_gen || !it2->second->transport || !it2->second->transport->open()) {
                return false;
              }
              return it2->second->transport
                  ->invoke<auth::Authenticate>(
                      w::limits{},
                      [this, target_id, expected_gen, negotiated_epoch, cb = std::move(cb)](portal::async_result<auth::AuthReplyWire> auth_res) mutable {
                        bool ok = bool(auth_res.value) && auth_res.value->ok;
                        std::string err;
                        if(ok) {
                          owner_.write([&](State& s3) {
                            auto it3 = s3.slots.find(target_id);
                            if(it3 != s3.slots.end() && it3->second->generation == expected_gen) {
                              it3->second->epoch = negotiated_epoch;
                              it3->second->gate.connected(negotiated_epoch);
                            }
                          });
                        } else if(bool(auth_res.value) && auth_res.value->failure.present) {
                          err = auth_res.value->failure.value.code;
                        } else {
                          err = "auth_failed";
                        }
                        (void)registry_.end_dispatch();
                        if(cb) cb(ok, std::move(err));
                      },
                      auth::AuthWire{creds.client_id, std::move(*sig)})
                  .accepted;
            });
            if(!sent_auth) {
              (void)registry_.end_dispatch();
              if(cb) cb(false, "auth_send_failed");
            }
          },
          auth::HelloWire{auth::protocol_version});
      return sub.accepted;
    });
    if(!started) {
      (void)registry_.end_dispatch();
      return false;
    }
    return true;
  }
#endif

  hub_registry::ResolveReply resolve_alias(std::string alias) const { return registry_.resolve_alias(std::move(alias)); }
  hub_registry::ResolveReply resolve_id(std::int64_t id) const { return registry_.resolve_id(id); }

  std::uint64_t generation(std::int64_t target_id) const noexcept {
    return owner_.borrow_ro().read([&](State const& s) noexcept -> std::uint64_t {
      auto it = s.slots.find(target_id);
      return it == s.slots.end() ? 0 : it->second->generation;
    });
  }

  std::uint64_t absorbed_late_replies(std::int64_t target_id) const noexcept {
    return owner_.borrow_ro().read([&](State const& s) noexcept -> std::uint64_t {
      auto it = s.slots.find(target_id);
      return it == s.slots.end() ? 0 : it->second->absorbed_late_replies;
    });
  }

  std::size_t active_requests(std::int64_t target_id) const noexcept {
    return owner_.borrow_ro().read([&](State const& s) noexcept -> std::size_t {
      auto it = s.slots.find(target_id);
      return it == s.slots.end() ? 0 : it->second->requests.count();
    });
  }

  std::optional<RemoteGate::Status> gate_status(std::int64_t target_id) const {
    return owner_.borrow_ro().read([&](State const& s) -> std::optional<RemoteGate::Status> {
      auto it = s.slots.find(target_id);
      if(it == s.slots.end()) return std::nullopt;
      return it->second->gate.status();
    });
  }

  // Disconnects the active transport for target_id, bumping generation so any
  // late replies on the old link are absorbed, and settling in-flight ops as unknown.
  bool disconnect_target(std::int64_t target_id) {
    std::unique_ptr<trpc::Transport> old_transport;
    const bool found = owner_.write([&](State& s) -> bool {
      auto it = s.slots.find(target_id);
      if(it == s.slots.end()) return false;
      auto& slot = *it->second;
      old_transport = std::move(slot.transport);
      return true;
    });
    if(!found) return false;
    if(old_transport) old_transport->stop_and_join();
    owner_.write([&](State& s) {
      auto it = s.slots.find(target_id);
      if(it != s.slots.end()) ++it->second->generation;
    });
    return true;
  }

  // Reconnects target_id with a fresh transport and epoch, advancing generation
  // and reconciling RemoteGate against the new worker epoch.
  bool reconnect_target(std::int64_t target_id, std::string new_epoch, int new_fd) {
    if(!disconnect_target(target_id)) return false;
    auto fresh = new_fd >= 0 ? std::make_unique<trpc::Transport>(loop_, executor_, new_fd) : nullptr;
    return owner_.write([&](State& s) -> bool {
      auto it = s.slots.find(target_id);
      if(it == s.slots.end()) return false;
      auto& slot = *it->second;
      if(!slot.epoch.empty() && slot.epoch != new_epoch) slot.previous_epoch = slot.epoch;
      slot.epoch = std::move(new_epoch);
      ++slot.generation;
      slot.transport = std::move(fresh);
      if(!slot.epoch.empty()) slot.gate.connected(slot.epoch);
      return true;
    });
  }

  // Explicit cancellation of an in-flight Submit/Control operation:
  // transitions RemoteGate to unknown outcome, frees SlotRequests immediately,
  // invokes the caller callback once with operation_canceled, and absorbs any
  // late wire reply arriving subsequently from the remote worker.
  bool cancel_operation(std::int64_t target_id, std::string op_id) {
    std::function<void(portal::async_result<wire::QueryWire>)> cb;
    const bool cancelled = owner_.write([&](State& s) -> bool {
      auto it = s.slots.find(target_id);
      if(it == s.slots.end()) return false;
      auto& slot = *it->second;
      auto op_it = slot.inflight.find(op_id);
      if(op_it == slot.inflight.end() || op_it->second.settled) return false;
      auto op = std::move(op_it->second);
      slot.inflight.erase(op_it);
      if(op.tracked_gate) (void)slot.gate.failed(op.operation_id, false, op.epoch);
      (void)slot.requests.finish(op.scope_id);
      cb = std::move(op.query_cb);
      return true;
    });
    if(!cancelled) return false;
    (void)registry_.end_dispatch();
    if(cb) { cb(portal::async_result<wire::QueryWire>(portal::async_error_tag, portal::async_error{std::make_error_code(std::errc::operation_canceled)})); }
    return true;
  }

  bool submit(std::int64_t target_id, std::string expected_binding, wire::SubmitWire request,
              std::function<void(portal::async_result<wire::QueryWire>)> callback) {
    if(!registry_.begin_dispatch()) return false;
    if(!registry_.verify_binding(target_id, expected_binding)) {
      (void)registry_.end_dispatch();
      return false;
    }
    const std::string op_id = request.identity.operation;
    const bool sent = owner_.write([&](State& s) -> bool {
      auto it = s.slots.find(target_id);
      if(it == s.slots.end() || !it->second->transport || !it->second->transport->open()) return false;
      auto& slot = *it->second;
      if(!request.identity.epoch.empty() && !slot.epoch.empty() && request.identity.epoch != slot.epoch) return false;
      const auto created = slot.requests.begin(op_id, true);
      if(created.result != SlotRequests::Begin::created) return false;
      const std::uint64_t scope_id = created.id;
      if(slot.requests.admit(scope_id) != SlotRequests::Admission::granted) {
        (void)slot.requests.finish(scope_id);
        return false;
      }
      (void)slot.requests.acknowledge(scope_id);
      RemoteGate::Record rec{};
      rec.operation = op_id;
      rec.kind = RemoteGate::Kind::execution;
      rec.epoch = slot.epoch;
      rec.hold = true;
      const auto claimed = slot.gate.claim(std::move(rec), false);
      if(claimed.error != RemoteGate::Error::none) {
        (void)slot.requests.finish(scope_id);
        return false;
      }
      if(request.identity.epoch.empty()) request.identity.epoch = slot.epoch;
      const std::uint64_t gen = slot.generation;
      InFlightOp op{};
      op.generation = gen;
      op.scope_id = scope_id;
      op.operation_id = op_id;
      op.epoch = slot.epoch;
      op.tracked_gate = true;
      op.query_cb = std::move(callback);
      slot.inflight.emplace(op_id, std::move(op));
      auto sub = slot.transport->invoke<wire::Submit>(
          w::limits{},
          [this, target_id, gen, op_id](portal::async_result<wire::QueryWire> result) mutable {
            finish_query_inflight(target_id, gen, std::move(op_id), std::move(result));
          },
          std::move(request));
      if(!sub.accepted) {
        slot.inflight.erase(op_id);
        (void)slot.gate.failed(op_id, true, slot.epoch);
        (void)slot.requests.finish(scope_id);
        return false;
      }
      return true;
    });
    if(!sent) {
      (void)registry_.end_dispatch();
      return false;
    }
    return true;
  }

  template <class Method, class Request>
  bool send_simple(std::int64_t target_id, Request req, std::function<void(portal::async_result<typename Method::result_type>)> callback) {
    if(!registry_.begin_dispatch()) return false;
    const bool sent = owner_.write([&](State& s) -> bool {
      auto it = s.slots.find(target_id);
      if(it == s.slots.end() || !it->second->transport || !it->second->transport->open()) return false;
      return it->second->transport
          ->invoke<Method>(
              w::limits{},
              [this, cb = std::move(callback)](portal::async_result<typename Method::result_type> result) mutable {
                (void)registry_.end_dispatch();
                if(cb) cb(std::move(result));
              },
              std::move(req))
          .accepted;
    });
    if(!sent) {
      (void)registry_.end_dispatch();
      return false;
    }
    return true;
  }

  bool observe(std::int64_t target_id, std::uint64_t session_id, std::function<void(portal::async_result<wire::ObservationWire>)> callback) {
    std::string ep = owner_.borrow_ro().read([&](State const& s) {
      auto it = s.slots.find(target_id);
      return it == s.slots.end() ? std::string{} : it->second->epoch;
    });
    return send_simple<wire::Observe>(target_id, wire::SessionWire{std::move(ep), session_id}, std::move(callback));
  }

  bool read_session(std::int64_t target_id, std::uint64_t session_id, std::uint32_t wait_ms,
                    std::function<void(portal::async_result<wire::ObservationWire>)> callback) {
    std::string ep = owner_.borrow_ro().read([&](State const& s) {
      auto it = s.slots.find(target_id);
      return it == s.slots.end() ? std::string{} : it->second->epoch;
    });
    return send_simple<wire::ReadSession>(target_id, wire::ReadSessionWire{{std::move(ep), session_id}, wait_ms}, std::move(callback));
  }

  bool query(std::int64_t target_id, std::string op_id, std::function<void(portal::async_result<wire::QueryWire>)> callback) {
    std::string ep = owner_.borrow_ro().read([&](State const& s) {
      auto it = s.slots.find(target_id);
      return it == s.slots.end() ? std::string{} : it->second->epoch;
    });
    return send_simple<wire::Query>(target_id, wire::OperationWire{std::move(ep), std::move(op_id)}, std::move(callback));
  }

  bool read_output(std::int64_t target_id, std::uint64_t output_id, std::uint8_t stream, std::uint64_t offset, std::uint32_t max_bytes,
                   std::function<void(portal::async_result<wire::OutputReadReplyWire>)> callback) {
    std::string ep = owner_.borrow_ro().read([&](State const& s) {
      auto it = s.slots.find(target_id);
      return it == s.slots.end() ? std::string{} : it->second->epoch;
    });
    return send_simple<wire::ReadOutput>(
        target_id, wire::ReadOutputWire{{std::move(ep), w::option<std::uint64_t>{true, output_id}, {}}, stream, offset, max_bytes}, std::move(callback));
  }

  bool release_output(std::int64_t target_id, std::uint64_t output_id, std::function<void(portal::async_result<wire::ReceiptWire>)> callback) {
    std::string ep = owner_.borrow_ro().read([&](State const& s) {
      auto it = s.slots.find(target_id);
      return it == s.slots.end() ? std::string{} : it->second->epoch;
    });
    return send_simple<wire::ReleaseOutput>(target_id, wire::OutputWire{std::move(ep), w::option<std::uint64_t>{true, output_id}, {}}, std::move(callback));
  }

  bool terminate(std::int64_t target_id, std::string op_id, std::uint64_t session_id, std::function<void(portal::async_result<wire::QueryWire>)> callback) {
    std::string ep = owner_.borrow_ro().read([&](State const& s) {
      auto it = s.slots.find(target_id);
      return it == s.slots.end() ? std::string{} : it->second->epoch;
    });
    return send_simple<wire::Terminate>(target_id, wire::SessionControlWire{{ep, std::move(op_id)}, {ep, session_id}}, std::move(callback));
  }

  bool release_session(std::int64_t target_id, std::string op_id, std::uint64_t session_id,
                       std::function<void(portal::async_result<wire::QueryWire>)> callback) {
    std::string ep = owner_.borrow_ro().read([&](State const& s) {
      auto it = s.slots.find(target_id);
      return it == s.slots.end() ? std::string{} : it->second->epoch;
    });
    return send_simple<wire::ReleaseSession>(target_id, wire::SessionControlWire{{ep, std::move(op_id)}, {ep, session_id}}, std::move(callback));
  }

  bool read_events(std::int64_t target_id, std::uint64_t cursor, std::function<void(portal::async_result<wire::EventBatchWire>)> callback) {
    std::string ep = owner_.borrow_ro().read([&](State const& s) {
      auto it = s.slots.find(target_id);
      return it == s.slots.end() ? std::string{} : it->second->epoch;
    });
    return send_simple<wire::ReadEvents>(target_id, wire::EventCursorWire{std::move(ep), cursor}, std::move(callback));
  }

  void close_all() noexcept {
    (void)registry_.begin_close();
    auto slots = owner_.write([](State& s) { return std::exchange(s.slots, {}); });
    for(auto& [id, slot] : slots) {
      if(slot && slot->transport) slot->transport->stop_and_join();
    }
    (void)registry_.finish_close();
  }
};
} // namespace pal::shell::service::hub_sidecar
#endif
