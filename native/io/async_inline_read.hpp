#pragma once
#include "native/domain/inline_read.hpp"
#include "native/domain/flow_failure.hpp"
#include "native/io/inline_sources.hpp"
#include <executor/uv_executor.h>
#include <flow/flow.h>
#include <lease/lease.hpp>
#include <algorithm>
#include <cstdlib>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <utility>
namespace pal::shell::io {
namespace inline_ff = flux_foundry;
inline bool inline_length_valid(std::uint64_t length) noexcept {
  return length <= std::numeric_limits<std::size_t>::max() && length <= std::string{}.max_size() &&
         length <= static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max());
}
struct InlineReadFailure {
  bool error_stream;
  int code;
  bool closing = false;
};
struct InlineReadState final {
  domain::InlineRead phase;
  uv_loop_t* const loop;
  std::string out, err;
  InlineSources sources; // Acquired last, after fallible buffer preparation.
  std::size_t used = 0;
  std::optional<InlineReadFailure> failure;
  static std::size_t length(std::uint64_t value) noexcept {
    if(!inline_length_valid(value)) std::abort();
    return static_cast<std::size_t>(value);
  }
  InlineReadState(uv_loop_t* lane, InlineSources&& input)
      : loop(lane), out(length(input.out_size), '\0'), err(length(input.err_size), '\0'), sources(std::move(input)) {}
};
struct InlineReadJob final {
  std::unique_ptr<InlineReadState> owner;
  lease::access::exclusive_access<InlineReadState> access;
  InlineReadJob(uv_loop_t* lane, InlineSources&& input)
      : owner(std::make_unique<InlineReadState>(lane, std::move(input))), access(lease::access::make_rw(*owner)) {}
  InlineReadJob(InlineReadJob&&) noexcept = default;
  InlineReadJob& operator=(InlineReadJob&&) = delete;
};
struct InlineReadReceipt {
  std::string out, err;
  std::optional<InlineReadFailure> failure;
};
inline InlineReadReceipt consume_inline_read(InlineReadJob job) noexcept {
  return job.access.write([](InlineReadState& state) noexcept -> InlineReadReceipt {
    if(!state.phase.join() || state.sources.out.get() >= 0 || state.sources.err.get() >= 0) std::abort();
    if(state.failure) return {{}, {}, state.failure};
    return {std::move(state.out), std::move(state.err), std::nullopt};
  });
}
using InlineReadResult = inline_ff::result_t<InlineReadJob, domain::FlowFailure>;
struct InlineReadAwaitable final : inline_ff::awaitable_base<InlineReadAwaitable, InlineReadJob, domain::FlowFailure> {
  using async_result_type = InlineReadResult;
  static constexpr bool support_cancel = false;
  InlineReadJob job;
  uv_loop_t* loop;
  uv_fs_t request{};
  uv_buf_t buffer{};
  using Phase = domain::InlineRead::State;
  explicit InlineReadAwaitable(InlineReadResult&& input) noexcept : job(std::move(input).value()), loop(job.access.borrow_ro()->loop) {}
  static void require(bool value) noexcept {
    if(!value) std::abort();
  }
  bool available() const noexcept { return true; }
  void cancel() noexcept { std::abort(); }
  int submit() noexcept {
    retain();
    job.access.write([](InlineReadState& state) noexcept { require(state.phase.start()); });
    request.data = this;
    advance();
    return 0;
  }
  static void callback(uv_fs_t* request) noexcept { static_cast<InlineReadAwaitable*>(request->data)->completed(request->result); }
  void completed(std::int64_t count) noexcept {
    uv_fs_req_cleanup(&request);
    request = {};
    request.data = this;
    job.access.write([count](InlineReadState& state) noexcept {
      const auto phase = state.phase.state();
      if(phase == Phase::Out || phase == Phase::Err) {
        const bool error_stream = phase == Phase::Err;
        auto& bytes = error_stream ? state.err : state.out;
        if(count == UV_EINTR) {
          require(state.phase.progress());
          return;
        }
        if(count <= 0) {
          state.failure = InlineReadFailure{error_stream, count < 0 ? static_cast<int>(count) : UV_EIO};
          require(state.phase.fail());
        } else {
          require(static_cast<std::uint64_t>(count) <= bytes.size() - state.used);
          state.used += static_cast<std::size_t>(count);
          if(state.used == bytes.size()) {
            state.used = 0;
            require(state.phase.next());
          } else require(state.phase.progress());
        }
      } else {
        require(phase == Phase::ClosingOut || phase == Phase::ClosingErr);
        const bool error_stream = phase == Phase::ClosingErr;
        auto& descriptor = error_stream ? state.sources.err : state.sources.out;
        (void)descriptor.release(); // Consume once, including uncertain close receipts.
        if(count < 0 && !state.failure) state.failure = InlineReadFailure{error_stream, static_cast<int>(count), true};
        require(state.phase.close());
      }
    });
    advance();
  }
  void advance() noexcept {
    for(;;) {
      const auto phase = job.access.borrow_ro()->phase.state();
      if(phase == Phase::Ready) {
        resume(InlineReadResult(inline_ff::value_tag, std::move(job)));
        release();
        return;
      }
      if(phase == Phase::Out || phase == Phase::Err) {
        struct Read {
          int descriptor;
          std::size_t offset;
          bool empty;
        };
        const auto read = job.access.write([this, phase](InlineReadState& state) noexcept {
          const bool error_stream = phase == Phase::Err;
          auto& bytes = error_stream ? state.err : state.out;
          if(bytes.empty()) {
            state.used = 0;
            require(state.phase.next());
            return Read{-1, 0, true};
          }
          buffer = uv_buf_init(bytes.data() + state.used, static_cast<unsigned>(std::min<std::size_t>(bytes.size() - state.used, 256 * 1024)));
          return Read{(error_stream ? state.sources.err : state.sources.out).get(), state.used, false};
        });
        if(read.empty) continue;
        const int code = uv_fs_read(loop, &request, read.descriptor, &buffer, 1, static_cast<std::int64_t>(read.offset), callback);
        if(code < 0) completed(code);
        return;
      }
      require(phase == Phase::ClosingOut || phase == Phase::ClosingErr);
      const int descriptor = job.access.borrow_ro().read(
          [phase](const InlineReadState& state) noexcept { return (phase == Phase::ClosingErr ? state.sources.err : state.sources.out).get(); });
      if(descriptor < 0) {
        job.access.write([](InlineReadState& state) noexcept { require(state.phase.close()); });
        continue;
      }
      const int code = uv_fs_close(loop, &request, descriptor, callback);
      if(code < 0) {
        // A rejected submission did not close the fd. Dispose exactly once;
        // this is cleanup, never a fallback read execution path.
        uv_fs_t cleanup{};
        (void)uv_fs_close(nullptr, &cleanup, descriptor, nullptr);
        uv_fs_req_cleanup(&cleanup);
        completed(code);
      }
      return;
    }
  }
};
inline auto inline_read_blueprint(inline_ff::uv_executor* executor) {
  return inline_ff::make_blueprint<InlineReadJob, domain::FlowFailure>() | inline_ff::via(executor) | inline_ff::await<InlineReadAwaitable>(executor) |
         inline_ff::end();
}
}
