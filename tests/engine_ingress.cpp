// Pure local publication lifecycle, independent of any command or transport.
#include "native/domain/engine_ingress.hpp"
#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <latch>
#include <thread>

using Gate = pal::shell::domain::EngineIngress;
#define CHECK(x)                                                                                                                                               \
  do {                                                                                                                                                         \
    if(!(x)) {                                                                                                                                                 \
      std::fprintf(stderr, "ingress fixture line %d: %s\n", __LINE__, #x);                                                                                     \
      std::abort();                                                                                                                                            \
    }                                                                                                                                                          \
  } while(false)

int main() {
  {
    Gate gate;
    CHECK(gate.acquire_post() == Gate::PostResult::unbound);
    CHECK(gate.begin_bind() && !gate.begin_bind());
    CHECK(gate.acquire_post() == Gate::PostResult::unbound);
    CHECK(gate.finish_bind(false));
    CHECK(gate.state() == Gate::State::Unbound);
    CHECK(gate.begin_bind());
    CHECK(gate.close() && !gate.close());
    CHECK(gate.state() == Gate::State::ClosingBind);
    CHECK(gate.acquire_post() == Gate::PostResult::closed);
    std::latch entered{1};
    std::atomic<bool> drained{false};
    std::thread closer([&] {
      entered.count_down();
      CHECK(gate.wait_and_drain());
      drained.store(true);
    });
    entered.wait();
    CHECK(!drained.load());
    CHECK(gate.finish_bind(true));
    closer.join();
    CHECK(gate.state() == Gate::State::Draining && gate.joined() && !gate.joined());
  }
  {
    Gate gate;
    CHECK(gate.begin_bind() && gate.finish_bind(true));
    CHECK(!gate.published() && !gate.joined());
    constexpr unsigned lanes = 8;
    std::latch acquired{lanes}, release{1};
    std::array<std::thread, lanes> threads;
    for(auto& thread : threads) {
      thread = std::thread([&] {
        CHECK(gate.acquire_post() == Gate::PostResult::accepted);
        acquired.count_down();
        release.wait();
        CHECK(gate.published());
      });
    }
    acquired.wait();
    CHECK(gate.outstanding() == lanes);
    CHECK(gate.close() && !gate.close() && !gate.begin_bind());
    CHECK(gate.acquire_post() == Gate::PostResult::closed);
    std::atomic<bool> drained{false};
    std::thread closer([&] {
      CHECK(gate.wait_and_drain());
      drained.store(true);
    });
    CHECK(!drained.load());
    CHECK(gate.state() == Gate::State::Closing);
    release.count_down();
    for(auto& thread : threads) thread.join();
    closer.join();
    CHECK(drained && gate.outstanding() == 0);
    CHECK(gate.joined() && gate.state() == Gate::State::Joined);
  }
}
