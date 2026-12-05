// Passive in-memory comparison: old deque publication vs the native MPSC
// queue. Not an end-to-end shell or transport latency benchmark.
#include "native/io/local_reply_queue.hpp"
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <latch>
#include <mutex>
#include <string_view>
#include <thread>

using Queue = pal::shell::io::LocalReplyQueue;
using Frame = Queue::Frame;
constexpr unsigned lanes = 2, per_lane = 10000, frame_size = 256, repeats = 11;
constexpr std::size_t limit = 8 * 1024 * 1024;

class LockedQueue {
  std::mutex mutex_;
  std::deque<Frame> frames_;
  std::size_t queued_ = 0;

public:
  explicit LockedQueue(std::size_t) {}
  Queue::PushResult push(Frame frame) {
    std::lock_guard lock(mutex_);
    if(frame.empty() || frame.size() > limit - queued_) return Queue::PushResult::capacity;
    queued_ += frame.size();
    frames_.push_back(std::move(frame));
    return Queue::PushResult::accepted;
  }
  Frame pop() {
    std::lock_guard lock(mutex_);
    if(frames_.empty()) return {};
    auto frame = std::move(frames_.front());
    frames_.pop_front();
    queued_ -= frame.size();
    return frame;
  }
};
template <class Q> double once() {
  Q queue(limit);
  std::latch ready{lanes}, start{1};
  std::array<std::thread, lanes> publishers;
  for(unsigned i = 0; i < lanes; ++i) {
    publishers[i] = std::thread([&, i] {
      ready.count_down();
      start.wait();
      for(unsigned j = 0; j < per_lane; ++j) {
        if(queue.push(Frame(frame_size, static_cast<std::uint8_t>(i))) != Queue::PushResult::accepted) std::abort();
      }
    });
  }
  ready.wait();
  auto begin = std::chrono::steady_clock::now();
  start.count_down();
  std::array<unsigned, lanes> count{};
  for(unsigned received = 0; received < lanes * per_lane;) {
    auto frame = queue.pop();
    if(frame.empty()) {
      std::this_thread::yield();
      continue;
    }
    if(frame.size() != frame_size || frame[0] >= lanes) std::abort();
    ++count[frame[0]];
    ++received;
  }
  for(auto& thread : publishers) thread.join();
  for(auto received : count)
    if(received != per_lane) std::abort();
  return std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - begin).count() / (lanes * per_lane);
}
int main() {
  std::array<double, repeats> locked{}, native{};
  for(unsigned i = 0; i < repeats; ++i) {
    if(i % 2) {
      native[i] = once<Queue>();
      locked[i] = once<LockedQueue>();
    } else {
      locked[i] = once<LockedQueue>();
      native[i] = once<Queue>();
    }
  }
  std::sort(locked.begin(), locked.end());
  std::sort(native.begin(), native.end());
  std::printf("frames=%u frame_size=%u producers=%u repeats=%u\n", lanes * per_lane, frame_size, lanes, repeats);
  std::printf("locked median %.1f ns/frame (min %.1f max %.1f)\n", locked[repeats / 2], locked.front(), locked.back());
  std::printf("MPSC   median %.1f ns/frame (min %.1f max %.1f)\n", native[repeats / 2], native.front(), native.back());
}
