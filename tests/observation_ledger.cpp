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
int main() {
  auto ledger = std::make_unique<Ledger>();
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
