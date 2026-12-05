#include "native/domain/bounded_id_source.hpp"
#include "native/domain/engine_admission_outcome.hpp"
#include <array>
#include <atomic>
#include <cstdlib>
#include <limits>
#include <thread>
using namespace pal::shell::domain;
#define CHECK(x)                                                                                                                                               \
  do {                                                                                                                                                         \
    if(!(x)) std::abort();                                                                                                                                     \
  } while(false)
int main() {
  constexpr auto max = std::numeric_limits<std::uint64_t>::max();
  BoundedIdSource near_end(max - 1, max);
  CHECK(near_end.acquire() == max - 1);
  CHECK(!near_end.acquire() && !near_end.acquire());
  BoundedIdSource invalid(0, 100);
  CHECK(!invalid.acquire());

  constexpr unsigned count = 2048;
  BoundedIdSource source(1, count + 1);
  std::array<std::atomic<unsigned>, count> seen{};
  std::array<std::thread, 8> producers;
  for(auto& producer : producers) {
    producer = std::thread([&] {
      while(auto id = source.acquire()) {
        CHECK(*id > 0 && *id <= count);
        ++seen[*id - 1];
      }
    });
  }
  for(auto& producer : producers) producer.join();
  for(auto& value : seen) CHECK(value == 1);
  CHECK(!source.acquire());
  CHECK(post_diagnostic(PostAdmission::accepted).empty());
  CHECK(post_diagnostic(PostAdmission::capacity) == "shell request queue capacity exceeded");
  CHECK(post_diagnostic(PostAdmission::closed) == "shell runtime is closed");
}
