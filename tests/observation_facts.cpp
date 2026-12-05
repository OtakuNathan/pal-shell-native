#include "native/domain/observation_facts.hpp"
#include <cstdio>
#include <cstdlib>
#include <string_view>
using namespace pal::shell::domain;
#define CHECK(x)                                                                                                                                               \
  do {                                                                                                                                                         \
    if(!(x)) std::abort();                                                                                                                                     \
  } while(false)
int main(int argc, char** argv) {
  if(argc == 2 && std::string_view(argv[1]) == "table") {
    for(unsigned watching = 0; watching < 2; ++watching)
      for(unsigned retained = 0; retained < 3; ++retained)
        for(unsigned observed = 0; observed < 3; ++observed)
          for(unsigned a = 0; a < 6; ++a)
            for(unsigned b = 0; b < 6; ++b)
              std::printf("%u %u %u %u %u %u\n", watching, retained, observed, a, b,
                          unsigned(observation_is_current({bool(watching), WatchGeneration{retained}, WatchGeneration{observed}, static_cast<ProcessState>(a),
                                                           static_cast<ProcessState>(b)})));
    return 0;
  }
  ObservationFacts a{SessionId{1}, ProcessState::running, {}, 0, true, true, true, false, Duration{12}, Duration{8}, Duration{30}, std::nullopt, std::nullopt};
  auto b = a;
  b.elapsed = Duration{13};
  b.remaining = Duration{7};
  b.wake_remaining = Duration{29};
  CHECK(semantic_state(a) == semantic_state(b));
  b.wake_remaining = Duration{};
  CHECK(semantic_state(a) != semantic_state(b));
  b.elapsed = Duration{std::numeric_limits<std::uint64_t>::max()};
  b.remaining = Duration{1};
  CHECK(!semantic_state(b));
  b.process = ProcessState::exited;
  CHECK(semantic_state(b)); // deadline is no longer meaningful for a terminal process
  CHECK(semantic_state(b)->deadline.state == ClockState::hidden);
  CHECK(semantic_state(b)->wake.state == ClockState::due);
}
