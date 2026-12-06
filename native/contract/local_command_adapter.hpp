#pragma once
#include "runtime.h"
#include "local_wire_generated.h"
namespace pal::shell::contract {
class LocalCommandAdapter {
public:
  explicit LocalCommandAdapter(portal::pal_shell::Engine& engine) : engine_(engine) {}
  std::string submit(LocalCommand c) {
    const auto& op = c.operation;
    const auto q = c.request;
    const auto s = c.session;
    if(!q || q <= last_request_) return "invalid or repeated native request id";
    last_request_ = q;
    if(op == "run" && c.authorized) return "local privileged execution must use the configured authenticated worker";
    auto admission = [&]() -> std::optional<portal::pal_shell::EngineAdmission> {
      if(op == "run") {
        std::optional<std::string> input;
        if(c.has_stdin) input = std::move(c.stdin);
        return engine_.try_launch(q, std::move(c.shell), std::move(c.text), std::move(c.cwd),
                                  c.tty, c.wait, c.timeout, 0, 0, false, std::move(input));
      }
      if(op == "read") return engine_.try_read(q, s, c.wait);
      if(op == "watch") return engine_.try_watch(q, s, c.wait, c.timeout);
      if(op == "extend") return engine_.try_extend(q, s, c.timeout);
      if(op == "unwatch") return engine_.try_unwatch(q, s);
      if(op == "write") return engine_.try_write(q, s, std::move(c.text));
      if(op == "resize") return engine_.try_resize(q, s, c.rows, c.columns);
      if(op == "terminate") return engine_.try_terminate(q, s);
      if(op == "release") return engine_.try_release(q, s);
      if(op == "release_output") return engine_.try_release_output(q, s);
      if(op == "acknowledge") return engine_.try_acknowledge(q, s, c.terminal);
      if(op == "cancel_request") return engine_.try_cancel_request(q, s);
      if(op == "acquire_write") return engine_.try_acquire_write(q);
      if(op == "release_write") return engine_.try_release_write(q, s);
      return std::nullopt;
    }();
    if(!admission) return "unknown local engine operation";
    if(admission->accepted()) return {};
    // Preserve the historical allocation diagnostic at this wire boundary.
    if(auto failure = std::get_if<LaunchResourceFailure>(&admission->result());
       failure && *failure == LaunchResourceFailure::allocation) return "std::bad_alloc";
    return std::string(admission->diagnostic());
  }

private:
  portal::pal_shell::Engine& engine_;
  portal::pal_shell::id_t last_request_ = 0;
};

}
