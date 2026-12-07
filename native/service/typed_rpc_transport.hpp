#pragma once
#ifndef _WIN32
#include "native/domain/rpc_pending.hpp"
#include "native/io/local_host_channel.hpp"
#include "portal/rpc/typed_async.h"
#include <cstdint>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <utility>

namespace pal::shell::service::typed_rpc_transport {
namespace channel_io = io::local_host;
namespace recovery = host_recovery;
namespace w = portal::wire;
namespace rpc = portal::typed_rpc;

struct PushRoute {
  void* target = nullptr;
  void (*on_push)(void*, w::bytes) = nullptr;
};

// Unified Portal Typed RPC async Transport built on FF + libuv + Lease + Jacquard.
// Satisfies portal::typed_rpc::make_rpc_invocation / make_direct_rpc_invocation
// and direct_import_backend<Transport, Routes> over any stream socket (Unix/TCP).
class Transport final {
  struct PendingCall {
    std::uint64_t id = 0;
    domain::RpcPendingLifecycle lifecycle;
    std::function<void(rpc::bytes, portal::async_error)> complete;
  };
  struct Inventory {
    std::uint64_t next_id = 1;
    std::map<std::uint64_t, PendingCall> pending;
    bool closed = false;
    int error = 0;
    PushRoute push{};
  };
  Inventory state_;
  lease::access::exclusive_access<Inventory> owner_{lease::access::make_rw(state_)};
  std::unique_ptr<channel_io::Channel> channel_;
  uv_loop_t* loop_ = nullptr;

  static void on_frame_trampoline(void* target, channel_io::Frame frame) { static_cast<Transport*>(target)->handle_frame(std::move(frame)); }
  static void on_closed_trampoline(void* target, int error) noexcept { static_cast<Transport*>(target)->handle_closed(error); }

  void handle_frame(channel_io::Frame frame) {
    if(frame.id == 0) {
      auto push = owner_.borrow_ro().read([](Inventory const& inv) noexcept { return inv.push; });
      if(push.on_push) push.on_push(push.target, std::move(frame.body));
      return;
    }
    auto handler = owner_.write([&](Inventory& inv) -> std::function<void(rpc::bytes, portal::async_error)> {
      auto found = inv.pending.find(frame.id);
      if(found == inv.pending.end()) return {};
      recovery::require(found->second.lifecycle.settle());
      recovery::require(found->second.lifecycle.deliver());
      auto fn = std::move(found->second.complete);
      inv.pending.erase(found);
      return fn;
    });
    if(handler) handler(std::move(frame.body), {});
  }

  void handle_closed(int error) noexcept {
    auto remaining = owner_.write([=](Inventory& inv) {
      inv.closed = true;
      inv.error = error;
      std::vector<std::function<void(rpc::bytes, portal::async_error)>> out;
      out.reserve(inv.pending.size());
      for(auto& [id, call] : inv.pending) {
        recovery::require(call.lifecycle.settle());
        recovery::require(call.lifecycle.deliver());
        out.push_back(std::move(call.complete));
      }
      inv.pending.clear();
      return out;
    });
    for(auto& fn : remaining) {
      if(fn) fn({}, portal::async_error{rpc::make_error_code(rpc::errc::transport_failed)});
    }
  }

  static channel_io::Bytes frame_envelope(std::uint64_t id, w::bytes payload) {
    const std::uint32_t length = static_cast<std::uint32_t>(payload.size() + 8);
    channel_io::Bytes out(payload.size() + 12);
    for(unsigned i = 0; i < 4; ++i) out[i] = static_cast<std::uint8_t>(length >> ((3 - i) * 8));
    for(unsigned i = 0; i < 8; ++i) out[4 + i] = static_cast<std::uint8_t>(id >> ((7 - i) * 8));
    if(!payload.empty()) std::memcpy(out.data() + 12, payload.data(), payload.size());
    return out;
  }

public:
  static constexpr std::size_t max_pending = 128;

  Transport(uv_loop_t* loop, flux_foundry::uv_executor* executor, int fd, PushRoute push = {}) : loop_(loop) {
    owner_.write([=](Inventory& inv) noexcept { inv.push = push; });
    channel_ = std::make_unique<channel_io::Channel>(loop, executor, fd,
                                                     channel_io::ChannelRoute{this, &Transport::on_frame_trampoline, &Transport::on_closed_trampoline});
    if(loop_) {
      (void)uv_run(loop_, UV_RUN_NOWAIT);
      (void)uv_run(loop_, UV_RUN_NOWAIT);
    }
  }
  Transport(Transport const&) = delete;
  Transport& operator=(Transport const&) = delete;
  ~Transport() { stop_and_join(); }

  void stop_and_join() noexcept {
    if(!channel_) return;
    channel_->stop();
    if(loop_) {
      while(!channel_->joined() && uv_loop_alive(loop_)) (void)uv_run(loop_, UV_RUN_ONCE);
    }
    channel_.reset();
  }

  bool open() const noexcept { return channel_ && channel_->open(); }
  std::size_t pending_count() const noexcept {
    return owner_.borrow_ro().read([](Inventory const& inv) noexcept { return inv.pending.size(); });
  }

  template <class Completion> portal::async_submission async_round_trip(rpc::bytes request, Completion completion) noexcept {
    if(!open() || request.empty() || request.size() > domain::LocalResponseFrame::limit - 8) {
      return portal::async_submission::reject(rpc::make_error_code(rpc::errc::transport_failed));
    }
    const auto id = owner_.write([&](Inventory& inv) -> std::uint64_t {
      if(inv.closed || inv.pending.size() >= max_pending) return 0;
      const auto assigned = inv.next_id++;
      PendingCall call;
      call.id = assigned;
      call.complete = [cb = std::move(completion)](rpc::bytes resp, portal::async_error err) mutable noexcept { cb(std::move(resp), std::move(err)); };
      inv.pending.emplace(assigned, std::move(call));
      return assigned;
    });
    if(!id) return portal::async_submission::reject(rpc::make_error_code(rpc::errc::limit_exceeded));
    const int rc = channel_->send(frame_envelope(id, std::move(request)), false);
    if(rc != 0) {
      owner_.write([=](Inventory& inv) noexcept { inv.pending.erase(id); });
      return portal::async_submission::reject(rpc::make_error_code(rpc::errc::transport_failed));
    }
    return portal::async_submission::accept();
  }

  template <class Prepared, class Completion> portal::async_submission async_round_trip_into(Prepared prepared, Completion completion) noexcept {
    if(prepared.error() != rpc::errc::ok) { return portal::async_submission::reject(rpc::make_error_code(prepared.error())); }
    rpc::bytes request(prepared.size());
    w::writer writer(request.data(), request.size());
    const auto status = prepared.write(writer);
    if(status != rpc::errc::ok) { return portal::async_submission::reject(rpc::make_error_code(status)); }
    return async_round_trip(std::move(request), std::move(completion));
  }
};

// Zero-shared_ptr typed RPC invocation helper using Portal's prepared_request + decode_response.
template <class Method, class Callback, class... Args>
portal::async_submission invoke(Transport* transport, w::limits budget, Callback cb, Args&&... args) noexcept {
  using R = typename Method::result_type;
  if(!transport) return portal::async_submission::reject(rpc::make_error_code(rpc::errc::transport_failed));
  rpc::prepared_request<Method> prepared(budget, std::forward<Args>(args)...);
  if(prepared.error() != rpc::errc::ok) return portal::async_submission::reject(rpc::make_error_code(prepared.error()));
  return transport->async_round_trip_into(std::move(prepared), [budget, fn = std::move(cb)](rpc::bytes response, portal::async_error err) mutable noexcept {
    if(err.code || err.exception) {
      fn(portal::async_result<R>(portal::async_error_tag, std::move(err)));
      return;
    }
    auto decoded = rpc::decode_response<Method>(w::view(response), budget);
    if(decoded) {
      if constexpr(std::is_void_v<R>) {
        fn(portal::async_result<void>{});
      } else {
        fn(portal::async_result<R>(std::move(decoded.value)));
      }
    } else {
      fn(portal::async_result<R>(portal::async_error_tag, rpc::make_error_code(decoded.error)));
    }
  });
}
} // namespace pal::shell::service::typed_rpc_transport
#endif
