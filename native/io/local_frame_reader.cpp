#include "native/io/local_frame_reader.hpp"
#include "native/domain/local_frame.hpp"
#include "native/domain/flow_failure.hpp"
#include "native/domain/reply_writer.hpp"
#include <executor/uv_executor.h>
#include <flow/flow.h>
#include <lease/lease.hpp>
#include <array>
#include <cerrno>
#include <fcntl.h>
#include <optional>
#include <sys/socket.h>
#include <unistd.h>

namespace pal::shell::io {
namespace {
namespace ff = flux_foundry;
using Failure = domain::FlowFailure;
class FrameReader;
struct ReadState {
  FrameReader* const route; // ABI routing only; does not grant decoder access.
  const int fd;
  LocalFrameHandler handler;
  domain::LocalFrame frame;
  std::array<std::uint8_t, 4> header{};
  std::size_t header_used = 0, body_used = 0;
  LocalFrameBytes body;
};
using Access = lease::access::exclusive_access<ReadState>;
static_assert(std::is_nothrow_move_constructible_v<Access>);
struct ReadFrame {
  Access access;
  std::uint64_t id;
  LocalFrameBytes body;
};
using Result = ff::result_t<ReadFrame, Failure>;
// Decoder write authority moves into the awaitable and out through its result;
// the owner never keeps another writable alias while this read is suspended.
struct ReadAwaitable final : ff::awaitable_base<ReadAwaitable, ReadFrame, Failure> {
  using async_result_type = Result;
  static constexpr bool support_cancel = false; // Private stream shutdown is its backend completion.
  Access access;
  explicit ReadAwaitable(ff::result_t<Access, Failure>&& input) noexcept : access(std::move(input).value()) {}
  bool available() const noexcept { return true; }
  int submit() noexcept;
  // This FF pin requires the method's shape even when cancellation is disabled.
  void cancel() noexcept { std::terminate(); }
  void progress() noexcept;
};
struct Receiver {
  using value_type = Result;
  FrameReader* route; // Scope-bound route; physical drain precedes destruction.
  void emplace(Result&& result) noexcept;
};
inline auto reader_blueprint(ff::uv_executor* executor) {
  return ff::make_blueprint<Access, Failure>() | ff::via(executor) | ff::await<ReadAwaitable>(executor) | ff::end();
}

class FrameReader final {
  using Lifetime = domain::ReplyWriterLifetime;
  using Blueprint = decltype(reader_blueprint(nullptr));
  int fd_;
  ReadState state_;
  uv_loop_t loop_{};
  uv_poll_t poll_{};
  std::optional<ff::uv_executor> executor_;
  std::optional<Blueprint> blueprint_;
  Lifetime lifetime_;
  // The pending FF awaitable retains itself until the UV backend detaches it.
  ReadAwaitable* pending_ = nullptr;
  unsigned flows_ = 0;
  LocalReadOutcome outcome_{LocalReadEnd::peer_closed};
  static void require(bool valid) noexcept { if(!valid) std::terminate(); }
  static void poll_ready(uv_poll_t* poll, int status, int) noexcept {
    auto* self = static_cast<FrameReader*>(poll->data);
    if(status < 0) self->finish_error(LocalReadEnd::read_failed, status);
    else if(self->pending_) self->pending_->progress();
  }
  static void poll_closed(uv_handle_t* poll) noexcept {
    auto* self = static_cast<FrameReader*>(poll->data);
    require(self->lifetime_.handle_closed());
  }
  void stop(LocalReadEnd end, int code = 0) noexcept {
    if(!lifetime_.stop()) return;
    outcome_ = {end, code, true};
    require(pending_ == nullptr);
    uv_poll_stop(&poll_);
    uv_close(reinterpret_cast<uv_handle_t*>(&poll_), poll_closed);
    executor_->close();
  }
  void launch(Access access) noexcept {
    ++flows_;
    // A new frame always enters FF's queue. The UV executor may dispatch via
    // inline on its lane; this trampoline prevents a pipelined peer from
    // recursively starting unbounded reads or starving other owner-loop work.
    ff::task_wrapper_sbo task([this, access = std::move(access)]() mutable noexcept {
      auto runner = ff::make_fast_runner_view(*blueprint_, Receiver{this});
      runner(std::move(access));
    });
    if(executor_->try_dispatch_batch(&task, 1) != 1) {
      --flows_;
      stop(LocalReadEnd::flow_failed);
    }
  }
public:
  FrameReader(int fd, LocalFrameHandler handler) noexcept : fd_(fd), state_{this, fd, std::move(handler)} {}
  FrameReader(const FrameReader&) = delete;
  FrameReader& operator=(const FrameReader&) = delete;
  ~FrameReader() { ::close(fd_); }
  LocalReadOutcome run() {
    auto access = lease::access::make_rw(state_);
    if(const int code = uv_loop_init(&loop_)) return {LocalReadEnd::loop_failed, code};
    try { executor_.emplace(std::nothrow, &loop_, 8); }
    catch(const std::bad_alloc&) {
      require(uv_loop_close(&loop_) == 0);
      return {LocalReadEnd::allocation_failed};
    }
    if(const int code = executor_->error()) {
      executor_->close();
      uv_run(&loop_, UV_RUN_DEFAULT);
      require(uv_loop_close(&loop_) == 0);
      return {LocalReadEnd::executor_failed, code};
    }
    if(const int code = uv_poll_init_socket(&loop_, &poll_, fd_)) {
      executor_->close();
      uv_run(&loop_, UV_RUN_DEFAULT);
      require(uv_loop_close(&loop_) == 0);
      return {LocalReadEnd::poll_failed, code};
    }
    poll_.data = this;
    auto blueprint = reader_blueprint(&*executor_);
    static_assert(std::is_nothrow_move_constructible_v<Blueprint>);
    blueprint_.emplace(std::move(blueprint));
    launch(std::move(access));
    uv_run(&loop_, UV_RUN_DEFAULT);
    require(pending_ == nullptr && flows_ == 0 && lifetime_.state() == Lifetime::State::HandleClosed);
    require(uv_loop_close(&loop_) == 0 && lifetime_.joined());
    return outcome_;
  }
  void attach(ReadAwaitable* awaiting) noexcept {
    require(!pending_ && lifetime_.open());
    pending_ = awaiting;
    if(const int code = uv_poll_start(&poll_, UV_READABLE, poll_ready)) finish_error(LocalReadEnd::read_failed, code);
    else awaiting->progress();
  }
  void finish_error(LocalReadEnd end, int code = 0) noexcept {
    auto* awaiting = std::exchange(pending_, nullptr);
    require(awaiting != nullptr);
    outcome_ = {end, code, true};
    uv_poll_stop(&poll_);
    awaiting->resume(Result(ff::error_tag, Failure{ff::flow_error_code::async_submission_failed, code}));
    awaiting->release();
  }
  void complete(ReadAwaitable* awaiting, ReadFrame value) noexcept {
    require(pending_ == awaiting);
    pending_ = nullptr;
    uv_poll_stop(&poll_);
    awaiting->resume(Result(ff::value_tag, std::move(value)));
    awaiting->release();
  }
  void received(Result result) noexcept {
    require(flows_ == 1);
    --flows_;
    if(result.has_error()) {
      stop(outcome_.started ? outcome_.end : LocalReadEnd::flow_failed, outcome_.code);
      return;
    }
    auto value = std::move(result).value();
    try {
      value.access.write([id = value.id, body = std::move(value.body)](ReadState& state) mutable {
        state.handler(id, std::move(body));
      });
    } catch(const std::bad_alloc&) { stop(LocalReadEnd::allocation_failed); return; }
    catch(...) { stop(LocalReadEnd::handler_failed); return; }
    const bool ready = value.access.write([](ReadState& state) noexcept {
      state.header_used = state.body_used = 0;
      return state.frame.next();
    });
    require(ready);
    launch(std::move(value.access));
  }
};

int ReadAwaitable::submit() noexcept {
  retain();
  auto* route = access.borrow_ro()->route;
  route->attach(this);
  return 0;
}
void ReadAwaitable::progress() noexcept {
  FrameReader* const route = access.borrow_ro()->route;
  struct Progress { bool ready = false, failed = false; LocalReadEnd end{}; int code = 0; std::uint64_t id = 0; LocalFrameBytes payload; };
  Progress result;
  try {
    result = access.write([](ReadState& state) -> Progress {
      for(;;) {
        const bool header = state.frame.state() == domain::LocalFrame::State::Header;
        auto* bytes = header ? state.header.data() : state.body.data();
        auto& used = header ? state.header_used : state.body_used;
        const auto size = header ? state.header.size() : state.body.size();
        const auto count = ::recv(state.fd, bytes + used, size - used, MSG_DONTWAIT);
        if(count < 0 && errno == EINTR) continue;
        if(count < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return {};
        if(count < 0) return {.failed = true, .end = LocalReadEnd::read_failed, .code = errno};
        if(count == 0) return {.failed = true, .end = LocalReadEnd::peer_closed};
        used += static_cast<std::size_t>(count);
        if(used < size) continue;
        if(header) {
          std::uint32_t length = 0;
          for(auto byte : state.header) length = (length << 8) | byte;
          if(!state.frame.header(length)) return {.failed = true, .end = LocalReadEnd::invalid_length};
          state.body.resize(length);
        } else {
          std::uint64_t id = 0;
          for(unsigned i = 0; i < 8; ++i) id = (id << 8) | state.body[i];
          if(!state.frame.complete(contract::RequestId{id})) return {.failed = true, .end = LocalReadEnd::nonmonotone_id};
          LocalFrameBytes payload(state.body.begin() + 8, state.body.end());
          return {.ready = true, .id = id, .payload = std::move(payload)};
        }
      }
    });
  } catch(const std::bad_alloc&) { result.failed = true; result.end = LocalReadEnd::allocation_failed; }
  catch(...) { result.failed = true; result.end = LocalReadEnd::read_failed; }
  if(result.failed) route->finish_error(result.end, result.code);
  else if(result.ready) route->complete(this, ReadFrame{std::move(access), result.id, std::move(result.payload)});
}
void Receiver::emplace(Result&& result) noexcept { route->received(std::move(result)); }
}

LocalReadOutcome serve_local_frames(int fd, LocalFrameHandler handler) noexcept {
  const int owned = fcntl(fd, F_DUPFD_CLOEXEC, 3);
  if(owned < 0) return {LocalReadEnd::duplicate_failed, errno};
  FrameReader reader(owned, std::move(handler));
  try { return reader.run(); }
  catch(const std::bad_alloc&) { return {LocalReadEnd::allocation_failed}; }
  catch(...) { return {LocalReadEnd::flow_failed}; }
}
}
