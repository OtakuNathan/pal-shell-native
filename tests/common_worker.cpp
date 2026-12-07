#include "native/service/common_worker.hpp"
#include <cassert>
#include <string>

int main() {
  using namespace pal::shell::service::common_worker;
  using pal::shell::contract::ProcessState;

  // 1. Verify RFC 4231 Test Case 2 for HMAC-SHA256 ("Jefe" / "what do ya want for nothing?")
  {
    const auto mac = crypto::hmac_sha256("Jefe", "what do ya want for nothing?");
    static constexpr std::uint8_t expected[32] = {0x5b, 0xdc, 0xc1, 0x46, 0xbf, 0x60, 0x75, 0x4e, 0x6a, 0x04, 0x24, 0x26, 0x08, 0x95, 0x75, 0xc7,
                                                  0x5a, 0x00, 0x3f, 0x08, 0x9d, 0x27, 0x39, 0x83, 0x9d, 0xec, 0x58, 0xb9, 0x64, 0xec, 0x38, 0x43};
    assert(crypto::constant_time_equal(mac.data(), expected, 32));
  }

  // 2. Service lifecycle (Jacquard ShellCommonWorker) & snapshot proofs
  Service worker("epoch-1234", std::string(32, 'K'), 1024, 2048, 8);
  assert(!worker.draining());
  assert(!worker.closed());
  assert(worker.active_ops() == 0);
  assert(worker.next_request_id() == 1);
  assert(worker.next_request_id() == 2);

  // Snapshot signing & verification
  const auto snap = worker.sign_snapshot("tok-abc", 123, 45);
  assert(!snap.empty());
  const auto verified = worker.verify_snapshot(snap);
  assert(verified.ok);
  assert(verified.token == "tok-abc");
  assert(verified.stdout_total == 123);
  assert(verified.stderr_total == 45);

  // Tampered snapshot rejected
  std::string tampered = snap;
  tampered[0] = (tampered[0] == 'A') ? 'B' : 'A';
  assert(!worker.verify_snapshot(tampered).ok);

  // Different epoch/key rejected
  Service other("epoch-9999", std::string(32, 'K'), 1024, 2048, 8);
  assert(!other.verify_snapshot(snap).ok);

  // 3. Draining blocks new admission while active op settles
  assert(worker.admit_active_op());
  assert(worker.active_ops() == 1);
  assert(worker.set_draining(true));
  assert(worker.draining());
  assert(!worker.admit_active_op());
  assert(worker.admit_operation("op-blocked", "fp") == -1);
  assert(worker.set_draining(false));
  assert(!worker.draining());

  // 4. Unified operation + reservation + output + event + retire
  const std::string fp(64, 'a');
  assert(worker.admit_operation("op-1", fp) == 0);
  assert(worker.reserve_output("op-1"));
  assert(worker.reserved_bytes() == 1024);
  const auto tok = worker.observe_output(10, ProcessState::running, R"({"status":"running"})", "tok-10");
  assert(tok == "tok-10");
  assert(worker.publish_event(10, ProcessState::exited, true, R"({"status":"exited"})", "op-1"));
  const auto page = worker.events_page(0, 16);
  assert(page.size() == 1);
  (void)worker.retire_output("tok-10");
  assert(worker.events_page(0, 16).empty());

  // 5. No early close while active_ops > 0
  assert(worker.begin_close());
  assert(worker.closed());
  assert(!worker.fully_closed());
  assert(!worker.finish_close());
  assert(worker.settle_active_op());
  assert(worker.active_ops() == 0);
  assert(worker.finish_close());
  assert(worker.fully_closed());

  // 6. Shared submit / session validation parity
  assert(validate_submit({"printf hi", "", false, false, 0, true, 1000, false, 0, true, false}).ok);
  assert(!validate_submit({"", "", false, false, 0, false, 0, false, 0, true, false}).ok);
  assert(validate_submit({"cat", "", true, true, 5, false, 0, false, 0, true, false}).code == "stdin_pty_conflict");
  assert(validate_submit({"cat", "", false, true, 1048577, false, 0, false, 0, true, false}).code == "invalid_stdin");
  assert(validate_session({1, "extend", false, 0, true, 1000, false, 0, false, 0, true, true}).code == "deadline_not_extendable");
  assert(validate_session({1, "read", true, 500, false, 0, false, 0, false, 0, false, true}).ok);
  assert(validate_session({1, "read", true, 500, false, 0, false, 0, false, 0, false, false}).code == "invalid_session");
  return 0;
}
