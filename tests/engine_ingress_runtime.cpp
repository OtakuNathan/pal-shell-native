// Actual local Engine ingress, no process spawn, network or privilege route.
#include "runtime.h"
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <latch>
#include <stdexcept>
#include <string_view>
#include <thread>

using portal::pal_shell::Engine;
using portal::pal_shell::Event;
#define CHECK(x)                                                                                                                                               \
  do {                                                                                                                                                         \
    if(!(x)) {                                                                                                                                                 \
      std::fprintf(stderr, "engine ingress runtime line %d: %s\n", __LINE__, #x);                                                                              \
      std::abort();                                                                                                                                            \
    }                                                                                                                                                          \
  } while(false)

int main() {
  {
    Engine engine(1);
    auto check_unbound = [&] {
      try {
        engine.read(1, 1, 0);
        CHECK(false);
      } catch(const std::runtime_error& error) { CHECK(std::string_view(error.what()) == "bind a callback before submitting work"); }
    };
    check_unbound();
    engine.bind({});
    check_unbound();
    std::latch received{2};
    unsigned depth = 0;
    engine.bind([&](const Event& event) {
      CHECK(++depth == 1 && event.status == "rejected");
      if(event.request == 1) {
        engine.read(2, 1, 0);
        try {
          engine.close();
          CHECK(false);
        } catch(const std::runtime_error& error) { CHECK(std::string_view(error.what()).starts_with("close must be scheduled")); }
      } else CHECK(event.request == 2);
      --depth;
      received.count_down();
    });
    try {
      engine.bind([](const Event&) {});
      CHECK(false);
    } catch(const std::runtime_error& error) { CHECK(std::string_view(error.what()) == "callback already bound or runtime closed"); }
    engine.read(1, 1, 0);
    received.wait();
    engine.close();
    CHECK(engine.callback_errors() == 0);
  }

  {
    Engine engine(1);
    constexpr unsigned lanes = 8, requests_per_lane = 50, total = lanes * requests_per_lane;
    std::array<bool, total + 1> accepted{};
    std::array<unsigned, total + 1> seen{};
    std::atomic<unsigned> accepted_count{0}, rejected_count{0};
    std::latch callback_entered{1}, release_callback{1};
    engine.bind([&](const Event& event) {
      CHECK(event.status == "rejected");
      if(event.request == 0) {
        callback_entered.count_down();
        release_callback.wait(); // deliberately stalled test consumer, not a production wait
      } else {
        CHECK(event.request <= total);
        ++seen[event.request];
      }
    });
    engine.read(0, 1, 0);
    callback_entered.wait();
    std::array<std::thread, lanes> producers;
    for(unsigned i = 0; i < lanes; ++i) {
      producers[i] = std::thread([&, i] {
        for(unsigned j = 1; j <= requests_per_lane; ++j) {
          auto request = i * requests_per_lane + j;
          try {
            engine.read(request, 1, 0);
            accepted[request] = true;
            ++accepted_count;
          } catch(const std::runtime_error& error) {
            CHECK(std::string_view(error.what()) == "shell request queue capacity exceeded");
            ++rejected_count;
          }
        }
      });
    }
    for(auto& producer : producers) producer.join();
    CHECK(accepted_count == 256 && rejected_count == total - 256);
    std::atomic<bool> closed{false};
    std::thread closer([&] {
      engine.close();
      closed.store(true);
    });
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    for(;;) {
      CHECK(std::chrono::steady_clock::now() < deadline);
      try {
        engine.read(total + 1, 1, 0);
        CHECK(false); // consumer held, queue full until close rejects
      } catch(const std::runtime_error& error) {
        auto message = std::string_view(error.what());
        if(message == "shell runtime is closed") break;
        CHECK(message == "shell request queue capacity exceeded");
      }
      std::this_thread::yield();
    }
    CHECK(!closed.load());
    release_callback.count_down();
    closer.join();
    CHECK(closed && engine.callback_errors() == 0);
    for(unsigned i = 1; i <= total; ++i) CHECK(seen[i] == (accepted[i] ? 1u : 0u));
  }
  // Producers and the close winner race on the real FF publication boundary.
  // Every accepted read of a nonexistent session must yield exactly one error
  // event; no task can appear after the owner has joined.
  for(unsigned run = 0; run < 16; ++run) {
    Engine engine(1);
    constexpr unsigned lanes = 4, per_lane = 40, total = lanes * per_lane;
    std::array<bool, total + 1> accepted{};
    std::array<unsigned, total + 1> seen{};
    engine.bind([&](const Event& event) {
      CHECK(event.status == "rejected" && event.request > 0 && event.request <= total);
      ++seen[event.request];
    });
    std::latch first{lanes}, race{1};
    std::array<std::thread, lanes> producers;
    for(unsigned i = 0; i < lanes; ++i) {
      producers[i] = std::thread([&, i] {
        for(unsigned j = 1; j <= per_lane; ++j) {
          auto request = i * per_lane + j;
          try {
            engine.read(request, 1, 0);
            accepted[request] = true;
          } catch(const std::runtime_error& error) { CHECK(j > 1 && std::string_view(error.what()) == "shell runtime is closed"); }
          if(j == 1) {
            first.count_down();
            race.wait();
          }
        }
      });
    }
    first.wait();
    std::thread closer([&] {
      race.wait();
      engine.close();
    });
    race.count_down();
    for(auto& producer : producers) producer.join();
    closer.join();
    CHECK(engine.callback_errors() == 0);
    for(unsigned i = 1; i <= total; ++i) CHECK(seen[i] == (accepted[i] ? 1u : 0u));
  }
}
