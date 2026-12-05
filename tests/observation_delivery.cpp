#include "native/domain/observation_delivery.hpp"
#include <cstdlib>
using namespace pal::shell::domain;
#define CHECK(x)                                                                                                                                               \
  do {                                                                                                                                                         \
    if(!(x)) std::abort();                                                                                                                                     \
  } while(false)
int main() {
  using State = ObservationDelivery::State;
  constexpr auto ok = DeliveryCode::applied;
  ObservationCapture capture{EventSequence{2}, DeliveryRevision{5}, {ByteCursor{99}, ByteCursor{11}}};
  ObservationDelivery event(capture);
  CHECK(!event.claim());
  auto stale = capture;
  stale.revision = DeliveryRevision{4};
  CHECK(event.prepared(stale) == DeliveryCode::stale_preparation);
  CHECK(event.prepared(capture) == ok);
  auto first = event.claim();
  CHECK(first && !event.claim());
  CHECK(event.abandon(*first) == ok);
  auto second = event.claim();
  CHECK(second && first->generation != second->generation);
  CHECK(event.committed(*first, true) == DeliveryCode::stale_claim);
  CHECK(event.acknowledge(*second) == DeliveryCode::refused);
  CHECK(event.committed(*second, true) == ok);
  CHECK(event.event_covered() && event.delivered().stdout_bytes == ByteCursor{99});
  CHECK(event.committed(*second, true) == DeliveryCode::refused);
  CHECK(event.acknowledge(*first) == DeliveryCode::stale_claim);
  CHECK(event.acknowledge(*second) == ok);
  CHECK(event.acknowledge(*second) == DeliveryCode::refused);
  CHECK(event.state() == State::Acknowledged && event.acknowledged());
  ObservationDelivery failed(capture);
  CHECK(failed.prepared(capture) == ok);
  auto claim = failed.claim();
  CHECK(claim && failed.committed(*claim, false) == ok);
  CHECK(failed.event_covered() && failed.delivered().stdout_bytes == ByteCursor{});
  CHECK(failed.acknowledge(*claim) == DeliveryCode::refused);
  CHECK(failed.retire());
  CHECK(!failed.claim());
  ObservationDelivery replaced(capture);
  CHECK(replaced.prepared(capture) == ok);
  auto retired = replaced.claim();
  CHECK(retired && replaced.retire());
  CHECK(replaced.committed(*retired, true) == DeliveryCode::refused);
  CHECK(!replaced.event_covered());
}
