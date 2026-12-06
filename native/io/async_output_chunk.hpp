#pragma once
#include "native/domain/output_chunk.hpp"
#include "native/domain/flow_failure.hpp"
#include <executor/uv_executor.h>
#include <flow/flow.h>
#include <lease/lease.hpp>
#include <fcntl.h>
#include <sys/stat.h>
#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <memory>
#include <string>
#include <utility>

namespace pal::shell::io {
namespace chunk_ff = flux_foundry;
// A private, independent descriptor and detached byte buffer. The only
// mutable authority travels into the FF awaitable. libuv borrows the buffer
// only between submit and its physical callback; application code cannot
// inspect that buffer while a request is pending.
struct OutputChunkState final {
  domain::OutputChunk phase;
  uv_loop_t* const loop;
  const std::string path;
  const std::uint64_t offset;
  std::string bytes;
  std::size_t used = 0;
  int descriptor = -1, error = 0;
  static std::size_t checked_length(std::uint64_t start, std::size_t length) noexcept {
    if(length > 256 * 1024 || start > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()) - length) std::abort();
    return length;
  }
  OutputChunkState(uv_loop_t* lane, std::string name, std::uint64_t start, std::size_t length)
      : loop(lane), path(std::move(name)), offset(start), bytes(checked_length(start, length), '\0') {}
  ~OutputChunkState() { if(descriptor >= 0) std::abort(); }
};
struct OutputChunkJob final {
  std::unique_ptr<OutputChunkState> owner;
  lease::access::exclusive_access<OutputChunkState> access;
  OutputChunkJob(uv_loop_t* lane, std::string name, std::uint64_t start, std::size_t length)
      : owner(std::make_unique<OutputChunkState>(lane, std::move(name), start, length)), access(lease::access::make_rw(*owner)) {}
  OutputChunkJob(OutputChunkJob&&) noexcept = default;
  OutputChunkJob& operator=(OutputChunkJob&&) = delete;
};
struct OutputChunkReceipt { std::string bytes; int error = 0; };
inline OutputChunkReceipt consume_output_chunk(OutputChunkJob job) noexcept {
  return job.access.write([](OutputChunkState& state) noexcept -> OutputChunkReceipt {
    if(!state.phase.join() || state.descriptor >= 0) std::abort();
    return {state.error ? std::string{} : std::move(state.bytes), state.error};
  });
}
using OutputChunkResult = chunk_ff::result_t<OutputChunkJob, domain::FlowFailure>;
struct OutputChunkAwaitable final : chunk_ff::awaitable_base<OutputChunkAwaitable, OutputChunkJob, domain::FlowFailure> {
  using async_result_type = OutputChunkResult;
  static constexpr bool support_cancel = false; // Accepted reads drain through physical close.
  OutputChunkJob job;
  uv_loop_t* loop;
  uv_fs_t request{};
  uv_buf_t buffer{};
  explicit OutputChunkAwaitable(OutputChunkResult&& input) noexcept : job(std::move(input).value()), loop(job.access.borrow_ro()->loop) {}
  bool available() const noexcept { return true; }
  void cancel() noexcept { std::abort(); } // Required shape in this FF revision.
  static void require(bool value) noexcept { if(!value) std::abort(); }
  using Phase = domain::OutputChunk::State;
  int submit() noexcept {
    retain();
    job.access.write([](OutputChunkState& state) noexcept { require(state.phase.start()); });
    request.data = this;
    int flags = O_RDONLY;
#ifdef O_NOFOLLOW
    flags |= O_NOFOLLOW;
#endif
#ifdef O_CLOEXEC
    flags |= O_CLOEXEC;
#endif
#ifdef O_BINARY
    flags |= O_BINARY;
#endif
    // Reject special files without blocking in open (e.g. a replaced FIFO).
#ifdef O_NONBLOCK
    flags |= O_NONBLOCK;
#endif
    const int code = uv_fs_open(loop, &request, job.access.borrow_ro()->path.c_str(), flags, 0, callback);
    if(code < 0) completed(code);
    return 0;
  }
  static void callback(uv_fs_t* request) noexcept { static_cast<OutputChunkAwaitable*>(request->data)->completed(request->result); }
  void finish() noexcept {
    require(job.access.borrow_ro()->phase.state() == Phase::Ready);
    resume(OutputChunkResult(chunk_ff::value_tag, std::move(job)));
    release();
  }
  void inspect() noexcept {
    const int code = uv_fs_fstat(loop, &request, job.access.borrow_ro()->descriptor, callback);
    if(code < 0) completed(code);
  }
  void read() noexcept {
    struct Read { int descriptor; std::int64_t offset; };
    const auto next = job.access.write([this](OutputChunkState& state) noexcept {
      buffer = uv_buf_init(state.bytes.data() + state.used, static_cast<unsigned>(state.bytes.size() - state.used));
      return Read{state.descriptor, static_cast<std::int64_t>(state.offset + state.used)};
    });
    const int code = uv_fs_read(loop, &request, next.descriptor, &buffer, 1, next.offset, callback);
    if(code < 0) completed(code);
  }
  void close() noexcept {
    const int descriptor = job.access.borrow_ro()->descriptor;
    const int code = uv_fs_close(loop, &request, descriptor, callback);
    if(code < 0) {
      // The request was not submitted. Consume close ownership once through
      // the synchronous cleanup form; never retry a failed numeric close.
      uv_fs_t cleanup{};
      (void)uv_fs_close(nullptr, &cleanup, descriptor, nullptr);
      uv_fs_req_cleanup(&cleanup);
      job.access.write([code](OutputChunkState& state) noexcept { if(!state.error) state.error = code; });
      completed(code);
    }
  }
  void completed(std::int64_t count) noexcept {
    // Capture metadata before request cleanup; no outstanding backend owns
    // the mutable buffer when the callback enters this owner lane.
    const auto status = request.statbuf;
    uv_fs_req_cleanup(&request);
    request = {};
    request.data = this;
    const auto phase = job.access.borrow_ro()->phase.state();
    if(phase == Phase::Opening) {
      job.access.write([count](OutputChunkState& state) noexcept {
        if(count < 0) { state.error = static_cast<int>(count); require(state.phase.open_failed()); }
        else { state.descriptor = static_cast<int>(count); require(state.phase.opened()); }
      });
      if(count < 0) finish(); else inspect();
    } else if(phase == Phase::Inspecting) {
#ifdef _WIN32
      const bool regular = (status.st_mode & _S_IFMT) == _S_IFREG;
#else
      const bool regular = S_ISREG(status.st_mode);
#endif
      const bool reading = job.access.write([count, regular](OutputChunkState& state) noexcept {
        if(count < 0 || !regular) state.error = count < 0 ? static_cast<int>(count) : UV_EINVAL;
        const bool read = !state.error && !state.bytes.empty();
        require(read ? state.phase.read() : state.phase.finish());
        return read;
      });
      if(reading) read(); else close();
    } else if(phase == Phase::Reading) {
      const bool again = job.access.write([count](OutputChunkState& state) noexcept {
        if(count == UV_EINTR) { require(state.phase.progress()); return true; }
        if(count <= 0) state.error = count < 0 ? static_cast<int>(count) : UV_EIO;
        else {
          require(static_cast<std::uint64_t>(count) <= state.bytes.size() - state.used);
          state.used += static_cast<std::size_t>(count);
        }
        const bool read = !state.error && state.used < state.bytes.size();
        require(read ? state.phase.progress() : state.phase.finish());
        return read;
      });
      if(again) read(); else close();
    } else {
      require(phase == Phase::Closing);
      job.access.write([count](OutputChunkState& state) noexcept {
        state.descriptor = -1; // Close is consumed even when its outcome is an error.
        if(count < 0 && !state.error) state.error = static_cast<int>(count);
        require(state.phase.closed());
      });
      finish();
    }
  }
};
inline auto output_chunk_blueprint(chunk_ff::uv_executor* executor) {
  return chunk_ff::make_blueprint<OutputChunkJob, domain::FlowFailure>() | chunk_ff::via(executor) |
         chunk_ff::await<OutputChunkAwaitable>(executor) | chunk_ff::end();
}
}
