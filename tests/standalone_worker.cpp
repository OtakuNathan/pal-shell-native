#include "native/service/standalone_worker.hpp"
#include "native/service/typed_rpc_transport.hpp"
#include <cassert>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <sys/socket.h>
#include <unistd.h>

using namespace pal::shell;
namespace wire = contract::wire_projection;
namespace trpc = service::typed_rpc_transport;
namespace sw = service::standalone_worker;
namespace w = portal::wire;
namespace rpc = portal::typed_rpc;

template <class Method, class... Args>
static typename Method::result_type call_sync(uv_loop_t* loop, lease::access::exclusive_access<trpc::Transport> client_rw, Args&&... args) {
  bool done = false;
  std::optional<typename Method::result_type> out;
  auto sub = client_rw.write([&](trpc::Transport& client) noexcept {
    return client.invoke<Method>(
        w::limits{},
        [&](portal::async_result<typename Method::result_type> res) mutable {
          assert(bool(res.value));
          out.emplace(std::move(*res.value));
          done = true;
        },
        std::forward<Args>(args)...);
  });
  assert(sub.accepted);
  while(!done && uv_loop_alive(loop)) (void)uv_run(loop, UV_RUN_ONCE);
  assert(done);
  assert(out.has_value());
  return std::move(*out);
}

int main() {
  char tmpl[] = "/tmp/pal-shell-sw-XXXXXX";
  char* dir = ::mkdtemp(tmpl);
  assert(dir != nullptr);
  const std::string out_dir(dir);

  int fds[2] = {-1, -1};
  assert(::socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);

  uv_loop_t loop{};
  assert(uv_loop_init(&loop) == 0);
  {
    flux_foundry::uv_executor executor(std::nothrow, &loop, 256);
    assert(executor.error() == 0);

    sw::Worker worker(&loop, &executor, fds[1], "epoch-standalone", std::string(32, 'S'), out_dir);
    assert(worker.ready());
    trpc::Transport client(&loop, &executor, fds[0]);
    assert(client.open());

    // 1. Real foreground command: stdout, stderr, non-zero exit code 7
    {
      auto reply = call_sync<wire::Submit>(
          &loop, lease::access::make_rw(client),
          wire::SubmitWire{{"epoch-standalone", "op-fg-1"}, "printf 'hello-stdout\\n'; printf 'hello-stderr\\n' >&2; exit 7", "", {}, false, 5000, {}});
      assert(reply.state == static_cast<std::uint8_t>(wire::QueryState::complete));
      assert(reply.snapshot.present);
      auto const& snap = reply.snapshot.value;
      assert(snap.state == static_cast<std::uint8_t>(contract::ProcessState::exited));
      assert(snap.exit_status.present && snap.exit_status.value == 7);
      assert(snap.stdout_bytes == 13);
      assert(snap.stderr_bytes == 13);
      assert(worker.reserved_bytes() == 8u * 1024u * 1024u);

      const std::uint64_t oid = snap.identity.session;
      assert(oid > 0);

      // ReadOutput stdout + stderr via real Engine async uv_fs_read
      auto out_chunk = call_sync<wire::ReadOutput>(&loop, lease::access::make_rw(client),
                                                   wire::ReadOutputWire{{"epoch-standalone", w::option<std::uint64_t>{true, oid}, {}}, 0, 0, 4096});
      assert(out_chunk.chunk.present && out_chunk.chunk.value.bytes == "hello-stdout\n" && out_chunk.chunk.value.eof);

      auto err_chunk = call_sync<wire::ReadOutput>(&loop, lease::access::make_rw(client),
                                                   wire::ReadOutputWire{{"epoch-standalone", w::option<std::uint64_t>{true, oid}, {}}, 1, 0, 4096});
      assert(err_chunk.chunk.present && err_chunk.chunk.value.bytes == "hello-stderr\n" && err_chunk.chunk.value.eof);

      // Query + idempotent replay + conflict rejection
      auto q = call_sync<wire::Query>(&loop, lease::access::make_rw(client), wire::OperationWire{"epoch-standalone", "op-fg-1"});
      assert(q.state == static_cast<std::uint8_t>(wire::QueryState::complete));
      assert(q.snapshot.present && q.snapshot.value.exit_status.value == 7);

      auto replay = call_sync<wire::Submit>(
          &loop, lease::access::make_rw(client),
          wire::SubmitWire{{"epoch-standalone", "op-fg-1"}, "printf 'hello-stdout\\n'; printf 'hello-stderr\\n' >&2; exit 7", "", {}, false, 5000, {}});
      assert(replay.snapshot.present && replay.snapshot.value.identity.session == oid);

      auto conflict = call_sync<wire::Submit>(&loop, lease::access::make_rw(client),
                                              wire::SubmitWire{{"epoch-standalone", "op-fg-1"}, "printf different", "", {}, false, 5000, {}});
      assert(conflict.state == static_cast<std::uint8_t>(wire::QueryState::failed));
      assert(conflict.failure.present && conflict.failure.value.code == "operation_conflict");

      auto stdin_conflict = call_sync<wire::Submit>(&loop, lease::access::make_rw(client),
                                                    wire::SubmitWire{{"epoch-standalone", "op-fg-1"},
                                                                     "printf 'hello-stdout\\n'; printf 'hello-stderr\\n' >&2; exit 7",
                                                                     "",
                                                                     {true, "different input"},
                                                                     false,
                                                                     5000,
                                                                     {}});
      assert(stdin_conflict.failure.present && stdin_conflict.failure.value.code == "operation_conflict");

      // ReleaseOutput frees Engine files and CommonWorker reservation
      auto rel =
          call_sync<wire::ReleaseOutput>(&loop, lease::access::make_rw(client), wire::OutputWire{"epoch-standalone", w::option<std::uint64_t>{true, oid}, {}});
      assert(!rel.failure.present);
      assert(worker.reserved_bytes() == 0);
    }

    // 2. Real stdin command
    {
      auto reply = call_sync<wire::Submit>(
          &loop, lease::access::make_rw(client),
          wire::SubmitWire{{"epoch-standalone", "op-stdin-1"}, "cat", "", w::option<std::string>{true, "from-typed-rpc\n"}, false, 5000, {}});
      assert(reply.state == static_cast<std::uint8_t>(wire::QueryState::complete));
      assert(reply.snapshot.present && reply.snapshot.value.exit_status.present && reply.snapshot.value.exit_status.value == 0);
      const auto oid = reply.snapshot.value.identity.session;
      auto chunk = call_sync<wire::ReadOutput>(&loop, lease::access::make_rw(client),
                                               wire::ReadOutputWire{{"epoch-standalone", w::option<std::uint64_t>{true, oid}, {}}, 0, 0, 4096});
      assert(chunk.chunk.present && chunk.chunk.value.bytes == "from-typed-rpc\n");
      auto rel =
          call_sync<wire::ReleaseOutput>(&loop, lease::access::make_rw(client), wire::OutputWire{"epoch-standalone", w::option<std::uint64_t>{true, oid}, {}});
      assert(!rel.failure.present);
      assert(worker.reserved_bytes() == 0);
    }

    // 3. Real background session + Observe/DeliveryReceipt/Extend/Watch/Unwatch/ReadSession/Terminate/ReadEvents/ReleaseSession/ReleaseOutput
    {
      auto reply = call_sync<wire::Submit>(
          &loop, lease::access::make_rw(client),
          wire::SubmitWire{{"epoch-standalone", "op-bg-1"}, "echo bg-start; sleep 30", "", {}, false, 100, w::option<std::uint32_t>{true, 60000}});
      assert(reply.state == static_cast<std::uint8_t>(wire::QueryState::complete));
      assert(reply.snapshot.present && reply.snapshot.value.state == static_cast<std::uint8_t>(contract::ProcessState::running));
      const auto sid = reply.snapshot.value.identity.session;
      assert(sid > 0);

      auto obs = call_sync<wire::Observe>(&loop, lease::access::make_rw(client), wire::SessionWire{"epoch-standalone", sid});
      assert(obs.snapshot.present && obs.snapshot.value.identity.session == sid);

      auto ack = call_sync<wire::DeliveryReceipt>(&loop, lease::access::make_rw(client),
                                                  wire::DeliveryWire{{"epoch-standalone", w::option<std::uint64_t>{true, sid}, {}}, 1, 1, 0, 0, 0});
      assert(!ack.failure.present);

      auto ext =
          call_sync<wire::Extend>(&loop, lease::access::make_rw(client), wire::ExtendWire{{{"epoch-standalone", "op-ext-1"}, {"epoch-standalone", sid}}, 5000});
      assert(ext.state == static_cast<std::uint8_t>(wire::QueryState::complete));

      auto watch = call_sync<wire::Watch>(&loop, lease::access::make_rw(client),
                                          wire::WatchWire{{{"epoch-standalone", "op-watch-1"}, {"epoch-standalone", sid}}, 50, 1000});
      assert(watch.state == static_cast<std::uint8_t>(wire::QueryState::complete));
      assert(watch.snapshot.present && watch.snapshot.value.watch >= 1);

      auto watch_replay = call_sync<wire::Watch>(&loop, lease::access::make_rw(client),
                                                 wire::WatchWire{{{"epoch-standalone", "op-watch-1"}, {"epoch-standalone", sid}}, 50, 1000});
      assert(watch_replay.snapshot.present && watch_replay.snapshot.value.watch == watch.snapshot.value.watch);
      auto current_watch = call_sync<wire::Observe>(&loop, lease::access::make_rw(client), wire::SessionWire{"epoch-standalone", sid});
      assert(current_watch.snapshot.present && current_watch.snapshot.value.watch == watch.snapshot.value.watch);
      auto watch_conflict = call_sync<wire::Watch>(&loop, lease::access::make_rw(client),
                                                   wire::WatchWire{{{"epoch-standalone", "op-watch-1"}, {"epoch-standalone", sid}}, 50, 2000});
      assert(watch_conflict.failure.present && watch_conflict.failure.value.code == "operation_conflict");
      auto watch_query = call_sync<wire::Query>(&loop, lease::access::make_rw(client), wire::OperationWire{"epoch-standalone", "op-watch-1"});
      assert(watch_query.snapshot.present && watch_query.snapshot.value.watch == watch.snapshot.value.watch);

      auto unwatch = call_sync<wire::Unwatch>(&loop, lease::access::make_rw(client),
                                              wire::SessionControlWire{{"epoch-standalone", "op-unwatch-1"}, {"epoch-standalone", sid}});
      assert(unwatch.state == static_cast<std::uint8_t>(wire::QueryState::complete));

      auto rsnap = call_sync<wire::ReadSession>(&loop, lease::access::make_rw(client), wire::ReadSessionWire{{"epoch-standalone", sid}, 10});
      assert(rsnap.snapshot.present && rsnap.snapshot.value.identity.session == sid);

      auto term = call_sync<wire::Terminate>(&loop, lease::access::make_rw(client),
                                             wire::SessionControlWire{{"epoch-standalone", "op-term-1"}, {"epoch-standalone", sid}});
      assert(term.state == static_cast<std::uint8_t>(wire::QueryState::complete));

      // Wait until background session reaches terminal state
      bool settled = false;
      for(int i = 0; i < 40 && !settled; ++i) {
        auto rs = call_sync<wire::ReadSession>(&loop, lease::access::make_rw(client), wire::ReadSessionWire{{"epoch-standalone", sid}, 100});
        if(rs.snapshot.present && contract::terminal(static_cast<contract::ProcessState>(rs.snapshot.value.state))) settled = true;
      }
      assert(settled);

      auto evs = call_sync<wire::ReadEvents>(&loop, lease::access::make_rw(client), wire::EventCursorWire{"epoch-standalone", 0});
      assert(!evs.failure.present && !evs.observations.empty() && evs.cursor > 0);

      auto rels = call_sync<wire::ReleaseSession>(&loop, lease::access::make_rw(client),
                                                  wire::SessionControlWire{{"epoch-standalone", "op-rels-1"}, {"epoch-standalone", sid}});
      assert(rels.state == static_cast<std::uint8_t>(wire::QueryState::complete));

      auto relo =
          call_sync<wire::ReleaseOutput>(&loop, lease::access::make_rw(client), wire::OutputWire{"epoch-standalone", w::option<std::uint64_t>{true, sid}, {}});
      assert(!relo.failure.present);
      assert(worker.reserved_bytes() == 0);
    }

    // 4. Real PTY session: Resize + WriteInput + ReadOutput
    {
      auto reply = call_sync<wire::Submit>(&loop, lease::access::make_rw(client),
                                           wire::SubmitWire{{"epoch-standalone", "op-pty-1"},
                                                            "stty -echo; read line; printf 'got:%s\\n' \"$line\"",
                                                            "",
                                                            {},
                                                            true,
                                                            100,
                                                            w::option<std::uint32_t>{true, 10000}});
      assert(reply.state == static_cast<std::uint8_t>(wire::QueryState::complete));
      assert(reply.snapshot.present && reply.snapshot.value.state == static_cast<std::uint8_t>(contract::ProcessState::running));
      const auto sid = reply.snapshot.value.identity.session;

      auto rsz = call_sync<wire::Resize>(&loop, lease::access::make_rw(client),
                                         wire::ResizeWire{{{"epoch-standalone", "op-rsz-1"}, {"epoch-standalone", sid}}, 40, 120});
      assert(rsz.state == static_cast<std::uint8_t>(wire::QueryState::complete));

      auto wr = call_sync<wire::WriteInput>(&loop, lease::access::make_rw(client),
                                            wire::InputWire{{{"epoch-standalone", "op-wr-1"}, {"epoch-standalone", sid}}, "pong\n"});
      assert(wr.state == static_cast<std::uint8_t>(wire::QueryState::complete));

      bool exited = false;
      for(int i = 0; i < 40 && !exited; ++i) {
        auto rs = call_sync<wire::ReadSession>(&loop, lease::access::make_rw(client), wire::ReadSessionWire{{"epoch-standalone", sid}, 150});
        if(rs.snapshot.present && contract::terminal(static_cast<contract::ProcessState>(rs.snapshot.value.state))) exited = true;
      }
      assert(exited);

      auto chunk = call_sync<wire::ReadOutput>(&loop, lease::access::make_rw(client),
                                               wire::ReadOutputWire{{"epoch-standalone", w::option<std::uint64_t>{true, sid}, {}}, 0, 0, 4096});
      assert(chunk.chunk.present && chunk.chunk.value.bytes.find("got:pong") != std::string::npos);

      (void)call_sync<wire::ReleaseSession>(&loop, lease::access::make_rw(client),
                                            wire::SessionControlWire{{"epoch-standalone", "op-pty-rels"}, {"epoch-standalone", sid}});
      (void)call_sync<wire::ReleaseOutput>(&loop, lease::access::make_rw(client),
                                           wire::OutputWire{"epoch-standalone", w::option<std::uint64_t>{true, sid}, {}});
      assert(worker.reserved_bytes() == 0);
    }

    // 5. Draining rejects new submit cleanly via Jacquard ShellCommonWorker
    assert(worker.set_draining(true));
    auto drained =
        call_sync<wire::Submit>(&loop, lease::access::make_rw(client), wire::SubmitWire{{"epoch-standalone", "op-2"}, "printf nope", "", {}, false, 1000, {}});
    assert(drained.failure.present && drained.failure.value.code == "worker_draining");
    assert(worker.rejected_frames() == 0);

    // 6. Malformed typed RPC payload rejected fail-closed by WireDfa
    bool bad_done = false;
    assert(client
               .async_round_trip(rpc::bytes{0xff, 0xff, 0xff, 0xff},
                                 [&](rpc::bytes, portal::async_error err) noexcept {
                                   assert(bool(err.code));
                                   bad_done = true;
                                 })
               .accepted);
    while(!bad_done && uv_loop_alive(&loop)) (void)uv_run(&loop, UV_RUN_ONCE);
    assert(bad_done);
    assert(worker.rejected_frames() == 1);

    client.stop_and_join();
    worker.stop_and_join();
    executor.close();
    while(uv_loop_alive(&loop)) (void)uv_run(&loop, UV_RUN_ONCE);
  }
  assert(uv_loop_close(&loop) == 0);
  std::error_code ec;
  std::filesystem::remove_all(out_dir, ec);
  return 0;
}
