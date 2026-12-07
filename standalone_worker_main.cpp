#ifndef _WIN32
#include "native/service/standalone_worker.hpp"
#include <array>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace {
namespace sw = pal::shell::service::standalone_worker;
namespace auth = pal::shell::contract::auth_wire;

struct Server {
  uv_loop_t loop{};
  std::unique_ptr<flux_foundry::uv_executor> executor;
  uv_pipe_t listener{};
  uv_signal_t sigint{};
  uv_signal_t sigterm{};
  std::string socket_path;
  std::string epoch;
  std::string output_dir;
  std::string snapshot_key;
  sw::AuthPolicy auth_policy{};
  std::unique_ptr<sw::Worker> worker;
  bool stopping = false;
  bool listener_ready = false, signals_ready = false;
  std::optional<std::pair<dev_t, ino_t>> endpoint_identity;

  void shutdown() noexcept {
    if(stopping) return;
    stopping = true;
    if(signals_ready) {
      uv_signal_stop(&sigint);
      uv_signal_stop(&sigterm);
      if(!uv_is_closing(reinterpret_cast<uv_handle_t*>(&sigint))) uv_close(reinterpret_cast<uv_handle_t*>(&sigint), nullptr);
      if(!uv_is_closing(reinterpret_cast<uv_handle_t*>(&sigterm))) uv_close(reinterpret_cast<uv_handle_t*>(&sigterm), nullptr);
    }
    if(listener_ready && !uv_is_closing(reinterpret_cast<uv_handle_t*>(&listener))) uv_close(reinterpret_cast<uv_handle_t*>(&listener), nullptr);
    uv_stop(&loop);
  }
};

void on_signal(uv_signal_t* handle, int) noexcept {
  auto* srv = static_cast<Server*>(handle->data);
  if(srv) srv->shutdown();
}

void on_connection(uv_stream_t* server_stream, int status) noexcept {
  auto* srv = static_cast<Server*>(server_stream->data);
  if(!srv || srv->stopping || status < 0) return;

  auto* temp = new(std::nothrow) uv_pipe_t{};
  if(!temp) return;
  if(uv_pipe_init(&srv->loop, temp, 0) != 0) {
    delete temp;
    return;
  }
  if(uv_accept(server_stream, reinterpret_cast<uv_stream_t*>(temp)) != 0) {
    uv_close(reinterpret_cast<uv_handle_t*>(temp), [](uv_handle_t* h) noexcept { delete reinterpret_cast<uv_pipe_t*>(h); });
    return;
  }
  uv_os_fd_t raw_fd = -1;
  int dup_fd = -1;
  if(uv_fileno(reinterpret_cast<uv_handle_t*>(temp), &raw_fd) == 0 && raw_fd >= 0) { dup_fd = ::fcntl(raw_fd, F_DUPFD_CLOEXEC, 3); }
  uv_close(reinterpret_cast<uv_handle_t*>(temp), [](uv_handle_t* h) noexcept { delete reinterpret_cast<uv_pipe_t*>(h); });
  if(dup_fd < 0) return;

  if(srv->worker) (void)srv->worker->attach(dup_fd);
  ::close(dup_fd); // Channel::Channel() dup()s the socket fd; close our temporary descriptor immediately!
}
} // namespace

int main(int argc, char** argv) {
  std::signal(SIGPIPE, SIG_IGN);
  Server srv{};
  srv.auth_policy.require_auth = true;
  for(int i = 1; i < argc; ++i) {
    const std::string_view arg(argv[i]);
    auto next = [&]() -> std::string_view { return (i + 1 < argc) ? std::string_view(argv[++i]) : std::string_view{}; };
    if(arg == "--socket") srv.socket_path = std::string(next());
    else if(arg == "--worker-id") srv.auth_policy.worker_id = std::string(next());
    else if(arg == "--epoch") srv.epoch = std::string(next());
    else if(arg == "--output-dir") srv.output_dir = std::string(next());
    else if(arg == "--client") {
      const auto spec = next();
      const auto sep = spec.find(':');
      if(sep == std::string_view::npos || sep == 0) {
        std::fprintf(stderr, "invalid --client spec (expected client_id:pubkey_hex64)\n");
        return 2;
      }
      const std::string cid(spec.substr(0, sep));
      const std::string_view pub_hex = spec.substr(sep + 1);
      std::array<std::uint8_t, 32> pub{};
      if(!auth::from_hex(pub_hex, pub.data(), pub.size())) {
        std::fprintf(stderr, "invalid Ed25519 public key hex for client %s\n", cid.c_str());
        return 2;
      }
      srv.auth_policy.authorized_clients[cid] = pub;
    } else {
      std::fprintf(stderr, "unknown argument: %.*s\n", static_cast<int>(arg.size()), arg.data());
      return 2;
    }
  }

  if(srv.socket_path.empty() || srv.auth_policy.worker_id.empty() || srv.epoch.empty() || srv.auth_policy.authorized_clients.empty()) {
    std::fprintf(stderr, "usage: pal-shell-standalone-worker --socket PATH --worker-id ID --epoch EPOCH --output-dir DIR --client ID:PUBHEX\n");
    return 2;
  }
#ifdef PAL_SHELL_HAS_OPENSSL
  auto key_hex = auth::random_nonce_hex();
  if(!key_hex) return 1;
  srv.snapshot_key = *key_hex;
#else
  return 1;
#endif

  const auto slash = srv.socket_path.find_last_of('/');
  const auto parent = slash == std::string::npos ? std::string(".") : slash == 0 ? std::string("/") : srv.socket_path.substr(0, slash);
  struct stat directory{};
  if(::lstat(parent.c_str(), &directory) != 0 || !S_ISDIR(directory.st_mode) || directory.st_uid != ::getuid() || (directory.st_mode & 0077)) {
    std::fprintf(stderr, "worker endpoint directory must be private to its owner\n");
    return 1;
  }
  if(uv_loop_init(&srv.loop) != 0) return 1;
  srv.executor = std::make_unique<flux_foundry::uv_executor>(std::nothrow, &srv.loop, 512);
  if(!srv.executor || srv.executor->error() != 0) {
    (void)uv_loop_close(&srv.loop);
    return 1;
  }

  struct stat endpoint{};
  if(::lstat(srv.socket_path.c_str(), &endpoint) == 0 || errno != ENOENT) {
    std::fprintf(stderr, "worker endpoint already exists or cannot be inspected\n");
    srv.executor->close();
    while(uv_loop_alive(&srv.loop)) (void)uv_run(&srv.loop, UV_RUN_ONCE);
    srv.executor.reset();
    (void)uv_loop_close(&srv.loop);
    return 1;
  }
  srv.worker = std::make_unique<sw::Worker>(&srv.loop, srv.executor.get(), -1, srv.epoch, srv.snapshot_key,
    srv.output_dir, 8u * 1024u * 1024u, 64u * 1024u * 1024u, 4096, srv.auth_policy, false);
  if(!srv.worker->engine_ready()) {
    srv.worker.reset();
    srv.executor->close();
    while(uv_loop_alive(&srv.loop)) (void)uv_run(&srv.loop, UV_RUN_ONCE);
    srv.executor.reset();
    (void)uv_loop_close(&srv.loop);
    return 1;
  }
  const mode_t old_umask = ::umask(0077);
  bool ok = (uv_pipe_init(&srv.loop, &srv.listener, 0) == 0);
  srv.listener_ready = ok;
  srv.listener.data = &srv;
  if(ok) ok = (uv_pipe_bind(&srv.listener, srv.socket_path.c_str()) == 0);
  ::umask(old_umask);
  if(ok) {
    struct stat created{};
    ok = ::lstat(srv.socket_path.c_str(), &created) == 0 && S_ISSOCK(created.st_mode);
    if(ok) {
      srv.endpoint_identity = std::pair{created.st_dev, created.st_ino};
      ok = ::chmod(srv.socket_path.c_str(), 0600) == 0;
    }
  }
  if(ok) ok = (uv_listen(reinterpret_cast<uv_stream_t*>(&srv.listener), 16, on_connection) == 0);

  if(ok) {
    uv_signal_init(&srv.loop, &srv.sigint);
    uv_signal_init(&srv.loop, &srv.sigterm);
    srv.signals_ready = true;
    srv.sigint.data = &srv;
    srv.sigterm.data = &srv;
    uv_signal_start(&srv.sigint, on_signal, SIGINT);
    uv_signal_start(&srv.sigterm, on_signal, SIGTERM);
    while(!srv.stopping && uv_loop_alive(&srv.loop)) (void)uv_run(&srv.loop, UV_RUN_ONCE);
    srv.worker->stop_and_join();
    srv.worker.reset();
    if(srv.executor) srv.executor->close();
    while(uv_loop_alive(&srv.loop)) (void)uv_run(&srv.loop, UV_RUN_ONCE);
  } else {
    std::fprintf(stderr, "failed to listen on %s\n", srv.socket_path.c_str());
    srv.shutdown();
    srv.worker->stop_and_join();
    srv.worker.reset();
    if(srv.executor) srv.executor->close();
    while(uv_loop_alive(&srv.loop)) (void)uv_run(&srv.loop, UV_RUN_ONCE);
  }

  srv.worker.reset();
  srv.executor.reset();
  (void)uv_loop_close(&srv.loop);
  struct stat remaining{};
  if(srv.endpoint_identity && ::lstat(srv.socket_path.c_str(), &remaining) == 0 &&
     *srv.endpoint_identity == std::pair{remaining.st_dev, remaining.st_ino}) (void)::unlink(srv.socket_path.c_str());
  return ok ? 0 : 1;
}
#else
int main() { return 1; }
#endif
