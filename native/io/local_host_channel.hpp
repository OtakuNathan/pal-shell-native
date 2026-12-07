#pragma once
#include "native/domain/local_frame.hpp"
#include "native/domain/local_host_channel.hpp"
#include "native/service/host_recovery.hpp"
#include <array>
#include <cerrno>
#include <deque>
#include <fcntl.h>
#include <sys/socket.h>
#include <unistd.h>
#include <vector>

namespace pal::shell::io::local_host {
namespace ff = flux_foundry;
namespace recovery = service::host_recovery;
using Bytes = std::vector<std::uint8_t>;
struct Frame {
  std::uint64_t id;
  Bytes body;
};
struct ChannelRoute {
  // Mandatory ABI route only. FF and uv_close join before its owner retires.
  void* target;
  void (*frame)(void*, Frame);
  void (*closed)(void*, int) noexcept;
};
class Channel;
struct State {
  struct Write {
    Bytes bytes;
    std::size_t sent = 0;
    bool cleanup = false;
  };
  int fd = -1;
  uv_loop_t* loop = nullptr;
  Channel* route = nullptr;
  domain::LocalHostChannelLifecycle lifecycle;
  domain::LocalResponseFrame frame;
  std::array<std::uint8_t, 4> header{};
  std::size_t used = 0, body_used = 0, queued = 0, cleanup_queued = 0;
  Bytes body;
  std::deque<Write> writes;
  int error = 0;
  ~State() {
    if(fd >= 0) ::close(fd);
  }
};
struct Job {
  std::unique_ptr<State> owner;
  lease::access::exclusive_access<State> access;
  explicit Job(std::unique_ptr<State> value) : owner(std::move(value)), access(lease::access::make_rw(*owner)) {}
  Job(Job&&) noexcept = default;
};
using Result = ff::result_t<Job, domain::FlowFailure>;
class Awaitable;
class Handle {
  Awaitable* value_ = nullptr;

public:
  Handle() = default;
  explicit Handle(Awaitable*) noexcept;
  Handle(Handle const& other) noexcept;
  Handle(Handle&& other) noexcept : value_(std::exchange(other.value_, nullptr)) {}
  Handle& operator=(Handle other) noexcept {
    std::swap(value_, other.value_);
    return *this;
  }
  ~Handle();
  explicit operator bool() const noexcept { return value_ != nullptr; }
  int send(Bytes, bool);
};
class Awaitable final : public ff::awaitable_base<Awaitable, Job, domain::FlowFailure> {
  using Base = ff::awaitable_base<Awaitable, Job, domain::FlowFailure>;
  friend class Handle;
  Job job_;
  uv_poll_t poll_{};
  void fail(int error) noexcept {
    const bool close = job_.access.write([=](State& state) noexcept {
      if(!state.lifecycle.open()) return false;
      recovery::require(state.lifecycle.fail());
      state.error = error;
      (void)::shutdown(state.fd, SHUT_RDWR);
      return true;
    });
    if(!close) return;
    uv_poll_stop(&poll_);
    uv_close(reinterpret_cast<uv_handle_t*>(&poll_), [](uv_handle_t* handle) noexcept {
      auto* self = static_cast<Awaitable*>(handle->data);
      self->job_.access.write([](State& state) noexcept {
        if(state.fd >= 0) ::close(std::exchange(state.fd, -1));
        recovery::require(state.lifecycle.handle_closed());
      });
      self->resume(Result(ff::value_tag, std::move(self->job_)));
      self->release(); // The actual uv_close callback owns this reference.
    });
  }

public:
  using async_result_type = Result;
  static constexpr bool support_cancel = true;
  explicit Awaitable(Result&& input) noexcept : job_(std::move(input).value()) {}
  bool available() const noexcept { return true; }
  int submit() noexcept;
  void cancel() noexcept { fail(UV_ECANCELED); }
  int send(Bytes bytes, bool cleanup) {
    const auto code = job_.access.write([&](State& state) -> int {
      if(!state.lifecycle.open()) return UV_ECANCELED;
      constexpr std::size_t normal_limit = 8 * 1024 * 1024, cleanup_limit = 64 * 1024;
      auto& used = cleanup ? state.cleanup_queued : state.queued;
      if(bytes.size() > (cleanup ? cleanup_limit : normal_limit) - used || state.writes.size() == 256) return UV_ENOBUFS;
      const auto size = bytes.size();
      state.writes.push_back({std::move(bytes), 0, cleanup});
      used += size;
      return 0;
    });
    if(!code) progress();
    return code;
  }
  void progress() noexcept;
  struct Delegate : Base::access_delegate {
    Awaitable* operation;
    void provide_cancel_handler(ff::detail::flow_async_cancel_handler_t* handler, ff::detail::flow_async_notify_handler_dropped_t* dropped,
                                ff::detail::flow_async_cancel_param_t* parameter) noexcept {
      operation->retain();
      *parameter = operation;
      *handler = [](void* value, ff::cancel_kind) noexcept { static_cast<Awaitable*>(value)->cancel(); };
      *dropped = [](void* value) noexcept { static_cast<Awaitable*>(value)->release(); };
    }
  };
  using access_delegate = Delegate;
  Delegate delegate() noexcept { return {Base::delegate(), this}; }
};
inline Handle::Handle(Awaitable* value) noexcept : value_(value) {
  if(value_) value_->retain();
}
inline Handle::Handle(Handle const& other) noexcept : Handle(other.value_) {}
inline Handle::~Handle() {
  if(value_) value_->release();
}
inline int Handle::send(Bytes bytes, bool cleanup) { return value_->send(std::move(bytes), cleanup); }
inline auto blueprint(ff::uv_executor* executor) {
  return ff::make_blueprint<Job, domain::FlowFailure>() | ff::via(executor) | ff::await<Awaitable>(executor) | ff::end();
}
class Channel final {
  struct Inventory {
    Handle endpoint;
    domain::LocalHostChannelLifecycle lifecycle;
    int error = 0;
  };
  Inventory root_;
  lease::access::exclusive_access<Inventory> owner_{lease::access::make_rw(root_)};
  ChannelRoute route_;
  std::optional<decltype(blueprint(nullptr))> plan_;
  recovery::cancellation::Control control_ = recovery::cancellation::make();
  struct Receiver {
    using value_type = Result;
    Channel* route;
    void emplace(Result&& result) noexcept {
      const auto error = result.has_value() ? result.value().access.borrow_ro().read([](State const& state) noexcept { return state.error; }) : UV_EIO;
      route->owner_.write([=](Inventory& root) noexcept {
        root.endpoint = {};
        if(root.lifecycle.open()) recovery::require(root.lifecycle.fail());
        if(root.lifecycle.state() == domain::LocalHostChannelLifecycle::State::Closing) recovery::require(root.lifecycle.handle_closed());
        else if(root.lifecycle.state() == domain::LocalHostChannelLifecycle::State::Opening) recovery::require(root.lifecycle.fail());
        root.error = error;
      });
      route->route_.closed(route->route_.target, error);
    }
  };

public:
  Channel(uv_loop_t* loop, ff::uv_executor* executor, int source, ChannelRoute route) : route_(route) {
    auto state = std::unique_ptr<State>(new(std::nothrow) State{});
    if(!state || !control_ || !loop || !executor) {
      owner_.write([](Inventory& root) noexcept {
        recovery::require(root.lifecycle.fail());
        root.error = UV_ENOMEM;
      });
      return;
    }
    state->loop = loop;
    state->route = this;
    state->fd = ::dup(source);
    if(state->fd < 0 || ::fcntl(state->fd, F_SETFL, ::fcntl(state->fd, F_GETFL) | O_NONBLOCK) < 0) {
      const auto err = uv_translate_sys_error(errno);
      owner_.write([=](Inventory& root) noexcept {
        recovery::require(root.lifecycle.fail());
        root.error = err;
      });
      return;
    }
    plan_.emplace(blueprint(executor));
    using Plan = std::remove_reference_t<decltype(*plan_)>;
    using View = decltype(ff::runner_impl::borrow_blueprint(*plan_));
    ff::flow_runner<Plan, Receiver, recovery::cancellation::Control, View> runner(ff::runner_impl::borrow_blueprint(*plan_), control_, Receiver{this});
    if(!runner(Job(std::move(state)))) Receiver{this}.emplace(Result(ff::error_tag, domain::FlowFailure{ff::flow_error_code::awaitable_create_failed}));
  }
  ~Channel() { recovery::require(joined()); }
  void attach(Handle handle) {
    owner_.write([&](Inventory& root) noexcept {
      recovery::require(root.lifecycle.attach());
      root.endpoint = std::move(handle);
    });
  }
  void received(Frame frame) { route_.frame(route_.target, std::move(frame)); }
  int send(Bytes bytes, bool cleanup = false) {
    auto endpoint = owner_.borrow_ro().read([](Inventory const& root) { return root.endpoint; });
    return endpoint ? endpoint.send(std::move(bytes), cleanup) : UV_ECANCELED;
  }
  void stop() noexcept {
    if(control_) control_->cancel();
  }
  bool open() const noexcept {
    return owner_.borrow_ro().read([](Inventory const& root) noexcept { return root.lifecycle.open(); });
  }
  bool joined() const noexcept {
    return owner_.borrow_ro().read([](Inventory const& root) noexcept { return root.lifecycle.joined(); });
  }
  int error() const noexcept {
    return owner_.borrow_ro().read([](Inventory const& root) noexcept { return root.error; });
  }
};
inline int Awaitable::submit() noexcept {
  const auto args = job_.access.borrow_ro().read([](State const& state) noexcept { return std::pair{state.loop, state.fd}; });
  const auto code = uv_poll_init_socket(args.first, &poll_, args.second);
  if(code) {
    job_.access.write([=](State& state) noexcept {
      recovery::require(state.lifecycle.fail());
      state.error = code;
    });
    return code;
  }
  job_.access.write([](State& state) noexcept { recovery::require(state.lifecycle.attach()); });
  retain();
  poll_.data = this;
  auto* route = job_.access.borrow_ro().read([](State const& state) noexcept { return state.route; });
  route->attach(Handle(this));
  progress();
  return 0;
}
inline void Awaitable::progress() noexcept {
  struct Progress {
    std::array<std::optional<Frame>, 32> frames;
    std::size_t count = 0;
    int error = 0;
    bool writing = false, closing = false;
  } result;
#if defined(__cpp_exceptions) || defined(__EXCEPTIONS)
  try {
#endif
    result = job_.access.write([](State& state) {
      Progress result;
      if(!state.lifecycle.open()) {
        result.closing = true;
        return result;
      }
      std::size_t budget = domain::LocalResponseFrame::limit;
      while(!state.writes.empty() && budget) {
        auto& write = state.writes.front();
#ifdef MSG_NOSIGNAL
        constexpr int flags = MSG_DONTWAIT | MSG_NOSIGNAL;
#else
      constexpr int flags = MSG_DONTWAIT;
#endif
        const auto count = ::send(state.fd, write.bytes.data() + write.sent, std::min(budget, write.bytes.size() - write.sent), flags);
        if(count < 0 && errno == EINTR) continue;
        if(count < 0 && (errno == EWOULDBLOCK || errno == EAGAIN)) break;
        if(count <= 0) {
          result.error = count == 0 ? UV_EPIPE : uv_translate_sys_error(errno);
          return result;
        }
        write.sent += static_cast<std::size_t>(count);
        budget -= static_cast<std::size_t>(count);
        if(write.sent == write.bytes.size()) {
          (write.cleanup ? state.cleanup_queued : state.queued) -= write.bytes.size();
          state.writes.pop_front();
        }
      }
      result.writing = !state.writes.empty();
      budget = domain::LocalResponseFrame::limit;
      while(budget && result.count < result.frames.size()) {
        const bool header = state.frame.state() == domain::LocalResponseFrame::State::Header;
        auto& used = header ? state.used : state.body_used;
        auto* data = header ? state.header.data() : state.body.data();
        const auto size = header ? state.header.size() : state.body.size();
        const auto count = ::recv(state.fd, data + used, std::min(budget, size - used), MSG_DONTWAIT);
        if(count < 0 && errno == EINTR) continue;
        if(count < 0 && (errno == EWOULDBLOCK || errno == EAGAIN)) break;
        if(count <= 0) {
          result.error = count == 0 ? UV_EOF : uv_translate_sys_error(errno);
          return result;
        }
        used += static_cast<std::size_t>(count);
        budget -= static_cast<std::size_t>(count);
        if(used != size) continue;
        if(header) {
          std::uint32_t length = 0;
          for(auto byte : state.header) length = (length << 8) | byte;
          if(!state.frame.header(length)) {
            result.error = UV_EPROTO;
            return result;
          }
          state.body.resize(length);
        } else {
          std::uint64_t id = 0;
          for(unsigned i = 0; i < 8; ++i) id = (id << 8) | state.body[i];
          if(!state.frame.complete(contract::RequestId{id})) {
            result.error = UV_EPROTO;
            return result;
          }
          state.body.erase(state.body.begin(), state.body.begin() + 8);
          result.frames[result.count++] = Frame{id, std::move(state.body)};
          state.body.clear();
          recovery::require(state.frame.next());
          state.used = state.body_used = 0;
        }
      }
      return result;
    });
    auto* route = job_.access.borrow_ro().read([](State const& state) noexcept { return state.route; });
    for(std::size_t i = 0; i < result.count; ++i) route->received(std::move(*result.frames[i]));
#if defined(__cpp_exceptions) || defined(__EXCEPTIONS)
  } catch(...) { result.error = UV_ENOMEM; }
#endif
  if(result.closing) return;
  if(result.error) {
    fail(result.error);
    return;
  }
  const auto after = job_.access.borrow_ro().read([](State const& state) noexcept { return std::pair{state.lifecycle.open(), !state.writes.empty()}; });
  if(!after.first) return;
  const auto code = uv_poll_start(&poll_, UV_READABLE | (after.second ? UV_WRITABLE : 0), [](uv_poll_t* handle, int status, int) noexcept {
    auto* self = static_cast<Awaitable*>(handle->data);
    if(status) self->fail(status);
    else self->progress();
  });
  if(code) fail(code);
}
} // namespace pal::shell::io::local_host
