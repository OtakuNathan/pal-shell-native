#include "native/service/worker_outputs.hpp"
#include <cstdlib>
using Outputs = pal::shell::service::WorkerOutputs;
using pal::shell::contract::LocalOutputId;
using pal::shell::contract::ProcessState;
#define CHECK(x) do { if(!(x)) std::abort(); } while(false)
int main() {
  using Result = Outputs::Observation;
  Outputs outputs;
  outputs.associate(LocalOutputId{0}, "no-output");
  outputs.associate(LocalOutputId{1}, "operation");
  CHECK(outputs.count() == 0 && !outputs.known(LocalOutputId{1}));
  CHECK(outputs.execution(LocalOutputId{0}) == "no-output");
  CHECK(outputs.observe(LocalOutputId{}, ProcessState::running, "bad", "zero") == Result::invalid_output);
  CHECK(outputs.observe(LocalOutputId{1}, ProcessState::running, "bad", "") == Result::invalid_token);
  CHECK(outputs.observe(LocalOutputId{1}, ProcessState::running, "running", "one") == Result::updated);
  CHECK(outputs.count() == 1 && outputs.active() == 1);
  CHECK(outputs.observe(LocalOutputId{1}, pal::shell::contract::ControlStatus::input_accepted,
                        "input receipt", "ignored") == Result::updated);
  CHECK(outputs.get("one")->payload == "input receipt" && outputs.active() == 1);
  CHECK(outputs.observe(LocalOutputId{2}, ProcessState::running, "collision", "one") == Result::token_conflict);
  CHECK(!outputs.known(LocalOutputId{2}) && outputs.count() == 1);
  CHECK(outputs.observe(LocalOutputId{1}, ProcessState::exited, "terminal", "ignored") == Result::updated);
  CHECK(outputs.token(LocalOutputId{1}) == "one" && outputs.active() == 0);
  CHECK(outputs.observe(LocalOutputId{1}, ProcessState::running, "late", "other") == Result::preserved_terminal);
  CHECK(outputs.get("one")->payload == "terminal");
  auto copy = outputs.get("one");
  copy->payload = "external";
  CHECK(outputs.get("one")->payload == "terminal");
  CHECK(outputs.observe(LocalOutputId{1}, ProcessState::exited, "final", "other") == Result::updated);
  CHECK(outputs.get("one")->payload == "final");
  CHECK(outputs.retire("one") == "operation");
  CHECK(outputs.count() == 0 && !outputs.known(LocalOutputId{1}));
  CHECK(outputs.execution(LocalOutputId{1}).empty() && !outputs.get("one"));
  CHECK(outputs.retire("one").empty());
  Outputs other;
  CHECK(other.execution(LocalOutputId{0}).empty());
}
