#include "native/service/operation_index.hpp"
#include <cstdlib>
using Index = pal::shell::service::OperationIndex;
#define CHECK(x) do { if(!(x)) std::abort(); } while(false)
int main() {
  using A = Index::Admission;
  const std::string first(64, 'a'), second(64, 'b');
  Index owner(1);
  CHECK(owner.valid() && owner.count() == 0);
  CHECK(!owner.fingerprint("op", owner.generation("op")));
  CHECK(owner.admit("op", first) == A::created);
  CHECK(owner.admit("op", first) == A::replay);
  CHECK(owner.admit("op", second) == A::conflict);
  CHECK(owner.admit("next", second) == A::capacity);
  CHECK(owner.fingerprint("op", owner.generation("op")) == first && owner.count() == 1);
  CHECK(!owner.forget_unsubmitted("missing", 0));
  const auto retired = owner.generation("op");
  CHECK(owner.forget_unsubmitted("op", owner.generation("op")));
  CHECK(!owner.forget_unsubmitted("op", owner.generation("op")) && !owner.fingerprint("op", owner.generation("op")));
  CHECK(owner.admit("op", second) == A::created);
  CHECK(owner.generation("op") != retired && !owner.fingerprint("op", retired));
  CHECK(!owner.forget_unsubmitted("op", retired));
  CHECK(owner.admit("", first) == A::invalid);
  CHECK(owner.admit(std::string(129, 'x'), first) == A::invalid);
  CHECK(owner.admit(std::string("a\0b", 3), first) == A::invalid);
  CHECK(owner.admit("op", std::string(64, 'g')) == A::invalid);
  CHECK(owner.admit("op", "short") == A::invalid);
  CHECK(owner.fingerprint("op", owner.generation("op")) == second && owner.count() == 1);
  Index another_epoch(1);
  CHECK(another_epoch.admit("op", first) == A::created);
  Index invalid(0);
  CHECK(!invalid.valid() && invalid.admit("op", first) == A::capacity);
}
