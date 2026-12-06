#pragma once
#include <cstdint>
#include <functional>
#include <vector>

namespace pal::shell::io {
using LocalFrameBytes = std::vector<std::uint8_t>;
using LocalFrameHandler = std::function<void(std::uint64_t, LocalFrameBytes)>;
enum class LocalReadEnd {
  peer_closed, invalid_length, nonmonotone_id, read_failed, allocation_failed,
  handler_failed, flow_failed, duplicate_failed, loop_failed, executor_failed, poll_failed,
};
struct LocalReadOutcome {
  LocalReadEnd end;
  int code = 0;
  bool started = false;
};
// Run the private connection's input owner lane on the calling service thread.
// Only uv_run waits for external work. Each frame travels via FF and awaits
// nonblocking I/O; no mutex/CV/Future or caller-owned buffer is retained.
// The caller joins all other publishers before destroying its handler captures.
// A private duplicated descriptor is closed after poll/FF physical drain.
LocalReadOutcome serve_local_frames(int fd, LocalFrameHandler handler) noexcept;
}
