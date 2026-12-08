#pragma once
#ifndef _WIN32
#include "native/service/standalone/types.hpp"
#include <cstdint>
#include <lease/lease.hpp>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace pal::shell::service::standalone_worker {

struct ReadWaitCallbacks {
  void* target = nullptr;
  void (*on_registered)(void*) noexcept = nullptr;
  void (*on_finished)(void*, std::uint64_t) noexcept = nullptr;
};

// Manages parked long-poll Query/ReadEvents/Auth-timeout waits backed by FF
// host_recovery awaitables with a dedicated Lease root.
class ReadWaiter final {
  struct WaitState {
    std::map<std::uint64_t, ReadWait> reads;
  };

  uv_loop_t* loop_ = nullptr;
  ReadWaitCallbacks callbacks_{};
  WaitState state_;
  lease::access::exclusive_access<WaitState> owner_{lease::access::make_rw(state_)};
  recovery::Route route_{this,
                         [](void* target, std::uint64_t id, recovery::Handle endpoint) noexcept {
                           auto* self = static_cast<ReadWaiter*>(target);
                           const bool retained = self->owner_.write([&](WaitState& s) {
                             auto found = s.reads.find(id);
                             if(found == s.reads.end()) return false;
                             found->second.endpoint = endpoint;
                             return true;
                           });
                           if(!retained) endpoint.notify();
                           if(self->callbacks_.on_registered) self->callbacks_.on_registered(self->callbacks_.target);
                         },
                         [](void* target, std::uint64_t id, recovery::Outcome, unsigned) noexcept {
                           auto* self = static_cast<ReadWaiter*>(target);
                           if(self->callbacks_.on_finished) self->callbacks_.on_finished(self->callbacks_.target, id);
                         }};
  lease::access::exclusive_access<recovery::Route> route_owner_{lease::access::make_rw(route_)};
  std::optional<recovery::Blueprint> plan_;

public:
  ReadWaiter(uv_loop_t* loop, flux_foundry::uv_executor* executor, ReadWaitCallbacks cb) : loop_(loop), callbacks_(cb) {
    plan_.emplace(recovery::blueprint(executor));
  }
  ReadWaiter(ReadWaiter const&) = delete;
  ReadWaiter& operator=(ReadWaiter const&) = delete;

  bool park(channel_io::Frame frame, std::string operation, std::uint64_t cursor, bool events, unsigned deadline, std::uint64_t auth_peer = 0) {
    auto control = cancellation::make();
    if(!control || !plan_) return false;
    const auto id = frame.id;
    owner_.write([&](WaitState& s) { s.reads.emplace(id, ReadWait{std::move(frame), std::move(operation), cursor, events, {}, control, auth_peer}); });
    auto state = std::make_unique<recovery::State>(recovery::State{recovery::Phase{}, 0, 1, 1, true, false, false, recovery::Outcome::success, deadline});
    recovery::Job job(loop_, id, route_owner_.borrow_ro(), std::move(state));
    recovery::Receiver receiver{route_owner_.borrow_ro(), id, control};
    using View = decltype(ff::runner_impl::borrow_blueprint(*plan_));
    ff::flow_runner<recovery::Blueprint, recovery::Receiver, cancellation::Control, View> runner(ff::runner_impl::borrow_blueprint(*plan_), control, receiver);
    if(!runner(std::move(job))) receiver.emplace(recovery::Result(ff::error_tag, domain::FlowFailure{ff::flow_error_code::awaitable_create_failed}));
    return true;
  }

  std::optional<ReadWait> take(std::uint64_t id) {
    return owner_.write([&](WaitState& s) -> std::optional<ReadWait> {
      auto found = s.reads.find(id);
      if(found == s.reads.end()) return std::nullopt;
      auto wait = std::move(found->second);
      s.reads.erase(found);
      return wait;
    });
  }

  template <class ShouldWake> void wake_if(ShouldWake&& should_wake) {
    auto endpoints = owner_.borrow_ro().read([&](WaitState const& s) {
      std::vector<recovery::Handle> out;
      for(auto const& [id, read] : s.reads) {
        if(read.endpoint && should_wake(id, read)) out.push_back(read.endpoint);
      }
      return out;
    });
    for(auto& endpoint : endpoints) endpoint.notify();
  }

  void cancel_all() {
    auto controls = owner_.borrow_ro().read([](WaitState const& s) {
      std::vector<cancellation::Control> out;
      for(auto const& [id, read] : s.reads) out.push_back(read.control);
      return out;
    });
    for(auto& control : controls) control->cancel();
  }

  bool has_auth_peer(std::uint64_t peer_id) const noexcept {
    return owner_.borrow_ro().read([=](WaitState const& s) noexcept {
      for(auto const& [id, read] : s.reads)
        if(read.auth_peer == peer_id) return true;
      return false;
    });
  }

  bool empty() const noexcept {
    return owner_.borrow_ro().read([](WaitState const& s) noexcept { return s.reads.empty(); });
  }
};
} // namespace pal::shell::service::standalone_worker
#endif
