#include "native/domain/local_admission.hpp"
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
    for(unsigned closed = 0; closed < 2; ++closed)
      for(unsigned requested = 0; requested < 2; ++requested)
        for(unsigned known = 0; known < 2; ++known)
          for(unsigned session = 0; session < 3; ++session)
            for(unsigned output = 0; output < 3; ++output)
              for(unsigned generation = 1; generation < 3; ++generation) {
                LocalAdmission a({generation, generation + 1});
                if(closed) CHECK(a.close());
                bool accepted = a.accepts({RequestId{requested}, SessionId{session}, LocalOutputId{output}, bool(known)});
                std::printf("%u %u %u %u %u %u %u\n", closed, requested, known, session, output, generation, unsigned(accepted));
              }
    return 0;
  }
  LocalAdmission a({10, 20});
  CHECK(a.accepts({RequestId{}, SessionId{10}, LocalOutputId{19}, false}));
  CHECK(!a.accepts({RequestId{1}, SessionId{10}, LocalOutputId{19}, false}));
  CHECK(!a.replace({20, 30}));
  CHECK(a.close());
  CHECK(!a.accepts({RequestId{}, SessionId{10}, LocalOutputId{19}, false}));
  CHECK(!a.replace({19, 30}));
  CHECK(a.replace({20, 30}));
  CHECK(!a.accepts({RequestId{}, SessionId{19}, LocalOutputId{}, false}));
  CHECK(a.accepts({RequestId{}, SessionId{20}, LocalOutputId{29}, false}));
}
