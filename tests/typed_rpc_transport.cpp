#include "native/contract/service_wire.hpp"
#include "native/domain/rpc_channel.hpp"
#include "native/service/typed_rpc_transport.hpp"
#include <cassert>
#include <sys/socket.h>
#include <unistd.h>

using namespace pal::shell;
namespace wire = contract::wire_projection;
namespace trpc = service::typed_rpc_transport;
namespace w = portal::wire;
namespace rpc = portal::typed_rpc;

namespace {
bool send_all(int fd, std::uint8_t const* data, std::size_t size) noexcept {
  while(size) {
    auto n = ::send(fd, data, size, 0);
    if(n < 0 && errno == EINTR) continue;
    if(n <= 0) return false;
    data += n;
    size -= static_cast<std::size_t>(n);
  }
  return true;
}

bool recv_all(int fd, std::uint8_t* data, std::size_t size) noexcept {
  while(size) {
    auto n = ::recv(fd, data, size, 0);
    if(n < 0 && errno == EINTR) continue;
    if(n <= 0) return false;
    data += n;
    size -= static_cast<std::size_t>(n);
  }
  return true;
}

std::pair<std::uint64_t, w::bytes> recv_frame(int fd) {
  std::uint8_t hdr[4]{};
  assert(recv_all(fd, hdr, 4));
  std::uint32_t len = 0;
  for(auto b : hdr) len = (len << 8) | b;
  assert(len >= 8);
  std::vector<std::uint8_t> buf(len);
  assert(recv_all(fd, buf.data(), len));
  std::uint64_t id = 0;
  for(unsigned i = 0; i < 8; ++i) id = (id << 8) | buf[i];
  return {id, w::bytes(buf.begin() + 8, buf.end())};
}

bool send_frame(int fd, std::uint64_t id, w::bytes body) noexcept {
  const std::uint32_t len = static_cast<std::uint32_t>(body.size() + 8);
  std::vector<std::uint8_t> out(12);
  for(unsigned i = 0; i < 4; ++i) out[i] = static_cast<std::uint8_t>(len >> ((3 - i) * 8));
  for(unsigned i = 0; i < 8; ++i) out[4 + i] = static_cast<std::uint8_t>(id >> ((7 - i) * 8));
  out.insert(out.end(), body.begin(), body.end());
  return send_all(fd, out.data(), out.size());
}
} // namespace

int main() {
  // 1. Pure Jacquard RpcChannel & RpcPending checks
  {
    domain::RpcChannelLifecycle ch;
    assert(ch.handle_init() && ch.handle_init() && ch.handle_init());
    assert(!ch.handle_init());
    assert(ch.ready() && ch.open());
    assert(ch.begin_close() && ch.closing_or_closed() && !ch.closed());
    assert(ch.handle_closed() && !ch.closed());
    assert(ch.handle_closed() && !ch.closed());
    assert(ch.handle_closed() && ch.closed());
    assert(ch.open_handles() == 0);
  }
  {
    domain::RpcPendingLifecycle p;
    assert(p.active());
    assert(!p.deliver());
    assert(p.settle() && p.settled() && !p.delivered());
    assert(!p.settle());
    assert(p.deliver() && p.delivered());
    assert(!p.deliver());
  }

  // 2. End-to-end Portal Typed RPC (shell_service.def) over FF + Lease Transport
  int pair[2]{-1, -1};
  assert(::socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0);

  rpc::router server;
  assert(server.define<wire::Observe>([](wire::SessionWire req) {
    wire::ObservationWire reply;
    reply.snapshot.present = true;
    reply.snapshot.value.identity = req;
    reply.snapshot.value.sequence = 7;
    reply.snapshot.value.watch = 2;
    reply.snapshot.value.state = 1;
    reply.snapshot.value.stdout_bytes = 42;
    return reply;
  }) == w::errc::ok);
  assert(server.define<wire::ReleaseOutput>([](wire::OutputWire) { return wire::ReceiptWire{}; }) == w::errc::ok);

  uv_loop_t loop{};
  assert(uv_loop_init(&loop) == 0);
  {
    flux_foundry::uv_executor executor(std::nothrow, &loop, 64);
    assert(executor.error() == 0);

    bool push_seen = false;
    auto on_push = [](void* ctx, w::bytes data) {
      if(data.size() == 3 && data[0] == 'e' && data[1] == 'v' && data[2] == 't') *static_cast<bool*>(ctx) = true;
    };
    auto transport = std::make_shared<trpc::Transport>(&loop, &executor, pair[0], trpc::PushRoute{&push_seen, on_push});
    assert(transport->open());

    // Direct Portal Typed RPC invocation #1: Observe
    bool got_observe = false;
    wire::SessionWire req{"epoch-1", 99};
    auto inv1 = rpc::make_direct_rpc_invocation<wire::Observe>(transport, w::limits{}, req);
    std::move(inv1).start([&](portal::async_result<wire::ObservationWire> result) {
      assert(bool(result.value));
      assert(result.value->snapshot.present);
      assert(result.value->snapshot.value.identity.epoch == "epoch-1");
      assert(result.value->snapshot.value.identity.session == 99);
      assert(result.value->snapshot.value.stdout_bytes == 42);
      got_observe = true;
    });
    assert(transport->pending_count() == 1);
    (void)uv_run(&loop, UV_RUN_NOWAIT);

    auto [id1, body1] = recv_frame(pair[1]);
    assert(id1 == 1);
    w::bytes resp1;
    assert(server.dispatch_into(body1, resp1) == w::errc::ok);
    assert(send_frame(pair[1], id1, std::move(resp1)));
    for(int i = 0; i < 4 && !got_observe; ++i) (void)uv_run(&loop, UV_RUN_NOWAIT);
    assert(got_observe && transport->pending_count() == 0);

    // Direct Portal Typed RPC invocation #2: ReleaseOutput
    bool got_release = false;
    wire::OutputWire out_req{};
    out_req.epoch = "epoch-1";
    out_req.local.present = true;
    out_req.local.value = 77;
    auto inv2 = rpc::make_direct_rpc_invocation<wire::ReleaseOutput>(transport, w::limits{}, out_req);
    std::move(inv2).start([&](portal::async_result<wire::ReceiptWire> result) {
      assert(bool(result.value));
      assert(!result.value->failure.present);
      got_release = true;
    });
    (void)uv_run(&loop, UV_RUN_NOWAIT);

    auto [id2, body2] = recv_frame(pair[1]);
    assert(id2 == 2);
    w::bytes resp2;
    assert(server.dispatch_into(body2, resp2) == w::errc::ok);
    assert(send_frame(pair[1], id2, std::move(resp2)));
    for(int i = 0; i < 4 && !got_release; ++i) (void)uv_run(&loop, UV_RUN_NOWAIT);
    assert(got_release);

    // Server push event (id == 0)
    assert(send_frame(pair[1], 0, w::bytes{'e', 'v', 't'}));
    for(int i = 0; i < 4 && !push_seen; ++i) (void)uv_run(&loop, UV_RUN_NOWAIT);
    assert(push_seen);

    transport->stop_and_join();
    transport.reset();
    executor.close();
    uv_run(&loop, UV_RUN_DEFAULT);
  }
  assert(uv_loop_close(&loop) == 0);
  ::close(pair[0]);
  ::close(pair[1]);
  return 0;
}
