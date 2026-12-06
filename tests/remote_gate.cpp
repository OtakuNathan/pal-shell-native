#include "native/service/remote_gate.hpp"
#include <cstdlib>
using Gate = pal::shell::service::RemoteGate;
#define CHECK(x) do { if(!(x)) std::abort(); } while(false)
int main() {
  Gate gate;
  Gate::Record record{"op", "old", Gate::Kind::execution};
  record.hold = true;
  CHECK(gate.claim(record).created);
  CHECK(!gate.claim(record).created);
  gate.snapshot({"foreign", "out", "old", 1, Gate::Event::terminal}, "old");
  CHECK(gate.operations().at("op").phase == Gate::Phase::submitting);
  gate.snapshot({"op", "out", "old", 1, Gate::Event::terminal}, "old");
  CHECK(gate.operations().at("op").phase == Gate::Phase::delivery);
  gate.snapshot({"op", "other", "old", 2, Gate::Event::running}, "old");
  CHECK(gate.operations().at("op").output == "out");
  gate.release("out", "new");
  CHECK(gate.operations().size() == 1);
  gate.release("out", "old");
  CHECK(gate.operations().empty() && gate.retired().contains("op"));
  gate.restore(record);
  CHECK(gate.operations().empty() && gate.claim(record).error == Gate::Error::retired);
  Gate::Record control{"control", "old", Gate::Kind::control};
  control.session = 1;
  CHECK(gate.claim(control, true).created && gate.busy("old", 1));
  control.session = 2;
  CHECK(gate.claim(control, true).error == Gate::Error::conflict);
  gate.snapshot({"op", "out", "old", 1, Gate::Event::terminal}, "old");
  CHECK(gate.operations().at("control").phase == Gate::Phase::submitting);
  gate.connected("new");
  CHECK(gate.operations().at("control").phase == Gate::Phase::unknown);
  CHECK(gate.failed("control", true, "old") == Gate::Error::none);
  CHECK(gate.operations().contains("control"));
  Gate privilege;
  Gate::Record prepared{"p", "old", Gate::Kind::privileged};
  CHECK(privilege.claim(prepared).created);
  CHECK(privilege.sign("p", "old").error == Gate::Error::approval);
  CHECK(privilege.result("p", "old", Gate::Event::approval, false, {"", "", "old"}, false) == Gate::Error::none);
  CHECK(privilege.sign("p", "old").created);
  CHECK(privilege.failed("p", false, "old") == Gate::Error::none);
  privilege.advance("p", Gate::Event::cancel_unsigned);
  CHECK(privilege.operations().at("p").phase == Gate::Phase::unknown);
  Gate fresh;
  Gate::Record injected{"fresh", "old", Gate::Kind::execution, Gate::Phase::delivery, 99, "unconfirmed"};
  CHECK(fresh.claim(injected).created);
  CHECK(fresh.operations().at("fresh").phase == Gate::Phase::submitting);
  CHECK(fresh.operations().at("fresh").session == 0 && fresh.operations().at("fresh").output.empty());
  Gate isolated;
  CHECK(!isolated.status().has_work && isolated.retired().empty());
}
