#include "native/service/slot_requests.hpp"
#include <cstdlib>
using Owner = pal::shell::service::SlotRequests;
#define CHECK(x) do { if(!(x)) std::abort(); } while(false)
int main() {
  using A = Owner::Admission;
  Owner owner(1, 2);
  auto a = owner.begin("a", true).id, b = owner.begin("b", true).id;
  CHECK(a && b > a && owner.begin("a", true).result == Owner::Begin::duplicate);
  CHECK(owner.claim_session(a, std::nullopt, 1));
  CHECK(!owner.claim_session(b, std::nullopt, 1));
  CHECK(owner.claim_session(b, "new", 1));
  CHECK(owner.admit(a) == A::granted && owner.acknowledge(a));
  CHECK(!owner.acknowledge(a) && owner.admit(a) == A::invalid);
  CHECK(owner.admit(b) == A::queued);
  auto c = owner.begin("c", true).id, d = owner.begin("d", true).id;
  CHECK(owner.admit(c) == A::queued && owner.admit(d) == A::capacity);
  CHECK(owner.finish(d) == 0);
  CHECK(owner.finish(a) == b && owner.active() == 1);
  CHECK(owner.cancel_permit(b) == c && owner.active() == 1);
  CHECK(owner.begin("b", true).result == Owner::Begin::duplicate); // guard outlives permit
  CHECK(owner.finish(b) == 0 && owner.finish(c) == 0 && owner.active() == 0);
  auto replacement = owner.begin("a", true).id;
  CHECK(replacement > d && owner.claim_session(replacement, std::nullopt, 1));
  CHECK(owner.finish(a) == 0); // stale cleanup cannot steal replacement's guards
  CHECK(owner.begin("a", true).result == Owner::Begin::duplicate);
  CHECK(owner.finish(replacement) == 0 && owner.count() == 0);
  CHECK(owner.sessions().empty() && owner.operations().empty());

  Owner closing(1, 2);
  a = closing.begin("", false).id; b = closing.begin("", false).id;
  CHECK(closing.admit(a) == A::granted && closing.acknowledge(a));
  CHECK(closing.admit(b) == A::queued && closing.finish(a) == b);
  CHECK(closing.close().empty() && closing.acknowledge(b)); // prior grant survives close
  CHECK(closing.finish(b) == 0 && closing.active() == 0);
  c = closing.begin("", false).id;
  CHECK(closing.admit(c) == A::closed && closing.finish(c) == 0);
  CHECK(closing.count() == 0);

  Owner rejection(0, 2);
  a = rejection.begin("a", true).id; b = rejection.begin("b", true).id;
  CHECK(rejection.admit(b) == A::queued && rejection.admit(a) == A::queued);
  const auto first = rejection.close();
  CHECK(first.size() == 2 && first[0] == b && first[1] == a);
  CHECK(rejection.queued().empty() && rejection.close() == first);
  CHECK(rejection.finish(b) == 0 && rejection.close() == std::vector<Owner::Id>{a});
  CHECK(rejection.finish(a) == 0 && rejection.close().empty());
  CHECK(rejection.count() == 0);

  Owner resized(2, 1);
  a = resized.begin("", false).id; b = resized.begin("", false).id; c = resized.begin("", false).id;
  CHECK(resized.admit(a) == A::granted && resized.acknowledge(a));
  CHECK(resized.admit(b) == A::granted && resized.acknowledge(b));
  CHECK(resized.admit(c) == A::queued);
  resized.capacity(0);
  CHECK(resized.finish(a) == c && resized.active() == 2); // original budget shrink semantics
  CHECK(resized.finish(b) == 0 && resized.finish(c) == 0 && resized.count() == 0);
}
