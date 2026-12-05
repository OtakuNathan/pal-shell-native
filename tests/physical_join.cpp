#include "native/domain/physical_join.hpp"
#include <cstdlib>
using pal::shell::domain::PhysicalJoin;
#define CHECK(x)                                                                                                                                               \
  do {                                                                                                                                                         \
    if(!(x)) std::abort();                                                                                                                                     \
  } while(false)
int main() {
  PhysicalJoin a;
  CHECK(!a.unpin());
  CHECK(a.pin() && a.pin());
  CHECK(a.outstanding() == 2);
  CHECK(a.retire() && !a.joined());
  CHECK(!a.pin() && !a.retire());
  CHECK(a.unpin() && !a.joined());
  CHECK(a.unpin() && a.joined());
  CHECK(!a.unpin() && !a.pin());
  PhysicalJoin b;
  CHECK(b.retire() && b.joined());
  PhysicalJoin c;
  CHECK(c.pin() && c.unpin() && !c.joined());
  CHECK(c.pin() && c.retire() && c.unpin() && c.joined());
}
