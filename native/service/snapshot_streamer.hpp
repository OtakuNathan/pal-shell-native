#pragma once
#include "native/domain/snapshot_stream.hpp"
#include <lease/lease.hpp>
#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>
#ifdef _WIN32
#include <cstdio>
#else
#include "native/io/async_output_chunk.hpp"
#endif

namespace pal::shell::service::snapshot_streamer {

struct StreamSpec {
  std::string path;
  std::string inline_bytes;
  bool has_inline = false;
  std::uint64_t start = 0;
  std::uint64_t end = 0;
};

struct Span {
  std::string label;
  std::uint64_t begin = 0;
  std::uint64_t end = 0;
};

struct ChunkReply {
  // 0 = chunk ready, 1 = done (EOF), 2 = error
  int code = 0;
  std::string bytes;
  std::string error;
};

// Exact Unicode maximal-subpart incremental UTF-8 replacement sanitizer,
// matching CPython codecs.getincrementaldecoder("utf-8")(errors="replace").
class Utf8Sanitizer final {
  std::array<std::uint8_t, 4> buf_{};
  std::uint8_t len_ = 0;
  std::uint8_t needed_ = 0;

  static void emit_fffd(std::string& out) {
    out.push_back(static_cast<char>(0xEF));
    out.push_back(static_cast<char>(0xBF));
    out.push_back(static_cast<char>(0xBD));
  }

  bool valid_next(std::uint8_t b) const noexcept {
    if(len_ == 1) {
      const std::uint8_t lead = buf_[0];
      if(lead == 0xE0) return b >= 0xA0 && b <= 0xBF;
      if(lead == 0xED) return b >= 0x80 && b <= 0x9F;
      if(lead == 0xF0) return b >= 0x90 && b <= 0xBF;
      if(lead == 0xF4) return b >= 0x80 && b <= 0x8F;
    }
    return b >= 0x80 && b <= 0xBF;
  }

public:
  void reset() noexcept { len_ = needed_ = 0; }

  void feed(std::uint8_t const* data, std::size_t size, std::string& out) {
    out.reserve(out.size() + size);
    for(std::size_t i = 0; i < size; ++i) {
      const std::uint8_t b = data[i];
      if(needed_ > 0) {
        if(valid_next(b)) {
          buf_[len_++] = b;
          if(len_ == needed_) {
            out.append(reinterpret_cast<char const*>(buf_.data()), len_);
            len_ = needed_ = 0;
          }
          continue;
        }
        emit_fffd(out);
        len_ = needed_ = 0;
      }
      if(b < 0x80) {
        out.push_back(static_cast<char>(b));
      } else if(b >= 0xC2 && b <= 0xDF) {
        buf_[0] = b;
        len_ = 1;
        needed_ = 2;
      } else if(b >= 0xE0 && b <= 0xEF) {
        buf_[0] = b;
        len_ = 1;
        needed_ = 3;
      } else if(b >= 0xF0 && b <= 0xF4) {
        buf_[0] = b;
        len_ = 1;
        needed_ = 4;
      } else {
        emit_fffd(out);
      }
    }
  }

  void finish(std::string& out) {
    if(len_ > 0) {
      emit_fffd(out);
      len_ = needed_ = 0;
    }
  }
};

// FF + libuv asynchronous SnapshotStreamer using pal::shell::io::OutputChunkBlueprint
// (uv_fs_open(O_RDONLY|O_NOFOLLOW|O_CLOEXEC|O_NONBLOCK) -> uv_fs_fstat(S_ISREG) ->
// uv_fs_read -> uv_fs_close) on POSIX with zero synchronous ::pread calls.
class Service {
  static constexpr std::size_t default_chunk_bytes = 256 * 1024;
#ifndef _WIN32
  using ChunkBlueprint = decltype(io::output_chunk_blueprint(nullptr));
  struct UvLane {
    uv_loop_t loop{};
    bool loop_ready = false;
    std::unique_ptr<flux_foundry::uv_executor> executor;
    std::optional<ChunkBlueprint> blueprint;

    bool init() noexcept {
      if(loop_ready) return true;
      if(uv_loop_init(&loop) != 0) return false;
      loop_ready = true;
      executor = std::make_unique<flux_foundry::uv_executor>(std::nothrow, &loop, 32);
      if(!executor || executor->error() != 0) {
        close();
        return false;
      }
      blueprint.emplace(io::output_chunk_blueprint(executor.get()));
      return true;
    }

    void close() noexcept {
      if(!loop_ready) return;
      blueprint.reset();
      if(executor) {
        executor->close();
        while(uv_loop_alive(&loop)) (void)uv_run(&loop, UV_RUN_ONCE);
        executor.reset();
      }
      (void)uv_loop_close(&loop);
      loop_ready = false;
    }

    ~UvLane() { close(); }
  };
#endif

  struct State {
    domain::SnapshotStreamLifecycle lifecycle;
    std::string header;
    std::array<StreamSpec, 2> streams;
    std::size_t chunk_bytes = default_chunk_bytes;
    std::uint64_t position = 0;
    std::uint64_t stream_begin = 0;
    std::uint64_t cursor = 0;
    std::string current_label;
    Utf8Sanitizer utf8;
    std::vector<Span> spans;
#ifdef _WIN32
    std::FILE* file = nullptr;
    void close_handle() noexcept {
      if(file) {
        std::fclose(file);
        file = nullptr;
      }
    }
    bool handle_closed() const noexcept { return file == nullptr; }
    ~State() { close_handle(); }
#else
    UvLane lane;
    void close_handle() noexcept { lane.close(); }
    bool handle_closed() const noexcept { return true; } // OutputChunkAwaitable closes fd every chunk.
    ~State() { close_handle(); }
#endif
  };

  std::unique_ptr<State> state_;
  lease::access::exclusive_access<State> owner_;

  static ChunkReply fail_state(State& st, std::string msg) {
    st.close_handle();
    (void)st.lifecycle.fail(st.handle_closed());
    return {2, {}, std::move(msg)};
  }

#ifndef _WIN32
  static io::OutputChunkReceipt run_async_chunk(UvLane& lane, std::string path, std::uint64_t offset, std::size_t length) noexcept {
    if(!lane.init()) return {{}, UV_ENOMEM};
    bool done = false;
    io::OutputChunkReceipt receipt{};
    struct Receiver {
      using value_type = io::OutputChunkResult;
      bool* done_flag;
      io::OutputChunkReceipt* out;
      void emplace(value_type&& result) noexcept {
        *out = result.has_value() ? io::consume_output_chunk(std::move(result).value()) : io::OutputChunkReceipt{{}, UV_ENOMEM};
        *done_flag = true;
      }
    };
    io::OutputChunkJob job{&lane.loop, std::move(path), offset, length};
    auto runner = flux_foundry::make_fast_runner_view(*lane.blueprint, Receiver{&done, &receipt});
    runner(std::move(job));
    while(!done && uv_loop_alive(&lane.loop)) (void)uv_run(&lane.loop, UV_RUN_ONCE);
    return receipt;
  }
#endif

public:
  Service(std::string header, StreamSpec stdout_spec, StreamSpec stderr_spec, std::size_t chunk_bytes = default_chunk_bytes)
      : state_(std::make_unique<State>()), owner_(lease::access::make_rw(*state_)) {
    owner_.write([&](State& st) {
      st.header = std::move(header);
      st.streams[0] = std::move(stdout_spec);
      st.streams[1] = std::move(stderr_spec);
      st.chunk_bytes = chunk_bytes ? std::min<std::size_t>(chunk_bytes, default_chunk_bytes) : default_chunk_bytes;
    });
  }
  Service(Service const&) = delete;
  Service& operator=(Service const&) = delete;
  ~Service() { close(); }

  void close() noexcept {
    owner_.write([](State& st) noexcept {
      st.close_handle();
      if(!st.lifecycle.finished()) (void)st.lifecycle.fail(st.handle_closed());
    });
  }

#ifndef _WIN32
  // Non-blocking FF + libuv entry point on a caller-owned uv_loop_t + uv_executor.
  // Invokes cb(ChunkReply) once the next chunk is ready (never calls ::pread).
  template <class Callback> void async_next_chunk(uv_loop_t* external_loop, flux_foundry::uv_executor* external_exec, Callback cb) {
    struct ReadTask {
      bool need_io = false;
      ChunkReply immediate{};
      std::string path;
      std::uint64_t offset = 0;
      std::size_t length = 0;
    };
    auto step = owner_.write([](State& st) -> ReadTask {
      using S = domain::SnapshotStreamLifecycle::State;
      for(;;) {
        const auto phase = st.lifecycle.state();
        if(phase == S::Done || phase == S::Failed) return {false, {1, {}, {}}, {}, 0, 0};
        if(phase == S::Header) {
          (void)st.lifecycle.emit_header();
          st.position = st.header.size();
          return {false, {0, std::move(st.header), {}}, {}, 0, 0};
        }
        const std::uint8_t idx = st.lifecycle.stream();
        char const* name = idx == 0 ? "stdout" : "stderr";
        auto const& spec = st.streams[idx];
        if(phase == S::StreamHeading) {
          if(spec.start > spec.end) return {false, fail_state(st, "shell output snapshot bounds moved backwards"), {}, 0, 0};
          st.current_label = spec.start ? (std::string(name) + " (from byte " + std::to_string(spec.start) + ")") : std::string(name);
          std::string heading = st.current_label + ":\n";
          st.position += heading.size();
          st.stream_begin = st.position;
          st.cursor = spec.start;
          st.utf8.reset();
          if(spec.start < spec.end && spec.path.empty() && spec.inline_bytes.size() < spec.end) {
            return {false, fail_state(st, std::string("captured ") + name + " is missing from the shell snapshot"), {}, 0, 0};
          }
          (void)st.lifecycle.emit_heading();
          return {false, {0, std::move(heading), {}}, {}, 0, 0};
        }
        if(phase == S::StreamBody) {
          if(st.cursor < spec.end) {
            const std::size_t want = static_cast<std::size_t>(std::min<std::uint64_t>(st.chunk_bytes, spec.end - st.cursor));
            if(!spec.path.empty()) return {true, {}, spec.path, st.cursor, want};
            std::string sanitized;
            auto const* ptr = reinterpret_cast<std::uint8_t const*>(spec.inline_bytes.data() + st.cursor);
            st.cursor += want;
            st.utf8.feed(ptr, want, sanitized);
            (void)st.lifecycle.emit_body();
            st.position += sanitized.size();
            if(!sanitized.empty()) return {false, {0, std::move(sanitized), {}}, {}, 0, 0};
            continue;
          }
          std::string tail;
          st.utf8.finish(tail);
          (void)st.lifecycle.finish_stream(st.handle_closed());
          st.position += tail.size();
          st.spans.push_back({st.current_label, st.stream_begin, st.position});
          if(!tail.empty()) return {false, {0, std::move(tail), {}}, {}, 0, 0};
          continue;
        }
        if(phase == S::StreamTail) {
          (void)st.lifecycle.advance_after_tail();
          st.position += 1;
          return {false, {0, "\n", {}}, {}, 0, 0};
        }
      }
    });
    if(!step.need_io) {
      cb(std::move(step.immediate));
      return;
    }
    struct AsyncReceiver {
      using value_type = io::OutputChunkResult;
      Service* self;
      uv_loop_t* loop;
      flux_foundry::uv_executor* exec;
      std::size_t want;
      Callback fn;
      void emplace(value_type&& result) noexcept {
        auto receipt = result.has_value() ? io::consume_output_chunk(std::move(result).value()) : io::OutputChunkReceipt{{}, UV_ENOMEM};
        if(receipt.error != 0) {
          auto reply = self->owner_.write([&](State& st) -> ChunkReply {
            return fail_state(st, receipt.error == UV_EIO ? "shell output file is shorter than its snapshot"
                                                          : (std::string("cannot read shell output file: ") + uv_strerror(receipt.error)));
          });
          fn(std::move(reply));
          return;
        }
        auto sanitized = self->owner_.write([&](State& st) -> std::string {
          std::string out;
          st.cursor += want;
          st.utf8.feed(reinterpret_cast<std::uint8_t const*>(receipt.bytes.data()), receipt.bytes.size(), out);
          (void)st.lifecycle.emit_body();
          st.position += out.size();
          return out;
        });
        if(!sanitized.empty()) {
          fn(ChunkReply{0, std::move(sanitized), {}});
          return;
        }
        self->async_next_chunk(loop, exec, std::move(fn));
      }
    };
    auto bp = io::output_chunk_blueprint(external_exec);
    io::OutputChunkJob job{external_loop, std::move(step.path), step.offset, step.length};
    auto runner = flux_foundry::make_fast_runner(std::move(bp), AsyncReceiver{this, external_loop, external_exec, step.length, std::move(cb)});
    runner(std::move(job));
  }
#endif

  ChunkReply next_chunk() {
    return owner_.write([](State& st) -> ChunkReply {
      using S = domain::SnapshotStreamLifecycle::State;
      for(;;) {
        const auto phase = st.lifecycle.state();
        if(phase == S::Done || phase == S::Failed) return {1, {}, {}};
        if(phase == S::Header) {
          (void)st.lifecycle.emit_header();
          st.position = st.header.size();
          return {0, std::move(st.header), {}};
        }
        const std::uint8_t idx = st.lifecycle.stream();
        char const* name = idx == 0 ? "stdout" : "stderr";
        auto const& spec = st.streams[idx];
        if(phase == S::StreamHeading) {
          if(spec.start > spec.end) return fail_state(st, "shell output snapshot bounds moved backwards");
          st.current_label = spec.start ? (std::string(name) + " (from byte " + std::to_string(spec.start) + ")") : std::string(name);
          std::string heading = st.current_label + ":\n";
          st.position += heading.size();
          st.stream_begin = st.position;
          st.cursor = spec.start;
          st.utf8.reset();
          if(spec.start < spec.end) {
            if(!spec.path.empty()) {
#ifdef _WIN32
              st.file = std::fopen(spec.path.c_str(), "rb");
              if(!st.file) return fail_state(st, "cannot open shell output file");
#endif
            } else if(spec.inline_bytes.size() < spec.end) {
              return fail_state(st, std::string("captured ") + name + " is missing from the shell snapshot");
            }
          }
          (void)st.lifecycle.emit_heading();
          return {0, std::move(heading), {}};
        }
        if(phase == S::StreamBody) {
          if(st.cursor < spec.end) {
            const std::size_t want = static_cast<std::size_t>(std::min<std::uint64_t>(st.chunk_bytes, spec.end - st.cursor));
            std::string sanitized;
            if(!spec.path.empty()) {
#ifdef _WIN32
              std::vector<std::uint8_t> raw(want);
              std::size_t got = 0;
              while(got < want) {
                if(std::fseek(st.file, static_cast<long>(st.cursor + got), SEEK_SET) != 0) return fail_state(st, "shell output file seek failed");
                auto n = std::fread(raw.data() + got, 1, want - got, st.file);
                if(n == 0) return fail_state(st, "shell output file is shorter than its snapshot");
                got += n;
              }
              st.cursor += got;
              st.utf8.feed(raw.data(), got, sanitized);
#else
              auto receipt = run_async_chunk(st.lane, spec.path, st.cursor, want);
              if(receipt.error != 0) {
                return fail_state(st, receipt.error == UV_EIO ? "shell output file is shorter than its snapshot"
                                                              : (std::string("cannot read shell output file: ") + uv_strerror(receipt.error)));
              }
              st.cursor += receipt.bytes.size();
              st.utf8.feed(reinterpret_cast<std::uint8_t const*>(receipt.bytes.data()), receipt.bytes.size(), sanitized);
#endif
            } else {
              auto const* ptr = reinterpret_cast<std::uint8_t const*>(spec.inline_bytes.data() + st.cursor);
              st.cursor += want;
              st.utf8.feed(ptr, want, sanitized);
            }
            (void)st.lifecycle.emit_body();
            st.position += sanitized.size();
            if(!sanitized.empty()) return {0, std::move(sanitized), {}};
            continue;
          }
          std::string tail;
          st.utf8.finish(tail);
          st.close_handle();
          (void)st.lifecycle.finish_stream(st.handle_closed());
          st.position += tail.size();
          st.spans.push_back({st.current_label, st.stream_begin, st.position});
          if(!tail.empty()) return {0, std::move(tail), {}};
          continue;
        }
        if(phase == S::StreamTail) {
          (void)st.lifecycle.advance_after_tail();
          st.position += 1;
          return {0, "\n", {}};
        }
      }
    });
  }

  std::vector<Span> spans() const {
    return owner_.borrow_ro().read([](State const& st) { return st.spans; });
  }
};
} // namespace pal::shell::service::snapshot_streamer
