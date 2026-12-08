#include "native/service/hub_sidecar.hpp"
#include <array>
#include <cassert>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

using namespace pal::shell;
namespace wire = contract::wire_projection;
namespace auth = contract::auth_wire;
namespace hs = service::hub_sidecar;
namespace trpc = service::typed_rpc_transport;
namespace w = portal::wire;

int main(int argc, char** argv) {
  assert(argc == 2);
  const std::string worker_bin(argv[1]);

  char dir_tmpl[] = "/tmp/pal-shell-xproc-XXXXXX";
  std::string tmp_dir(::mkdtemp(dir_tmpl));
  const std::string sock_path = tmp_dir + "/worker.sock";
  const std::string out_dir = tmp_dir + "/out";
  std::filesystem::create_directories(out_dir);

  // 1. Generate real Ed25519 keypairs (authorized client + unauthorized attacker)
  auto client_kp = auth::ed25519_generate_keypair();
  auto bad_kp = auth::ed25519_generate_keypair();
  assert(client_kp.has_value() && bad_kp.has_value());
  auto const client_priv = client_kp->private_key;
  auto const client_pub = client_kp->public_key;
  auto const bad_priv = bad_kp->private_key;

  // Verify owner-private 0600 key file loading & symlink/permission rejection
  const std::string key_file = tmp_dir + "/client.key";
  {
    int kfd = ::open(key_file.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    assert(kfd >= 0);
    const std::string hex = auth::to_hex(client_priv.data(), client_priv.size()) + "\n";
    assert(::write(kfd, hex.data(), hex.size()) == static_cast<ssize_t>(hex.size()));
    ::close(kfd);
    auto loaded = auth::load_private_key_file(key_file);
    assert(loaded.has_value() && *loaded == client_priv);
    // Group-readable key file must be refused!
    assert(::chmod(key_file.c_str(), 0640) == 0);
    assert(!auth::load_private_key_file(key_file).has_value());
    assert(::chmod(key_file.c_str(), 0600) == 0);
  }

  const std::string client_spec = "pal-client-1:" + auth::to_hex(client_pub.data(), client_pub.size());
  const std::string worker_id = "worker-xproc-1";
  const std::string epoch = "0123456789abcdef0123456789abcdef";

  // 2. Spawn the real standalone C++ worker binary in its own OS process
  const pid_t pid = ::fork();
  assert(pid >= 0);
  if(pid == 0) {
    ::execl(worker_bin.c_str(), worker_bin.c_str(), "--socket", sock_path.c_str(), "--worker-id", worker_id.c_str(), "--epoch", epoch.c_str(), "--output-dir",
            out_dir.c_str(), "--client", client_spec.c_str(), static_cast<char*>(nullptr));
    ::_exit(127);
  }

  // Wait up to 3s for private 0600 Unix socket to appear
  bool sock_ready = false;
  for(int i = 0; i < 300; ++i) {
    struct stat st{};
    if(::stat(sock_path.c_str(), &st) == 0) {
      assert((st.st_mode & 0777) == 0600);
      sock_ready = true;
      break;
    }
    ::usleep(10000);
  }
  assert(sock_ready);

  uv_loop_t loop{};
  assert(uv_loop_init(&loop) == 0);
  {
    flux_foundry::uv_executor executor(std::nothrow, &loop, 256);
    assert(executor.error() == 0);

    // 3. Unauthenticated peer attempting Submit before Hello/Auth -> rejected fail-closed by WireDfa!
    {
      int raw_fd = hs::connect_unix_socket(sock_path);
      assert(raw_fd >= 0);
      trpc::Transport rogue(&loop, &executor, raw_fd);
      ::close(raw_fd);
      bool done = false;
      bool failed = false;
      assert(rogue
                 .invoke<wire::Submit>(
                     w::limits{},
                     [&](portal::async_result<wire::QueryWire> res) {
                       failed = !bool(res.value);
                       done = true;
                     },
                     wire::SubmitWire{{epoch, "op-rogue"}, "printf pwned", "", {}, false, 1000, {}})
                 .accepted);
      while(!done && uv_loop_alive(&loop)) (void)uv_run(&loop, UV_RUN_ONCE);
      assert(done && failed);
      rogue.stop_and_join();
    }

    // 4. Forged Ed25519 signature -> Hello succeeds, Authenticate fails fail-closed!
    {
      int bad_fd = hs::connect_unix_socket(sock_path);
      assert(bad_fd >= 0);
      hs::Sidecar bad_hub(&loop, &executor);
      assert(bad_hub.register_target({1, "xproc", "xp", worker_id, "bind-1", true}, "", bad_fd) == 0);
      ::close(bad_fd);
      assert(bad_hub.freeze());
      bool auth_done = false;
      bool auth_ok = true;
      std::string auth_err;
      assert(bad_hub.authenticate_target(1, hs::AuthCredentials{worker_id, "pal-client-1", bad_priv}, [&](bool ok, std::string err) {
        auth_ok = ok;
        auth_err = std::move(err);
        auth_done = true;
      }));
      while(!auth_done && uv_loop_alive(&loop)) (void)uv_run(&loop, UV_RUN_ONCE);
      assert(auth_done && !auth_ok && !auth_err.empty());
      bad_hub.close_all();
    }

    // 5. Authorized HubSidecar over real Unix socket: Hello -> Ed25519 Auth -> Submit -> ReadOutput -> ReleaseOutput
    {
      int good_fd = hs::connect_unix_socket(sock_path);
      assert(good_fd >= 0);
      hs::Sidecar hub(&loop, &executor);
      assert(hub.register_target({1, "xproc", "xp", worker_id, "bind-1", true}, "", good_fd) == 0);
      ::close(good_fd);
      assert(hub.freeze());

      bool auth_done = false;
      bool auth_ok = false;
      assert(hub.authenticate_target(1, hs::AuthCredentials{worker_id, "pal-client-1", client_priv}, [&](bool ok, std::string) {
        auth_ok = ok;
        auth_done = true;
      }));
      while(!auth_done && uv_loop_alive(&loop)) (void)uv_run(&loop, UV_RUN_ONCE);
      assert(auth_done && auth_ok);

      bool submit_done = false;
      std::uint64_t oid = 0;
      wire::SnapshotWire snapshot;
      assert(hub.submit(1, "bind-1", {{"", "op-xproc-1"}, "printf 'cross-proc-ok\\n'; exit 3", "", {}, false, 5000, {}},
                        [&](portal::async_result<wire::QueryWire> res) {
                          assert(bool(res.value));
                          assert(res.value->state == static_cast<std::uint8_t>(wire::QueryState::complete));
                          assert(res.value->snapshot.present);
                          assert(res.value->snapshot.value.exit_status.present && res.value->snapshot.value.exit_status.value == 3);
                          snapshot = res.value->snapshot.value;
                          oid = snapshot.identity.session;
                          submit_done = true;
                        }));
      while(!submit_done && uv_loop_alive(&loop)) (void)uv_run(&loop, UV_RUN_ONCE);
      assert(submit_done && oid > 0);

      bool read_done = false;
      assert(hub.send_simple<wire::ReadOutput>(1, wire::ReadOutputWire{{hub.epoch(1), {true, oid}, {}}, 0, 0, 4096, snapshot.proof},
                                               [&](portal::async_result<wire::OutputReadReplyWire> res) {
                                                 assert(bool(res.value) && res.value->chunk.present && res.value->chunk.value.bytes == "cross-proc-ok\n");
                                                 read_done = true;
                                               }));
      while(!read_done && uv_loop_alive(&loop)) (void)uv_run(&loop, UV_RUN_ONCE);
      assert(read_done);

      // A second authenticated connection sees the SAME worker journal and
      // output owner. Closing the submitting connection must not reap it.
      int next_fd = hs::connect_unix_socket(sock_path);
      assert(next_fd >= 0);
      hs::Sidecar replacement(&loop, &executor);
      assert(replacement.register_target({1, "xproc", "xp", worker_id, "bind-1", true}, "", next_fd) == 0);
      ::close(next_fd);
      assert(replacement.freeze());
      bool replacement_ready = false;
      assert(replacement.authenticate_target(1, hs::AuthCredentials{worker_id, "pal-client-1", client_priv}, [&](bool ok, std::string) {
        assert(ok);
        replacement_ready = true;
      }));
      while(!replacement_ready && uv_loop_alive(&loop)) (void)uv_run(&loop, UV_RUN_ONCE);
      assert(replacement_ready);
      hub.close_all();

      bool query_done = false;
      assert(replacement.query(1, "op-xproc-1", [&](portal::async_result<wire::QueryWire> res) {
        assert(bool(res.value) && res.value->snapshot.present);
        assert(res.value->snapshot.value.identity.session == oid);
        assert(res.value->snapshot.value.exit_status.present && res.value->snapshot.value.exit_status.value == 3);
        query_done = true;
      }));
      while(!query_done && uv_loop_alive(&loop)) (void)uv_run(&loop, UV_RUN_ONCE);
      assert(query_done);
      bool retained_read = false;
      assert(replacement.send_simple<wire::ReadOutput>(1, wire::ReadOutputWire{{replacement.epoch(1), {true, oid}, {}}, 0, 0, 4096, snapshot.proof},
                                                       [&](portal::async_result<wire::OutputReadReplyWire> res) {
                                                         assert(bool(res.value) && res.value->chunk.present &&
                                                                res.value->chunk.value.bytes == "cross-proc-ok\n");
                                                         retained_read = true;
                                                       }));
      while(!retained_read && uv_loop_alive(&loop)) (void)uv_run(&loop, UV_RUN_ONCE);
      assert(retained_read);

      bool rel_done = false;
      assert(replacement.release_output(1, oid, [&](portal::async_result<wire::ReceiptWire> res) {
        assert(bool(res.value) && !res.value->failure.present);
        rel_done = true;
      }));
      while(!rel_done && uv_loop_alive(&loop)) (void)uv_run(&loop, UV_RUN_ONCE);
      assert(rel_done);

      replacement.close_all();
    }

    executor.close();
    while(uv_loop_alive(&loop)) (void)uv_run(&loop, UV_RUN_ONCE);
  }
  assert(uv_loop_close(&loop) == 0);

  // 6. Clean SIGTERM graceful shutdown of standalone worker process
  assert(::kill(pid, SIGTERM) == 0);
  int status = 0;
  assert(::waitpid(pid, &status, 0) == pid);
  assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);

  std::error_code ec;
  std::filesystem::remove_all(tmp_dir, ec);
  return 0;
}
