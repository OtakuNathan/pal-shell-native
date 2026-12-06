#include "native/service/observation_ledger.hpp"
#include <cstdio>
#include <cstdlib>
using Ledger = pal::shell::service::ObservationLedger;
using Code = Ledger::Code;
using Input = pal::shell::service::PendingInput;
using Action = pal::shell::service::PendingAction;
#define CHECK(x)                                                                                                                                               \
  do {                                                                                                                                                         \
    if(!(x)) {                                                                                                                                                 \
      std::fprintf(stderr, "pending output line %d: %s\n", __LINE__, #x);                                                                                      \
      std::abort();                                                                                                                                            \
    }                                                                                                                                                          \
  } while(false)
#if defined(__cpp_exceptions) || defined(__EXCEPTIONS)
#error "Pending output business fixture requires disabled exceptions"
#endif
int main() {
  auto owner = std::make_unique<Ledger>();
  using F = Ledger::Outputs;
  Input raw;
  raw.target = 1;
  raw.out = 5;
  raw.epoch.value = std::string("epoch");
  raw.output.value = std::string("output");
  auto insert = [&](std::string call, Input facts, unsigned flags = F::covers, std::string recovery = "", std::string turn = "turn") {
    auto receipt = owner->pending_prepare(std::move(call), std::move(turn), std::move(recovery), std::move(facts), flags);
    CHECK(receipt.code == Code::ok && owner->pending_publish(receipt.value).code == Code::ok);
    return receipt.value;
  };
  auto first = insert("first", raw);
  CHECK(owner->pending_commit(first).value == static_cast<unsigned>(Action::wait));
  CHECK(owner->pending_work(false, 0).value == 3);
  CHECK(owner->pending_work(true, 2).value == 0);
  CHECK(owner->pending_reserve(first, 5).code == Code::ok);
  auto second = insert("second", raw);
  CHECK(owner->pending_reserve(second, 9).code == Code::full); // First read is still suspended, before a host raw DTO exists.
  CHECK(owner->pending_reserve(second, 10).code == Code::ok);
  auto candidate = owner->pending_prepare("first", "turn", "", raw, F::prepared | F::covers);
  CHECK(candidate.code == Code::ok && owner->pending_flags(first).code == Code::ok);
  CHECK(owner->pending_discard(candidate.value).code == Code::ok);
  CHECK(owner->pending_publish(candidate.value).code == Code::missing && owner->pending_flags(first).code == Code::ok);
  auto replacement = insert("first", raw);
  CHECK(owner->pending_mark(first, F::failed).code == Code::missing);
  CHECK(owner->pending_reserve(replacement, 9).code == Code::full);
  CHECK(owner->pending_erase(second).code == Code::ok);
  CHECK(owner->pending_reserve(replacement, 5).code == Code::ok);
  CHECK(owner->pending_mark(replacement, F::failed).code == Code::ok);
  CHECK(owner->pending_commit(replacement).value == static_cast<unsigned>(Action::failure));
  CHECK(owner->pending_work(false, 0).value == 1);
  auto other_target = raw;
  other_target.target = 2;
  auto other_epoch = raw;
  other_epoch.epoch.value = std::string("other");
  auto target = insert("target", other_target, F::covers | F::failed | F::delivered);
  auto epoch = insert("epoch", other_epoch, F::covers | F::failed | F::delivered);
  auto newest = insert("newest", raw, F::covers | F::failed);
  CHECK(owner->pending_commit(newest).value == static_cast<unsigned>(Action::failure));
  CHECK(owner->pending_flags(replacement).code == Code::missing);
  CHECK(owner->pending_flags(target).code == Code::ok && owner->pending_flags(epoch).code == Code::ok);
  CHECK(owner->pending_matching(raw, true).value == 1);
  CHECK(owner->pending_flags(target).code == Code::ok && owner->pending_flags(epoch).code == Code::ok);
  auto reader = insert("reader", raw, F::borrowed | F::prepared, "target", "side");
  CHECK(owner->pending_commit(reader).value == static_cast<unsigned>(Action::borrowed));
  CHECK(owner->pending_flags(reader).code == Code::missing && owner->pending_flags(target).code == Code::ok);
  auto chain = insert("chain", raw, F::borrowed | F::prepared, "tail", "side");
  auto tail = insert("tail", raw, F::borrowed | F::failed, "chain", "side");
  CHECK(owner->pending_commit(chain).value == static_cast<unsigned>(Action::borrowed));
  CHECK(owner->pending_flags(chain).code == Code::missing && owner->pending_flags(tail).code == Code::missing);
  auto supplied = insert("supplied", raw);
  CHECK(owner->pending_mark(supplied, F::raw).code == Code::ok);
  auto downloading = insert("downloading", raw);
  CHECK(owner->pending_reserve(downloading, 9).code == Code::full);
  auto diagnostic_raw = raw;
  diagnostic_raw.out = 1;
  auto diagnostic = insert("diagnostic", diagnostic_raw, F::failed);
  CHECK(owner->pending_mark(diagnostic, F::raw).code == Code::ok);
  CHECK(owner->pending_erase(supplied).code == Code::ok);
  CHECK(owner->pending_reserve(downloading, 5).code == Code::ok);
  CHECK(owner->pending_erase(downloading).code == Code::ok);
  pal::shell::service::SessionPatch policy;
  auto session = owner->session_prepare("7", policy);
  CHECK(owner->session_publish(session.value).code == Code::ok);
  raw.session = 7;
  raw.sequence = 3;
  auto live = insert("live", raw, F::prepared | F::covers);
  CHECK(owner->pending_commit(live).value == (64 | static_cast<unsigned>(Action::live)));
  CHECK(owner->pending_flags(live).code == Code::missing);
  CHECK(owner->session_get(session.value, "committed").value.truth());
  CHECK(owner->session_get(session.value, "output_offsets").value.number == 5);
  CHECK(owner->frontier("local:7").value == 3);
  raw.terminal = true;
  auto terminal = insert("terminal", raw, F::prepared | F::covers);
  CHECK(owner->pending_commit(terminal).value == (64 | static_cast<unsigned>(Action::terminal)));
  CHECK(owner->session_get(session.value, "terminal_delivered").value.truth());
  CHECK(owner->pending_flags(terminal).value & F::delivered);
  auto late = insert("late", raw, F::prepared | F::covers);
  auto rebound = owner->session_prepare("7", policy);
  CHECK(owner->session_publish(rebound.value).code == Code::ok);
  CHECK(owner->pending_commit(late).value == static_cast<unsigned>(Action::terminal));
  CHECK(owner->session_get(rebound.value, "committed").receipt.code == Code::missing);
  raw.out = std::numeric_limits<std::uint64_t>::max();
  raw.err = 1;
  CHECK(owner->pending_prepare("overflow", "", "", raw, 0).code == Code::invalid);
  CHECK(owner->close().code == Code::ok && owner->pending_commit(terminal).code == Code::closed);
  owner = std::make_unique<Ledger>();
  raw = Input{};
  for(std::size_t i = 0; i < Ledger::capacity; ++i) insert(std::to_string(i), raw);
  CHECK(owner->pending_prepare("full", "turn", "", raw, 0).code == Code::full);
  CHECK(owner->pending_work(false, 0).generation == Ledger::capacity);
  auto reclaimed = owner->pending_prepare("0", "turn", "", raw, F::prepared);
  CHECK(reclaimed.code == Code::ok && owner->pending_publish(reclaimed.value).code == Code::ok);
  CHECK(owner->pending_commit(reclaimed.value).value == static_cast<unsigned>(Action::state));
  insert("recovered", raw);
  CHECK(owner->pending_work(false, 0).generation == Ledger::capacity);
  CHECK(owner->close().code == Code::ok);
  std::puts("native pending output decisions verified");
}
