#include "native/service/observation_ledger.hpp"
#include <cstdio>
#include <cstdlib>
using Ledger = pal::shell::service::ObservationLedger;
using Code = Ledger::Code;
#define CHECK(x)                                                                                                                                               \
  do {                                                                                                                                                         \
    if(!(x)) {                                                                                                                                                 \
      std::fprintf(stderr, "observation ledger line %d: %s\n", __LINE__, #x);                                                                                  \
      std::abort();                                                                                                                                            \
    }                                                                                                                                                          \
  } while(false)
#if defined(__cpp_exceptions) || defined(__EXCEPTIONS)
#error "Observation ledger fixture requires disabled exceptions"
#endif
static pal::shell::domain::ObservationSnapshotInput snapshot(std::string status = "running", std::uint64_t elapsed = 10, std::uint64_t remaining = 90) {
  namespace d = pal::shell::domain;
  d::ObservationSnapshotInput value;
  value.fields[static_cast<std::size_t>(d::ObservationField::session)].value = std::uint64_t{7};
  value.fields[static_cast<std::size_t>(d::ObservationField::status)].value = std::move(status);
  value.fields[static_cast<std::size_t>(d::ObservationField::deadline)].value = std::int64_t{1};
  value.elapsed = pal::shell::contract::Duration{elapsed};
  value.remaining = pal::shell::contract::Duration{remaining};
  return value;
}
static void snapshots() {
  auto owner = std::make_unique<Ledger>();
  auto first = owner->capture("7", snapshot());
  CHECK(first.code == Code::ok && first.generation == 1);
  CHECK(owner->matches_snapshot("7", snapshot()).code == Code::missing);
  CHECK(owner->capture("7", snapshot()).code == Code::refused);
  CHECK(owner->publish_capture(first.value).code == Code::ok);
  CHECK(owner->matches_snapshot("7", snapshot()).code == Code::ok);
  auto clock = owner->capture("7", snapshot("running", 11, 89));
  CHECK(clock.code == Code::ok && clock.generation == 1);
  CHECK(owner->publish_capture(clock.value).code == Code::ok);
  auto bytes = snapshot("running", 11, 89);
  bytes.order.bytes.stdout_bytes = pal::shell::contract::ByteCursor{4};
  bytes.order.sequence = pal::shell::contract::EventSequence{1};
  auto grown = owner->capture("7", bytes);
  CHECK(grown.code == Code::ok && grown.generation == 1);
  CHECK(owner->publish_capture(grown.value).code == Code::ok);
  CHECK(owner->capture("7", snapshot()).code == Code::covered);
  auto terminal = bytes;
  terminal.fields[static_cast<std::size_t>(pal::shell::domain::ObservationField::status)].value = std::string("exited");
  auto settled = owner->capture("7", terminal);
  CHECK(settled.code == Code::ok && settled.generation == 2);
  CHECK(owner->discard_capture(settled.value).code == Code::ok);
  CHECK(owner->matches_snapshot("7", bytes).code == Code::ok);
  auto accepted = owner->capture("7", terminal);
  CHECK(accepted.code == Code::ok && accepted.generation == 2 && accepted.value != settled.value);
  CHECK(owner->publish_capture(settled.value).code == Code::missing);
  CHECK(owner->publish_capture(accepted.value).code == Code::ok);
  CHECK(owner->capture("7", bytes).code == Code::covered);
  auto explicit_null = terminal;
  explicit_null.fields[static_cast<std::size_t>(pal::shell::domain::ObservationField::returncode)].value = nullptr;
  auto presence = owner->capture("7", explicit_null);
  CHECK(presence.code == Code::ok && presence.generation == 3);
  CHECK(owner->publish_capture(presence.value).code == Code::ok);
  CHECK(owner->matches_snapshot("7", terminal).code == Code::refused);
  auto overflow = snapshot("running", std::numeric_limits<std::uint64_t>::max(), 1);
  CHECK(owner->capture("other", std::move(overflow)).code == Code::invalid);
  CHECK(owner->forget("7").code == Code::ok);
  auto renewed = owner->capture("7", snapshot());
  CHECK(renewed.code == Code::ok && renewed.generation == 1);
  CHECK(owner->publish_capture(accepted.value).code == Code::missing);
  CHECK(owner->discard_capture(renewed.value).code == Code::ok);
  for(std::size_t i = 0; i < Ledger::capacity; ++i) {
    auto prepared = owner->capture(std::to_string(i), snapshot());
    CHECK(prepared.code == Code::ok && prepared.generation == 1);
    CHECK(owner->publish_capture(prepared.value).code == Code::ok);
  }
  CHECK(owner->capture("full", snapshot()).code == Code::full);
  CHECK(owner->forget("0").code == Code::ok);
  auto recovered = owner->capture("recovered", snapshot());
  CHECK(recovered.code == Code::ok);
  CHECK(owner->close().code == Code::ok);
  CHECK(owner->publish_capture(recovered.value).code == Code::closed);
}
static void policy_matrix() {
  namespace s = pal::shell::service;
  auto owner = std::make_unique<Ledger>();
  std::uint64_t sequence = 0;
  for(unsigned flags = 0; flags < 32; ++flags)
    for(bool retained_terminal : {false, true})
      for(bool observed_terminal : {false, true}) {
        s::SessionPatch input;
        auto flag = [&](s::SessionField field, bool value) {
          auto i = static_cast<std::size_t>(field);
          input.present[i] = true;
          input.values[i] = s::SessionValue::flag(value);
        };
        flag(s::SessionField::committed, flags & 1);
        flag(s::SessionField::transient, flags & 2);
        flag(s::SessionField::watching, flags & 4);
        flag(s::SessionField::output_failure, flags & 8);
        auto watch = static_cast<std::size_t>(s::SessionField::watch);
        input.present[watch] = true;
        input.values[watch].kind = s::SessionValue::Kind::number;
        input.values[watch].number = bool(flags & 16);
        auto status = static_cast<std::size_t>(s::SessionField::status);
        input.present[status] = true;
        input.values[status].kind = s::SessionValue::Kind::text;
        std::string_view state = retained_terminal ? "exited" : "running";
        input.values[status].size = state.size();
        std::memcpy(input.values[status].text.data(), state.data(), state.size());
        auto prepared = owner->session_prepare("7", input);
        CHECK(prepared.code == Code::ok && owner->session_publish(prepared.value).code == Code::ok);
        ++sequence;
        auto offered = owner->offer("7", "epoch:7", std::to_string(sequence), sequence, 1, 4, 0, 0, observed_terminal);
        CHECK(offered.code == Code::ok && owner->prepared(offered.value).code == Code::ok);
        bool expected = (flags & 1) && !(flags & 2) && (flags & 4) && !(flags & 8) && !(flags & 16) && (!retained_terminal || observed_terminal);
        auto claim = owner->claim(offered.value);
        CHECK((claim.code == Code::ok) == expected);
        CHECK(owner->retire(offered.value).code == Code::ok);
      }
  CHECK(owner->close().code == Code::ok);
}
static void work_admission() {
  namespace s = pal::shell::service;
  auto owner = std::make_unique<Ledger>();
  s::SessionPatch patch;
  auto committed = static_cast<std::size_t>(s::SessionField::committed);
  auto watch = static_cast<std::size_t>(s::SessionField::watch);
  patch.present[committed] = true;
  patch.values[committed] = s::SessionValue::flag(true);
  patch.present[watch] = true;
  patch.values[watch].kind = s::SessionValue::Kind::number;
  patch.values[watch].number = 3;
  auto session = owner->session_prepare("7", patch);
  CHECK(session.code == Code::ok && owner->session_publish(session.value).code == Code::ok);
  auto refresh = owner->work_begin("7", false, 0);
  CHECK(refresh.code == Code::ok && owner->work_begin("7", false, 0).code == Code::refused);
  CHECK(owner->work_start(refresh.value).code == Code::ok);
  CHECK(owner->work_start(refresh.value).code == Code::ok);
  CHECK(owner->work_abort(refresh.value).code == Code::refused);
  CHECK(owner->work_finish(refresh.value).code == Code::ok && owner->work_start(refresh.value).code == Code::missing);
  auto event = owner->offer("7", "epoch:7", "work-event", 1, 1, 4, 0, 3, false);
  auto prepare = owner->work_begin("7", true, event.value);
  CHECK(prepare.code == Code::ok && prepare.generation == event.value && owner->ready().value == 0);
  CHECK(owner->work_begin("7", true, event.value).code == Code::refused);
  CHECK(owner->work_start(prepare.value).code == Code::ok);
  refresh = owner->work_begin("7", false, 0);
  CHECK(refresh.code == Code::ok);
  s::SessionPatch newer;
  newer.present[watch] = true;
  newer.values[watch].kind = s::SessionValue::Kind::number;
  newer.values[watch].number = 4;
  CHECK(owner->session_update(session.value, newer).code == Code::ok);
  CHECK(owner->work_start(refresh.value).code == Code::covered);
  CHECK(owner->work_finish(refresh.value).code == Code::covered);
  CHECK(owner->work_finish(prepare.value).code == Code::covered && owner->ready().value == 0);
  auto current = owner->offer("7", "epoch:7", "current-work-event", 2, 1, 8, 0, 4, false);
  prepare = owner->work_begin("7", true, current.value);
  CHECK(prepare.code == Code::ok && owner->work_start(prepare.value).code == Code::ok);
  CHECK(owner->work_finish(prepare.value).code == Code::ok);
  CHECK(owner->prepared(current.value).code == Code::ok && owner->ready().value == 1);
  auto claim = owner->claim(current.value);
  CHECK(claim.code == Code::ok && owner->ready().value == 0);
  CHECK(owner->release(current.value, claim.generation).code == Code::ok && owner->ready().value == 1);
  CHECK(owner->cover("7", "epoch:7", 2).code == Code::ok && owner->ready().value == 0);
  refresh = owner->work_begin("7", false, 0);
  CHECK(refresh.code == Code::ok);
  auto replacement = owner->session_prepare("7", patch);
  CHECK(owner->session_publish(replacement.value).code == Code::ok);
  CHECK(owner->work_start(refresh.value).code == Code::missing && owner->work_finish(refresh.value).code == Code::missing);
  auto fresh = owner->work_begin("7", false, 0);
  CHECK(fresh.code == Code::ok && fresh.value != refresh.value);
  CHECK(owner->work_abort(fresh.value).code == Code::covered);
  CHECK(owner->work_start(fresh.value).code == Code::missing);
  s::SessionPatch terminal;
  auto status = static_cast<std::size_t>(s::SessionField::status);
  terminal.present[status] = true;
  terminal.values[status].kind = s::SessionValue::Kind::text;
  terminal.values[status].size = 6;
  std::memcpy(terminal.values[status].text.data(), "exited", 6);
  auto withdrawn = owner->work_begin("7", false, 0);
  CHECK(owner->session_update(replacement.value, terminal).code == Code::ok);
  CHECK(owner->work_start(withdrawn.value).code == Code::covered && owner->work_finish(withdrawn.value).code == Code::covered);
  auto parallel = owner->session_prepare("8", patch);
  CHECK(owner->session_publish(parallel.value).code == Code::ok);
  auto in_flight = owner->work_begin("8", false, 0);
  CHECK(owner->work_start(in_flight.value).code == Code::ok);
  CHECK(owner->session_update(parallel.value, terminal).code == Code::ok);
  CHECK(owner->work_finish(in_flight.value).code == Code::ok);
  CHECK(owner->close().code == Code::ok);
}
int main() {
  work_admission();
  policy_matrix();
  snapshots();
  auto ledger = std::make_unique<Ledger>();
  pal::shell::service::SessionPatch policy;
  policy.present[static_cast<std::size_t>(pal::shell::service::SessionField::committed)] = true;
  policy.values[static_cast<std::size_t>(pal::shell::service::SessionField::committed)] = pal::shell::service::SessionValue::flag(true);
  for(auto key : {"7", "8"}) {
    auto session = ledger->session_prepare(key, policy);
    CHECK(session.code == Code::ok);
    CHECK(ledger->session_publish(session.value).code == Code::ok);
  }
  auto one = ledger->offer("7", "epoch:7", "one", 0, 1, 4, 0);
  CHECK(one.code == Code::ok);
  CHECK(ledger->offer("7", "epoch:7", "one", 0, 8, 4, 0).value == one.value);
  CHECK(ledger->offer("7", "epoch:7", "one", 0, 1, 5, 0).code == Code::conflict);
  CHECK(ledger->offer("other", "epoch:7", "other", 1, 1, 4, 0).code == Code::conflict);
  CHECK(ledger->claim(one.value).code == Code::refused);
  CHECK(ledger->prepared(one.value).code == Code::ok);
  auto old = ledger->claim(one.value);
  CHECK(old.code == Code::ok && old.generation == 1);
  auto newer = ledger->offer("7", "epoch:7", "two", 1, 2, 8, 0);
  CHECK(ledger->prepared(newer.value).code == Code::ok);
  CHECK(ledger->claim(newer.value).code == Code::refused);
  CHECK(ledger->frontier("epoch:7").code == Code::missing);
  CHECK(ledger->release(one.value, old.generation).code == Code::ok);
  auto fresh = ledger->claim(one.value);
  CHECK(fresh.code == Code::ok && fresh.generation == 2);
  CHECK(ledger->finish(one.value, old.generation, true).code == Code::stale_claim);
  CHECK(ledger->acknowledge(one.value, fresh.generation).code == Code::refused);
  CHECK(ledger->frontier("epoch:7").code == Code::missing);
  CHECK(ledger->finish(one.value, fresh.generation, true).code == Code::ok);
  CHECK(ledger->frontier("epoch:7").code == Code::ok && ledger->frontier("epoch:7").value == 0);
  CHECK(ledger->retire(one.value).code == Code::refused);
  CHECK(ledger->acknowledge(one.value, fresh.generation).code == Code::ok);
  CHECK(ledger->retire(one.value).code == Code::ok);
  CHECK(ledger->finish(one.value, fresh.generation, true).code == Code::missing);
  auto failed = ledger->claim(newer.value);
  CHECK(failed.code == Code::ok);
  CHECK(ledger->finish(newer.value, failed.generation, false).code == Code::ok);
  CHECK(ledger->frontier("epoch:7").value == 0);
  CHECK(ledger->eligible(newer.value, false, true).code == Code::refused);
  CHECK(ledger->acknowledge(newer.value, failed.generation).code == Code::refused);
  CHECK(ledger->retire(newer.value).code == Code::ok);
  auto without_output = ledger->offer("7", "epoch:7", "without-output", 2, 3, 9, 0);
  CHECK(ledger->prepared(without_output.value).code == Code::ok);
  auto logical = ledger->claim(without_output.value);
  CHECK(ledger->finish(without_output.value, logical.generation, false, true).code == Code::ok);
  CHECK(ledger->frontier("epoch:7").value == 2);
  CHECK(ledger->acknowledge(without_output.value, logical.generation).code == Code::refused);
  CHECK(ledger->retire(without_output.value).code == Code::ok);
  CHECK(ledger->cover("7", "epoch:7", 5).value == 5);
  CHECK(ledger->offer("7", "epoch:7", "covered", 4, 3, 99, 0).code == Code::covered);
  auto future = ledger->offer("7", "epoch:7", "future", 6, 3, 99, 0);
  CHECK(future.code == Code::ok);
  CHECK(ledger->forget("7").code == Code::ok && ledger->coverage_count().value == 0);
  CHECK(ledger->prepared(future.value).code == Code::missing);
  auto reused = ledger->offer("7", "new:7", "new", 1, 1, 1, 0);
  CHECK(reused.code == Code::ok && reused.value != future.value);
  CHECK(ledger->retire(reused.value).code == Code::ok);
  for(std::size_t i = 0; i < Ledger::capacity; ++i) {
    auto event = ledger->offer("7", "new:7", std::to_string(i), i, 1, i, 0);
    CHECK(event.code == Code::ok);
  }
  CHECK(ledger->offer("8", "new:8", "full", 0, 1, 0, 0).code == Code::full);
  CHECK(ledger->forget("7").code == Code::ok);
  CHECK(ledger->offer("8", "new:8", "after-full", 0, 1, 0, 0).code == Code::ok);
  CHECK(ledger->close().code == Code::ok);
  CHECK(ledger->offer("8", "new:8", "closed", 0, 1, 0, 0).code == Code::closed);
  CHECK(ledger->prepared(0).code == Code::closed);
  std::puts("native observation: exact claims, L1 frontiers, failed output, ACK, capacity and retirement passed");
}
