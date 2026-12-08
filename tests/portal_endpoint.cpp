#include "native/service/portal_endpoint.hpp"
#include <cassert>
#include <chrono>
#include <sys/socket.h>
#include <unistd.h>

namespace ep = pal::shell::service::portal_endpoint;
namespace auth = pal::shell::contract::auth_wire;
namespace wire = pal::shell::contract::wire_projection;
namespace rpc = portal::typed_rpc;

template <class Method, class Value> ep::Bytes prepare(Value value) {
  ep::Bytes bytes;
  assert(rpc::encode_request<Method>(bytes, portal::wire::limits{}, value) == rpc::errc::ok);
  return bytes;
}

int main() {
  auto kp = auth::ed25519_generate_keypair();
  assert(kp.has_value());
  auto const private_key = kp->private_key;
  auto const public_key = kp->public_key;
  ep::Server server("epoch", "snapshot-secret", "", "worker", "client", auth::to_hex(public_key.data(), public_key.size()), 4096, 8192, 64);
  assert(server.ready());
  int sockets[2];
  assert(::socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);
  assert(server.accept(sockets[0]));
  ep::Peer peer(sockets[1], "");
  ::close(sockets[0]);
  ::close(sockets[1]);
  auto until = [&](auto condition) {
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while(!condition()) {
      assert(std::chrono::steady_clock::now() < deadline);
      assert(server.drive() == 0);
      assert(peer.drive() == 0);
    }
  };
  auto authentication = peer.authenticate("worker", "client", auth::to_hex(private_key.data(), private_key.size()));
  assert(authentication);
  until([&] {
    auto replies = peer.drain();
    if(replies.empty()) return false;
    assert(replies.size() == 1 && replies[0].id == authentication && replies[0].error.empty());
    return true;
  });
  // The previous protocol cannot acquire an authenticated connection.
  {
    int incompatible[2];
    assert(::socketpair(AF_UNIX, SOCK_STREAM, 0, incompatible) == 0);
    assert(server.accept(incompatible[0]));
    ep::Peer old(incompatible[1], "");
    ::close(incompatible[0]);
    ::close(incompatible[1]);
    auto rejected = old.submit(prepare<auth::Hello>(auth::HelloWire{3}));
    assert(rejected);
    until([&] {
      assert(old.drive() == 0);
      auto replies = old.drain();
      if(replies.empty()) return false;
      assert(replies.size() == 1 && replies[0].id == rejected && replies[0].error == "transport_lost");
      return true;
    });
    assert(!old.connected());
    assert(old.close_endpoint() == 0);
    assert(server.index(0, {}, 0, {}, {}, false).number == 0);
  }
  auto cancelled = peer.submit(prepare<wire::ReadEvents>(wire::EventCursorWire{"epoch", 0, 30}));
  assert(cancelled && peer.cancel_request(cancelled));
  auto query = peer.submit(prepare<wire::Query>(wire::OperationWire{"epoch", "unknown"}));
  assert(query);
  until([&] {
    auto replies = peer.drain();
    if(replies.empty()) return false;
    assert(replies.size() == 1 && replies[0].id == query && replies[0].error.empty());
    return true;
  });
  assert(peer.connected());
  until([&] {
    (void)peer.drain();
    return peer.pending() == 0;
  });
  assert(peer.drain().empty());
  // Abandoned calls retain bounded native capacity until their physical return.
  for(unsigned i = 0; i < 32; ++i) {
    auto id = peer.submit(prepare<wire::ReadEvents>(wire::EventCursorWire{"epoch", 0, 30000}));
    assert(id && peer.cancel_request(id));
  }
  assert(!peer.submit(prepare<wire::Query>(wire::OperationWire{"epoch", "not-sent"})));
  assert(peer.close_endpoint() == 0);
  assert(peer.pending() == 0);
  assert(server.close_endpoint() == 0);
}
