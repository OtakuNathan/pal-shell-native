#pragma once
#ifndef _WIN32
#include "native/service/host_recovery.hpp"
#include "native/service/hub_sidecar.hpp"
#include "native/service/standalone_worker.hpp"
#include <limits>

namespace pal::shell::service::portal_endpoint {
using Bytes = portal::typed_rpc::bytes;
using Id = std::uint64_t;
struct Completion { Id id; Bytes payload; std::string error; std::string epoch; bool boundary = false; };

// Detached ABI results only. The socket, authentication, native request IDs,
// pending completions and physical close are owned by FF/Lease in this DSO.
class Peer : public host_recovery::Service {
  struct Pending { Id scope; bool abandoned = false, completed = false; std::optional<Completion> result; };
  struct State { Id next = 1; std::map<Id, Pending> pending; };
  State state_;
  lease::access::exclusive_access<State> results_{lease::access::make_rw(state_)};
  std::unique_ptr<hub_sidecar::Sidecar> hub_;
  Id reserve() {
    if(!results_.borrow_ro().read([](State const& s) { return s.pending.size() < 32 && s.next < std::numeric_limits<Id>::max(); })) return 0;
    // Reuse the generated HostRecovery InFlight/Draining/Join relation. FF
    // cancellation retires only this presentation; the accepted transport call
    // supplies feedback before its physical scope can be reclaimed.
    auto started = Service::start({}, "portal-rpc", false, 1);
    if(started.code) return 0;
    (void)Service::drive();
    auto claimed = Service::claim(started.ticket);
    if(claimed.code) { (void)Service::abandon(started.ticket); return 0; }
    try {
      return results_.write([&](State& s) {
        const auto id = s.next++;
        s.pending.emplace(id, Pending{started.ticket});
        return id;
      });
    } catch(...) {
      (void)Service::cancel(started.ticket);
      (void)Service::feedback(started.ticket, 1, static_cast<unsigned>(host_recovery::Outcome::unavailable));
      (void)Service::drive();
      (void)Service::retire(started.ticket);
      throw;
    }
  }
  void complete(Completion value) {
    const auto scope = results_.write([&](State& s) -> Id {
      auto found = s.pending.find(value.id);
      if(found == s.pending.end() || found->second.completed) return 0;
      found->second.completed = true;
      if(!found->second.abandoned) found->second.result = std::move(value);
      return found->second.scope;
    });
    if(scope) (void)Service::feedback(scope, 1, static_cast<unsigned>(host_recovery::Outcome::success));
  }
public:
  Peer(int fd, std::string epoch) : Service(1) {
    if(status()) return;
    hub_ = std::make_unique<hub_sidecar::Sidecar>(owner_loop(), owner_executor());
    if(hub_->register_target({1, "worker", "worker", "", "endpoint", false}, std::move(epoch), fd) != 0 || !hub_->freeze()) hub_.reset();
  }
  ~Peer() { (void)close_endpoint(); }
  int backend_fd() noexcept { return owner_loop() ? uv_backend_fd(owner_loop()) : -1; }
  bool connected() const { return owner_thread() && hub_ && hub_->connected(1); }
  Id authenticate(std::string worker, std::string client, std::string private_key) {
    if(!owner_thread() || !hub_) return 0;
    hub_sidecar::AuthCredentials credentials{std::move(worker), std::move(client), {}};
    if(!contract::auth_wire::from_hex(private_key, credentials.private_key.data(), credentials.private_key.size())) return 0;
    const auto id = reserve();
    if(!id) return 0;
    const bool accepted = hub_->authenticate_target(1, std::move(credentials), [this, id](bool ok, std::string error) {
      complete({id, {}, ok ? std::string{} : std::move(error), hub_->epoch(1)});
    });
    if(!accepted) complete({id, {}, "authentication_unavailable", {}});
    return id;
  }
  Id submit(Bytes request) {
    if(!owner_thread() || !hub_) return 0;
    const auto id = reserve();
    if(!id) return 0;
    const bool accepted = hub_->round_trip(1, std::move(request), [this, id](Bytes payload, portal::async_error error) {
      complete({id, std::move(payload), error.code || error.exception ? "transport_lost" : "", hub_->epoch(1)});
    });
    if(!accepted) complete({id, {}, connected() ? "transport_capacity" : "transport_lost", {}});
    return id;
  }
  // Query the separate ordinary and file/helper authorities. Both calls are
  // read-only; an unknown lookup never causes submission or mutation replay.
  Id lookup_owners(Bytes request, Bytes boundary_request) {
    if(!owner_thread() || !hub_) return 0;
    const auto id = reserve();
    if(!id) return 0;
    const bool accepted = hub_->round_trip(1, std::move(request),
      [this, id, other = std::move(boundary_request)](Bytes payload, portal::async_error error) mutable {
        auto query = portal::typed_rpc::decode_response<contract::wire_projection::Query>(portal::wire::view(payload), portal::wire::limits{});
        if(!error.code && !error.exception && query && query.value.failure.present && query.value.failure.value.code == "execution_unknown") {
          const bool read = hub_->round_trip(1, std::move(other), [this, id](Bytes reply, portal::async_error failure) {
            complete({id, std::move(reply), failure.code || failure.exception ? "transport_lost" : "", hub_->epoch(1), true});
          });
          if(!read) complete({id, {}, "transport_capacity", {}});
        } else complete({id, std::move(payload), error.code || error.exception ? "transport_lost" : "", hub_->epoch(1)});
      });
    if(!accepted) complete({id, {}, connected() ? "transport_capacity" : "transport_lost", {}});
    return id;
  }
  bool cancel_request(Id id) {
    if(!owner_thread()) return false;
    auto scope = results_.write([&](State& s) -> Id {
      auto found = s.pending.find(id);
      if(found == s.pending.end()) return 0;
      found->second.abandoned = true;
      found->second.result.reset();
      return found->second.scope;
    });
    return scope && Service::cancel(scope) == 0;
  }
  std::vector<Completion> drain() {
    if(!owner_thread()) return {};
    auto candidates = results_.borrow_ro().read([](State const& s) {
      std::vector<std::pair<Id, Id>> out;
      for(auto const& [id, call] : s.pending) if(call.completed) out.emplace_back(id, call.scope);
      return out;
    });
    std::vector<Completion> out;
    for(auto [id, scope] : candidates) {
      if(Service::inspect(scope).stage != host_recovery::Stage::joined || Service::retire(scope) != 0) continue;
      auto result = results_.write([&](State& s) {
        auto node = s.pending.extract(id);
        return std::move(node.mapped().result);
      });
      if(result) out.push_back(std::move(*result));
    }
    return out;
  }
  int close_endpoint() {
    if(!owner_thread()) return 10;
    if(hub_) { hub_->close_all(); hub_.reset(); }
    while(Service::pending() && owner_loop() && uv_loop_alive(owner_loop())) (void)Service::drive();
    return shutdown();
  }
};

class Server : public host_recovery::Service {
  struct State { std::vector<standalone_worker::BoundaryRequest> requests; };
  State state_;
  lease::access::exclusive_access<State> requests_{lease::access::make_rw(state_)};
  std::unique_ptr<standalone_worker::Worker> worker_;
  static void boundary(void* target, standalone_worker::BoundaryRequest value) {
    auto* self = static_cast<Server*>(target);
    self->requests_.write([&](State& s) { s.requests.push_back(std::move(value)); });
  }
public:
  Server(std::string epoch, std::string snapshot_key, std::string output_dir, std::string worker,
         std::string client, std::string public_key, unsigned output_limit, unsigned retained_limit, unsigned operation_limit)
      : Service(1) {
    if(status()) return;
    std::array<std::uint8_t, 32> public_bytes{};
    if(!contract::auth_wire::from_hex(public_key, public_bytes.data(), public_bytes.size())) return;
    standalone_worker::AuthPolicy policy{true, std::move(worker), {{std::move(client), public_bytes}}};
    worker_ = std::make_unique<standalone_worker::Worker>(owner_loop(), owner_executor(), -1, std::move(epoch),
      std::move(snapshot_key), std::move(output_dir), output_limit, retained_limit, operation_limit, std::move(policy), false);
    worker_->set_boundary({this, &Server::boundary});
  }
  ~Server() { (void)close_endpoint(); }
  int backend_fd() noexcept { return owner_loop() ? uv_backend_fd(owner_loop()) : -1; }
  bool ready() const { return owner_thread() && worker_ && worker_->engine_ready(); }
  bool accept(int fd) { return ready() && worker_->attach(fd); }
  bool feedback(Id id, std::string payload) { return owner_thread() && worker_ && worker_->boundary_reply(id, std::move(payload)); }
  std::vector<standalone_worker::BoundaryRequest> drain() {
    if(!owner_thread()) return {};
    return requests_.write([](State& s) { return std::exchange(s.requests, {}); });
  }
  bool set_draining(bool value) { return owner_thread() && worker_ && worker_->set_draining(value); }
  void set_stdin_supported(bool supported) { if(owner_thread() && worker_) worker_->set_stdin_supported(supported); }
  void set_shell(std::string shell) { if(owner_thread() && worker_) worker_->set_shell(std::move(shell)); }
  std::array<std::uint64_t, 4> counts() const { return owner_thread() && worker_ ? worker_->counts() : std::array<std::uint64_t, 4>{}; }
  standalone_worker::OutputInspection inspect_output(std::string token) const { return owner_thread() && worker_ ? worker_->inspect_output(token) : standalone_worker::OutputInspection{}; }
  common_worker::IndexReply index(unsigned action, std::string operation, Id generation, std::string first, std::string second, bool flag) {
    return owner_thread() && worker_ ? worker_->index(action, std::move(operation), generation, std::move(first), std::move(second), flag) : common_worker::IndexReply{false};
  }
  common_worker::IndexReply helper_quota(unsigned action, std::string operation) {
    return owner_thread() && worker_ ? worker_->helper_quota(action, std::move(operation)) : common_worker::IndexReply{false};
  }
  int close_endpoint() {
    if(!owner_thread()) return 10;
    if(worker_) { worker_->stop_and_join(); worker_.reset(); }
    return shutdown();
  }
};
}
#endif
