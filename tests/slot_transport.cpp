#include "native/service/slot_transport.hpp"
#include <cstdlib>
#include <memory>
using Value = std::unique_ptr<int>;
using Owner = pal::shell::service::SlotTransport<Value, Value>;
#define CHECK(x) do { if(!(x)) std::abort(); } while(false)
int main() {
  using S = Owner::State;
  Owner owner;
  CHECK(owner.state() == S::Closed && owner.generation() == 0 && owner.publishable());
  CHECK(owner.publish(std::make_unique<int>(1)) && owner.generation() == 1);
  CHECK(!owner.publish(std::make_unique<int>(2)));
  const auto first = owner.acquire(std::make_unique<int>(1)).identity;
  const auto second = owner.acquire(std::make_unique<int>(2)).identity;
  CHECK(owner.begin(first) && owner.begin(second));
  CHECK(!owner.begin(first) && !owner.release(first, true).removed);
  CHECK(owner.inflight(1) == 2 && owner.force(1) && !owner.force(1));
  CHECK(!owner.start_close(1) && !owner.settle(1, true));
  CHECK(!owner.begin(first) && owner.interrupts().count == 2);
  owner.acknowledge_interrupt(first); owner.acknowledge_interrupt(second);
  CHECK(owner.interrupts().count == 0);
  CHECK(owner.end(second) && owner.release(second, true).removed);
  CHECK(owner.end(first) && !owner.end(first));
  CHECK(owner.start_close(1) && !owner.start_close(1) && owner.state() == S::Joining);
  CHECK(owner.settle(1, true) && !owner.resource() && owner.state() == S::Closed);
  CHECK(owner.publish(std::make_unique<int>(3)) && owner.generation() == 2);
  CHECK(!owner.force(1) && !owner.settle(1, true) && !owner.start_close(1));
  CHECK(owner.release(first, false).removed && !owner.release(first, false).removed);
  CHECK(owner.state() == S::Open && **owner.resource() == 3);
  const auto third = owner.acquire(std::make_unique<int>(3)).identity;
  CHECK(third.id > second.id && third.generation == 2);
  const auto fourth = owner.acquire(std::make_unique<int>(4)).identity;
  CHECK(owner.begin(third) && owner.end(third));
  auto release = owner.release(third, false);
  CHECK(release.removed && !release.close_claimed && owner.state() == S::Retiring);
  CHECK(!owner.begin(fourth) && owner.interrupts().count == 1);
  CHECK(owner.available() == Owner::Admission::unavailable);
  release = owner.release(fourth, true);
  CHECK(release.close_claimed && owner.state() == S::Closing);
  CHECK(owner.start_close(2) && owner.settle(2, true) && owner.count() == 0);

  Owner quarantined;
  CHECK(quarantined.publish(std::make_unique<int>(4)));
  const auto active = quarantined.acquire(std::make_unique<int>(4)).identity;
  CHECK(quarantined.begin(active) && quarantined.force(1));
  CHECK(!quarantined.start_close(1) && quarantined.settle(1, false));
  CHECK(quarantined.state() == S::Quarantined && quarantined.resource());
  CHECK(!quarantined.publishable() && !quarantined.force(1) && !quarantined.start_close(1));
  CHECK(quarantined.end(active) && quarantined.release(active, true).removed);
  CHECK(!quarantined.settle(1, true) && quarantined.resource());

  Owner detached;
  CHECK(detached.publish(std::make_unique<int>(5)));
  detached.detach(); detached.detach();
  CHECK(detached.detached() && detached.available() == Owner::Admission::unavailable);
  CHECK(detached.force(1) && detached.start_close(1) && detached.settle(1, true));
  CHECK(!detached.publishable() && !detached.publish(std::make_unique<int>(6)));

  Owner full;
  CHECK(full.publish(std::make_unique<int>(6)));
  for(int i = 0; i < 32; ++i) CHECK(full.acquire(std::make_unique<int>(i)).result == Owner::Admission::accepted);
  CHECK(full.available() == Owner::Admission::capacity && full.force(1));
  CHECK(full.interrupts().count == 32 && full.start_close(1) && full.settle(1, true));
  for(Owner::Id i = 1; i <= 32; ++i) CHECK(full.release({i, 1}, false).removed);
  CHECK(full.count() == 0);
  const auto max = std::numeric_limits<Owner::Id>::max();
  Owner exhausted(max - 1, max - 1);
  CHECK(exhausted.publish(std::make_unique<int>(7)));
  const auto last = exhausted.acquire(std::make_unique<int>(7)).identity;
  CHECK(last.id == max && last.generation == max);
  CHECK(exhausted.available() == Owner::Admission::exhausted);
  CHECK(exhausted.release(last, false).close_claimed);
  CHECK(exhausted.start_close(max) && exhausted.settle(max, true) && !exhausted.publishable());
}
