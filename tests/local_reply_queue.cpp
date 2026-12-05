// Passive MPSC and reservation tests; no socket, process or operation routing.
#include "native/io/local_reply_queue.hpp"
#include <array>
#include <cstdio>
#include <cstdlib>
#include <latch>
#include <thread>

using Queue = pal::shell::io::LocalReplyQueue;
#define CHECK(x)                                                                                                                                               \
  do {                                                                                                                                                         \
    if(!(x)) {                                                                                                                                                 \
      std::fprintf(stderr, "reply queue fixture line %d: %s\n", __LINE__, #x);                                                                                 \
      std::abort();                                                                                                                                            \
    }                                                                                                                                                          \
  } while(false)

namespace pal::shell::io {
struct LocalReplyQueueProbe {
  static Queue::PushResult pause(Queue* queue, Queue::Frame frame, std::latch* exchanged, std::latch* link) noexcept {
    return queue->push_after_exchange(std::move(frame), [=]() noexcept {
      exchanged->count_down();
      link->wait();
    });
  }
};
}

int main() {
  {
    Queue queue(4);
    CHECK(queue.push({}) == Queue::PushResult::invalid);
    CHECK(queue.push({1, 2, 3, 4, 5}) == Queue::PushResult::invalid);
    std::latch exchanged{1}, link{1};
    std::thread first([&] { CHECK(pal::shell::io::LocalReplyQueueProbe::pause(&queue, {1, 2}, &exchanged, &link) == Queue::PushResult::accepted); });
    exchanged.wait();
    // The second node may already be linked behind the first reserved node.
    // The owner must neither bypass that gap nor wait for the stalled producer.
    CHECK(queue.push({3, 4}) == Queue::PushResult::accepted);
    CHECK(queue.queued_bytes() == 4);
    CHECK(queue.pop().empty());
    CHECK(queue.push({5}) == Queue::PushResult::capacity);
    link.count_down();
    first.join();
    CHECK(queue.pop() == Queue::Frame({1, 2}));
    CHECK(queue.queued_bytes() == 2);
    CHECK(queue.pop() == Queue::Frame({3, 4}));
    CHECK(queue.pop().empty() && queue.queued_bytes() == 0);
    CHECK(queue.push({5, 6, 7, 8}) == Queue::PushResult::accepted);
    // Unconsumed frames are reclaimed after all participants join.
  }
  {
    constexpr unsigned lanes = 8, per_lane = 3000, frame_size = 3;
    Queue queue(lanes * per_lane * frame_size);
    std::latch start{1};
    std::array<std::thread, lanes> producers;
    for(unsigned i = 0; i < lanes; ++i) {
      producers[i] = std::thread([&, i] {
        start.wait();
        for(unsigned j = 0; j < per_lane; ++j) {
          Queue::Frame frame{static_cast<std::uint8_t>(i), static_cast<std::uint8_t>(j >> 8), static_cast<std::uint8_t>(j)};
          CHECK(queue.push(std::move(frame)) == Queue::PushResult::accepted);
        }
      });
    }
    std::array<unsigned, lanes> position{};
    start.count_down();
    for(unsigned received = 0; received < lanes * per_lane;) {
      auto frame = queue.pop();
      if(frame.empty()) {
        std::this_thread::yield(); // harness, not production owner behaviour
        continue;
      }
      CHECK(frame.size() == frame_size && frame[0] < lanes);
      unsigned sequence = (static_cast<unsigned>(frame[1]) << 8) | frame[2];
      CHECK(sequence == position[frame[0]]++);
      ++received;
    }
    for(auto& producer : producers) producer.join();
    for(auto received : position) CHECK(received == per_lane);
    CHECK(queue.pop().empty() && queue.queued_bytes() == 0);
  }
}
