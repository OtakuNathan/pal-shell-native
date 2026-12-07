#include "native/service/hub_sidecar.hpp"
#include "native/service/standalone_worker.hpp"
#include <algorithm>
#include <cassert>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <sys/socket.h>
#include <unistd.h>

using namespace pal::shell;
namespace wire = contract::wire_projection;
namespace sw = service::standalone_worker;
namespace hs = service::hub_sidecar;

int main() {
  char tmpl1[] = "/tmp/pal-shell-hub1-XXXXXX";
  char tmpl2[] = "/tmp/pal-shell-hub2-XXXXXX";
  std::string out_dir1(::mkdtemp(tmpl1));
  std::string out_dir2(::mkdtemp(tmpl2));

  int fds1[2] = {-1, -1};
  int fds2[2] = {-1, -1};
  assert(::socketpair(AF_UNIX, SOCK_STREAM, 0, fds1) == 0);
  assert(::socketpair(AF_UNIX, SOCK_STREAM, 0, fds2) == 0);

  uv_loop_t loop{};
  assert(uv_loop_init(&loop) == 0);
  {
    flux_foundry::uv_executor executor(std::nothrow, &loop, 256);
    assert(executor.error() == 0);

    auto worker1 = std::make_unique<sw::Worker>(&loop, &executor, fds1[1], "epoch-e2e-1", std::string(32, 'H'), out_dir1);
    assert(worker1->ready());

    hs::Sidecar hub(&loop, &executor);
    assert(hub.register_target({1, "gpu-box", "gpu", "worker-1", "bind-gpu", false}, "epoch-e2e-1", fds1[0]) == 0);
    assert(hub.freeze());
    assert(hub.generation(1) == 1);

    // 1. Resolve target by shortcut and reject stale binding
    const auto resolved = hub.resolve_alias("gpu");
    assert(resolved.ok && resolved.target == 1 && resolved.binding == "bind-gpu");
    assert(!hub.submit(1, "wrong-binding", {{"", "op-bad"}, "printf x", "", {}, false, 1000, {}}, nullptr));
    assert(hub.active_requests(1) == 0);

    // 2. End-to-end HubSidecar -> Portal Typed RPC -> StandaloneWorker (Real Engine)
    bool submit_done = false;
    std::uint64_t oid = 0;
    assert(hub.submit(1, "bind-gpu", {{"", "op-hub-1"}, "printf 'hub-ok\\n'", "", {}, false, 5000, {}}, [&](portal::async_result<wire::QueryWire> res) {
      assert(bool(res.value));
      assert(res.value->state == static_cast<std::uint8_t>(wire::QueryState::complete));
      assert(res.value->snapshot.present);
      assert(res.value->snapshot.value.exit_status.present && res.value->snapshot.value.exit_status.value == 0);
      oid = res.value->snapshot.value.identity.session;
      assert(oid > 0);
      submit_done = true;
    }));
    while(!submit_done && uv_loop_alive(&loop)) (void)uv_run(&loop, UV_RUN_ONCE);
    assert(submit_done);
    assert(hub.active_requests(1) == 0);

    // ReadOutput + ReleaseOutput through HubSidecar
    bool read_done = false;
    assert(hub.read_output(1, oid, 0, 0, 4096, [&](portal::async_result<wire::OutputReadReplyWire> res) {
      assert(bool(res.value) && res.value->chunk.present && res.value->chunk.value.bytes == "hub-ok\n");
      read_done = true;
    }));
    while(!read_done && uv_loop_alive(&loop)) (void)uv_run(&loop, UV_RUN_ONCE);
    assert(read_done);

    bool rel_done = false;
    assert(hub.release_output(1, oid, [&](portal::async_result<wire::ReceiptWire> res) {
      assert(bool(res.value) && !res.value->failure.present);
      rel_done = true;
    }));
    while(!rel_done && uv_loop_alive(&loop)) (void)uv_run(&loop, UV_RUN_ONCE);
    assert(rel_done);

    // 3. In-flight cancellation + late reply absorption (zero double-callback!)
    int cancel_callbacks = 0;
    bool got_cancel_err = false;
    assert(
        hub.submit(1, "bind-gpu", {{"", "op-hub-cancel"}, "sleep 0.15; printf late", "", {}, false, 5000, {}}, [&](portal::async_result<wire::QueryWire> res) {
          ++cancel_callbacks;
          if(!bool(res.value) && res.error.code == std::make_error_code(std::errc::operation_canceled)) { got_cancel_err = true; }
        }));
    // Flush write so worker receives the request, then cancel immediately before worker replies!
    (void)uv_run(&loop, UV_RUN_NOWAIT);
    assert(hub.cancel_operation(1, "op-hub-cancel"));
    assert(cancel_callbacks == 1 && got_cancel_err);
    assert(hub.active_requests(1) == 0);
    // RemoteGate must have recorded unknown outcome for the cancelled in-flight op!
    auto st_cancel = hub.gate_status(1);
    assert(st_cancel.has_value() && st_cancel->has_work);
    assert(std::find(st_cancel->reasons.begin(), st_cancel->reasons.end(), "unknown") != st_cancel->reasons.end());

    // Wait for worker1's late reply to arrive and confirm HubSidecar absorbs it cleanly
    for(int i = 0; i < 60 && hub.absorbed_late_replies(1) == 0; ++i) {
      ::usleep(10000);
      (void)uv_run(&loop, UV_RUN_NOWAIT);
    }
    assert(hub.absorbed_late_replies(1) >= 1);
    assert(cancel_callbacks == 1); // Strictly single callback!

    // 4. Mid-flight abrupt disconnect -> transport error + unknown outcome on RemoteGate
    bool disc_done = false;
    bool disc_err = false;
    assert(hub.submit(1, "bind-gpu", {{"", "op-hub-disc"}, "sleep 30", "", {}, false, 5000, {}}, [&](portal::async_result<wire::QueryWire> res) {
      disc_err = !bool(res.value) && bool(res.error.code);
      disc_done = true;
    }));
    (void)uv_run(&loop, UV_RUN_NOWAIT);
    // Abruptly sever the peer link mid-flight before worker1 can reply!
    assert(::shutdown(fds1[1], SHUT_RDWR) == 0);
    while(!disc_done && uv_loop_alive(&loop)) (void)uv_run(&loop, UV_RUN_ONCE);
    assert(disc_done);
    assert(disc_err);
    worker1->stop_and_join();
    worker1.reset();
    assert(hub.active_requests(1) == 0);
    auto st_disc = hub.gate_status(1);
    assert(st_disc.has_value() && st_disc->has_work);
    assert(std::find(st_disc->reasons.begin(), st_disc->reasons.end(), "unknown") != st_disc->reasons.end());

    // 5. Reconnect target with new worker2 + new epoch & generation
    auto worker2 = std::make_unique<sw::Worker>(&loop, &executor, fds2[1], "epoch-e2e-2", std::string(32, 'J'), out_dir2);
    assert(worker2->ready());
    assert(hub.reconnect_target(1, "epoch-e2e-2", fds2[0]));
    assert(hub.generation(1) >= 2);
    // Old epoch submission must be rejected immediately!
    assert(!hub.submit(1, "bind-gpu", {{"epoch-e2e-1", "op-stale-ep"}, "printf no", "", {}, false, 1000, {}}, nullptr));

    // Fresh submission on new generation succeeds!
    bool reconn_done = false;
    std::uint64_t oid2 = 0;
    assert(hub.submit(1, "bind-gpu", {{"epoch-e2e-2", "op-hub-2"}, "printf 'reconnected\\n'", "", {}, false, 5000, {}},
                      [&](portal::async_result<wire::QueryWire> res) {
                        assert(bool(res.value) && res.value->snapshot.present && res.value->snapshot.value.exit_status.value == 0);
                        oid2 = res.value->snapshot.value.identity.session;
                        reconn_done = true;
                      }));
    while(!reconn_done && uv_loop_alive(&loop)) (void)uv_run(&loop, UV_RUN_ONCE);
    assert(reconn_done && oid2 > 0);

    bool rel2 = false;
    assert(hub.release_output(1, oid2, [&](portal::async_result<wire::ReceiptWire> res) {
      assert(bool(res.value) && !res.value->failure.present);
      rel2 = true;
    }));
    while(!rel2 && uv_loop_alive(&loop)) (void)uv_run(&loop, UV_RUN_ONCE);
    assert(rel2);

    hub.close_all();
    worker2->stop_and_join();
    worker2.reset();
    executor.close();
    while(uv_loop_alive(&loop)) (void)uv_run(&loop, UV_RUN_ONCE);
  }
  assert(uv_loop_close(&loop) == 0);
  std::error_code ec;
  std::filesystem::remove_all(out_dir1, ec);
  std::filesystem::remove_all(out_dir2, ec);
  return 0;
}
