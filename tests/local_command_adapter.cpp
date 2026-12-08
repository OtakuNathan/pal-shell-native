#include "native/contract/local_command_adapter.hpp"
#include <cstdlib>
#include <latch>
using namespace portal::pal_shell;
using pal::shell::contract::LocalCommandAdapter;
#define CHECK(x)                                                                                                                                               \
  do {                                                                                                                                                         \
    if(!(x)) std::abort();                                                                                                                                     \
  } while(false)
int main() {
  auto created = Engine::create(1);
  auto engine_owner = std::move(std::get<std::unique_ptr<Engine>>(created));
  LocalCommandAdapter adapter(lease::access::make_rw(*engine_owner));
  LocalCommand command;
  command.operation = "read";
  CHECK(adapter.submit(command) == "invalid or repeated native request id");
  command.request = 1;
  CHECK(adapter.submit(command) == "bind a callback before submitting work");
  CHECK(adapter.submit(command) == "invalid or repeated native request id");
  command.request = 2;
  command.operation = "run";
  command.authorized = true;
  CHECK(adapter.submit(command) == "local privileged execution must use the configured authenticated worker");
  command.request = 3;
  command.authorized = false;
  command.operation = "unknown";
  CHECK(adapter.submit(command) == "unknown local engine operation");
  command.request = 4;
  command.operation = "read";
  command.wait = -1;
  CHECK(adapter.submit(command) == "negative wait budget");
  std::latch completed{1};
  int events = 0;
  CHECK(adapter.bind([&](const Event& event) {
    CHECK(event.request == 5 && event.status == "exited" && event.returncode == 7);
    ++events;
    completed.count_down();
  }) == EngineBindOutcome::bound);
  command.request = 5;
  command.operation = "run";
  command.shell = "/bin/sh";
  command.text = "read value; test \"$value\" = fixture || exit 9; exit 7";
  command.stdin = "fixture\n";
  command.has_stdin = true;
  command.wait = 5000;
  CHECK(adapter.submit(command).empty());
  CHECK(adapter.submit(command) == "invalid or repeated native request id");
  completed.wait();
  CHECK(adapter.close() == EngineCloseOutcome::closed);
  CHECK(events == 1);
  command.request = 6;
  command.operation = "terminate";
  CHECK(adapter.submit(command) == "shell runtime is closed");
}
