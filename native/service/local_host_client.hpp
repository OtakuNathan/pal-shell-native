#pragma once
#include "local_wire_generated.h"
#include "native/domain/local_host_client.hpp"
#include "native/io/local_host_channel.hpp"
#include "native/service/host_recovery.hpp"
#include <cstdint>
#include <deque>
#include <filesystem>
#include <memory>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace pal::shell::service::local_host_client {
namespace recovery = host_recovery;
namespace channel_io = io::local_host;
namespace w = portal::wire;
namespace rpc = portal::typed_rpc;

struct ReceivedEvent {
  bool rejection = false;
  std::uint64_t request_id = 0;
  std::string error;
  LocalEvent event{};
};

struct DrainReply {
  int code = 0;
  bool lost = false;
  std::string lost_error;
  std::vector<ReceivedEvent> events;
};

struct SubmitReply {
  int code = 0;
  std::string diagnostic;
};

inline bool path_within_root(std::filesystem::path root, std::string raw) noexcept {
  if(raw.empty()) return true;
  std::error_code ec;
  auto candidate = std::filesystem::weakly_canonical(std::filesystem::path(raw), ec);
  if(ec || root.empty()) return false;
  auto rit = root.begin();
  auto cit = candidate.begin();
  for(; rit != root.end(); ++rit, ++cit) {
    if(cit == candidate.end() || *rit != *cit) return false;
  }
  return true;
}

inline w::limits wire_limits() noexcept {
  w::limits l{};
  l.max_frame_bytes = domain::LocalResponseFrame::limit;
  return l;
}

class Service : public recovery::Service {
  struct Inventory {
    domain::LocalHostClientState lifecycle;
    std::uint64_t first = 0;
    std::uint64_t end = 0;
    std::filesystem::path root;
    std::set<std::uint64_t> inflight;
    std::set<std::uint64_t> awaiting;
    std::deque<ReceivedEvent> ready;
    bool lost_notified = false;
    bool lost = false;
    std::string lost_error;
  };
  Inventory state_;
  lease::access::exclusive_access<Inventory> owner_{lease::access::make_rw(state_)};
  std::unique_ptr<channel_io::Channel> channel_;
  int init_error_ = 0;

  static void on_frame_trampoline(void* target, channel_io::Frame frame) { static_cast<Service*>(target)->handle_frame(std::move(frame)); }
  static void on_closed_trampoline(void* target, int error) noexcept { static_cast<Service*>(target)->handle_closed(error); }

  void fail_protocol(std::string reason) noexcept {
    owner_.write([&](Inventory& inv) noexcept {
      if(inv.lost_error.empty()) inv.lost_error = std::move(reason);
      if(inv.lifecycle.open()) {
        recovery::require(inv.lifecycle.transport_lost());
        inv.inflight.clear();
        inv.awaiting.clear();
        inv.lost = true;
      }
    });
    if(channel_) channel_->stop();
  }

  void handle_closed(int error) noexcept {
    owner_.write([=](Inventory& inv) noexcept {
      if(inv.lifecycle.open()) {
        recovery::require(inv.lifecycle.transport_lost());
        inv.inflight.clear();
        inv.awaiting.clear();
        inv.lost = true;
        if(inv.lost_error.empty()) inv.lost_error = error ? uv_strerror(error) : "local engine connection closed";
      } else if(inv.lifecycle.state() == domain::LocalHostClientState::State::Closing) {
        recovery::require(inv.lifecycle.join(true));
      }
    });
  }

  void handle_frame(channel_io::Frame frame) {
    const auto open = owner_.borrow_ro().read([](Inventory const& inv) noexcept { return inv.lifecycle.open(); });
    if(!open) return;
    const auto limits = wire_limits();
    const w::view payload(frame.body.data(), frame.body.size());
    if(frame.id != 0) {
      auto decoded = rpc::decode_response<LocalRpcSubmit>(payload, limits);
      if(!decoded) {
        fail_protocol("local engine response rejected by Typed RPC");
        return;
      }
      const std::uint64_t number = frame.id - 1;
      const bool ok = owner_.write([&](Inventory& inv) {
        if(!inv.lifecycle.open() || !inv.awaiting.contains(number)) return false;
        inv.awaiting.erase(number);
        if(!decoded.value.empty()) {
          recovery::require(inv.lifecycle.rejected());
          inv.inflight.erase(number);
          ReceivedEvent item;
          item.rejection = true;
          item.request_id = number;
          item.error = std::move(decoded.value);
          inv.ready.push_back(std::move(item));
        } else {
          recovery::require(inv.lifecycle.admitted());
        }
        return true;
      });
      if(!ok) fail_protocol("unexpected local engine admission");
      return;
    }
    auto decoded = w::decode<w::record<LocalEvent>>(payload, limits);
    if(!decoded) {
      fail_protocol("invalid local engine event");
      return;
    }
    LocalEvent ev = std::move(decoded.value);
    const auto bounds = owner_.borrow_ro().read([](Inventory const& inv) { return std::tuple{inv.first, inv.end, inv.root}; });
    const auto [first, end, root] = bounds;
    if((ev.session && !(first <= ev.session && ev.session < end)) || (ev.output && !(first <= ev.output && ev.output < end))) {
      fail_protocol("event does not belong to the active local engine");
      return;
    }
    if(!path_within_root(root, ev.stdout_path) || !path_within_root(root, ev.stderr_path)) {
      fail_protocol("local engine output escapes its private directory");
      return;
    }
    const bool accepted = owner_.write([&](Inventory& inv) {
      if(!inv.lifecycle.open()) return false;
      if(ev.request && !inv.inflight.contains(ev.request)) return false;
      if(ev.request) {
        inv.inflight.erase(ev.request);
        recovery::require(inv.lifecycle.event_settled());
      }
      ReceivedEvent item;
      item.rejection = false;
      item.request_id = ev.request;
      item.event = std::move(ev);
      inv.ready.push_back(std::move(item));
      return true;
    });
    if(!accepted) fail_protocol("event does not belong to the active local engine");
  }

  void drain_channel_join() noexcept {
    if(!channel_) return;
    channel_->stop();
    auto* loop = owner_loop();
    if(loop) {
      while(!channel_->joined() && uv_loop_alive(loop)) (void)uv_run(loop, UV_RUN_ONCE);
    }
    channel_.reset();
    owner_.write([](Inventory& inv) noexcept {
      if(inv.lifecycle.state() == domain::LocalHostClientState::State::Closing) recovery::require(inv.lifecycle.join(true));
    });
  }

public:
  Service(int fd, std::uint64_t first, std::uint64_t end, std::string output_dir) : recovery::Service(1000) {
    if(status() != 0) {
      init_error_ = status();
      return;
    }
    std::error_code ec;
    auto resolved = std::filesystem::weakly_canonical(std::filesystem::path(output_dir), ec);
    if(ec || resolved.empty()) {
      init_error_ = UV_EINVAL;
      return;
    }
    owner_.write([&](Inventory& inv) {
      inv.first = first;
      inv.end = end;
      inv.root = std::move(resolved);
    });
    channel_ = std::make_unique<channel_io::Channel>(owner_loop(), owner_executor(), fd,
                                                     channel_io::ChannelRoute{this, &Service::on_frame_trampoline, &Service::on_closed_trampoline});
    // First pass executes FF via(executor) -> Awaitable::submit() -> uv_poll_start();
    // second pass flushes libuv's watcher_queue into uv_backend_fd (epoll_ctl ADD).
    (void)drive();
    (void)drive();
    if(channel_->joined()) init_error_ = channel_->error() ? channel_->error() : UV_EIO;
  }

  Service(Service const&) = delete;
  Service& operator=(Service const&) = delete;

  ~Service() {
    if(owner_thread()) {
      (void)close_transport();
    } else if(channel_) {
      recovery::require(channel_->joined());
      channel_.reset();
    }
  }

  int transport_status() const noexcept { return init_error_; }
  int backend_fd() noexcept { return owner_loop() ? uv_backend_fd(owner_loop()) : -1; }
  int drive() {
    const int first = recovery::Service::drive();
    if(first != 0) return first;
    // Second nonblocking pass flushes libuv watcher_queue changes into epoll_fd.
    return recovery::Service::drive();
  }

  SubmitReply submit(LocalCommand command, bool cleanup) {
    if(!owner_thread()) return {1, "local host transport used from foreign thread"};
    if(init_error_) return {2, "local engine is unavailable"};
    const auto request_id = command.request;
    if(!request_id) return {3, "local engine request id must be positive"};
    const auto open_check = owner_.borrow_ro().read([=](Inventory const& inv) noexcept {
      if(!inv.lifecycle.open()) return 2;
      if(inv.inflight.contains(request_id) || inv.awaiting.contains(request_id)) return 3;
      if(!cleanup && std::max(inv.inflight.size(), inv.awaiting.size()) >= domain::LocalHostClientState::default_limit) return 4;
      return 0;
    });
    if(open_check == 2) return {2, "local engine is unavailable"};
    if(open_check == 3) return {3, "duplicate local engine request id"};
    if(open_check == 4) return {4, "local engine request capacity exceeded"};

    w::bytes body;
    const auto enc = rpc::encode_request<LocalRpcSubmit>(body, wire_limits(), command);
    if(enc != rpc::errc::ok || body.empty() || body.size() > domain::LocalResponseFrame::limit - 8) {
      return {5, "local engine frame exceeds its wire contract"};
    }
    const std::uint64_t wire_id = request_id + 1;
    const std::uint32_t frame_len = static_cast<std::uint32_t>(body.size() + 8);
    channel_io::Bytes frame;
    frame.reserve(body.size() + 12);
    for(unsigned i = 0; i < 4; ++i) frame.push_back(static_cast<std::uint8_t>(frame_len >> ((3 - i) * 8)));
    for(unsigned i = 0; i < 8; ++i) frame.push_back(static_cast<std::uint8_t>(wire_id >> ((7 - i) * 8)));
    frame.insert(frame.end(), body.begin(), body.end());

    const bool admitted = owner_.write([=](Inventory& inv) {
      if(!inv.lifecycle.submit(cleanup)) return false;
      inv.inflight.insert(request_id);
      inv.awaiting.insert(request_id);
      return true;
    });
    if(!admitted) return {4, "local engine request capacity exceeded"};

    const int send_code = channel_ ? channel_->send(std::move(frame), cleanup) : UV_ECANCELED;
    if(send_code != 0) {
      owner_.write([=](Inventory& inv) noexcept {
        if(inv.awaiting.erase(request_id)) {
          (void)inv.lifecycle.rejected();
          inv.inflight.erase(request_id);
        }
      });
      if(send_code == UV_ENOBUFS) return {4, "local engine request capacity exceeded"};
      fail_protocol(uv_strerror(send_code));
      return {2, "local engine is unavailable"};
    }
    return {0, {}};
  }

  DrainReply drain() {
    if(!owner_thread()) return {1, false, {}, {}};
    return owner_.write([](Inventory& inv) {
      DrainReply reply;
      reply.code = 0;
      reply.events.reserve(inv.ready.size());
      while(!inv.ready.empty()) {
        reply.events.push_back(std::move(inv.ready.front()));
        inv.ready.pop_front();
      }
      if(inv.lost && !inv.lost_notified) {
        inv.lost_notified = true;
        reply.lost = true;
        reply.lost_error = inv.lost_error;
      }
      return reply;
    });
  }

  std::size_t inflight_count() const noexcept {
    if(!owner_thread()) return 0;
    return owner_.borrow_ro().read([](Inventory const& inv) noexcept { return inv.inflight.size(); });
  }

  std::size_t awaiting_count() const noexcept {
    if(!owner_thread()) return 0;
    return owner_.borrow_ro().read([](Inventory const& inv) noexcept { return inv.awaiting.size(); });
  }

  bool is_open() const noexcept {
    if(!owner_thread()) return false;
    return owner_.borrow_ro().read([](Inventory const& inv) noexcept { return inv.lifecycle.open(); });
  }

  int close_transport() noexcept {
    if(!owner_thread()) return 1;
    owner_.write([](Inventory& inv) noexcept {
      if(inv.lifecycle.open() || inv.lifecycle.state() == domain::LocalHostClientState::State::Lost) {
        recovery::require(inv.lifecycle.close());
        inv.inflight.clear();
        inv.awaiting.clear();
      }
    });
    drain_channel_join();
    (void)close();
    (void)shutdown();
    return 0;
  }
};
} // namespace pal::shell::service::local_host_client
