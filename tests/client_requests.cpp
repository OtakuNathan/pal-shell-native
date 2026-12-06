#include "native/service/client_requests.hpp"
#include <cstdlib>
#include <memory>
using Owner = pal::shell::service::ClientRequests<std::unique_ptr<int>>;
#define CHECK(x) do { if(!(x)) std::abort(); } while(false)
int main() {
  using A = Owner::Admission;
  using C = Owner::Classification;
  Owner owner(2);
  auto first = owner.begin(true, std::make_unique<int>(1));
  CHECK(first.result == A::accepted && first.identity.id == 0 && first.identity.generation == 1);
  CHECK(owner.available(true) == A::legacy_busy);
  CHECK(owner.classify(0) == C::waiting && owner.classify(10) == C::unexpected);
  CHECK(owner.complete(first.identity) && !owner.complete(first.identity));
  CHECK(owner.classify(0) == C::completed);
  CHECK(**owner.finish(first.identity) == 1 && !owner.finish(first.identity));
  auto second = owner.begin(true, std::make_unique<int>(2));
  CHECK(second.identity.id == 0 && second.identity.generation == 2);
  CHECK(!owner.finish(first.identity) && !owner.complete(first.identity));
  CHECK(owner.classify(0) == C::waiting);
  auto third = owner.begin(false, std::make_unique<int>(3));
  CHECK(third.identity.id == 3 && owner.count() == 2 && owner.available(false) == A::capacity);
  CHECK(owner.complete(third.identity) && owner.available(false) == A::capacity);
  CHECK(owner.classify(2) == C::expired && owner.classify(4) == C::unexpected);
  auto snapshot = owner.snapshot();
  CHECK(snapshot.count == 2 && snapshot.ids[0].generation == 2 && snapshot.ids[1].id == 3);
  owner.retire(); owner.retire();
  CHECK(owner.closed() && owner.available(false) == A::closed);
  CHECK(owner.finish(third.identity) && owner.finish(second.identity) && owner.count() == 0);
  CHECK(owner.classify(3) == C::expired);
  Owner exhausted(32, std::numeric_limits<Owner::Id>::max() - 1);
  const auto last = exhausted.begin(false, std::make_unique<int>(4));
  CHECK(last.identity.id == std::numeric_limits<Owner::Id>::max());
  CHECK(exhausted.finish(last.identity) && exhausted.available(true) == A::exhausted);
  Owner disabled(0), invalid(33);
  CHECK(disabled.available(false) == A::capacity && invalid.available(false) == A::capacity);
  Owner full;
  for(int i = 0; i < 32; ++i) CHECK(full.begin(false, std::make_unique<int>(i)).result == A::accepted);
  CHECK(full.snapshot().count == 32 && full.available(false) == A::capacity);
  full.clear(); full.clear();
  CHECK(full.count() == 0 && full.closed());
}
