#include "native/service/local_host_client.hpp"
#include <cassert>
#include <cstring>
#include <filesystem>
#include <sys/socket.h>
#include <unistd.h>

using namespace pal::shell;
namespace client = service::local_host_client;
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

bool send_frame(int fd, std::uint64_t id, w::bytes body) noexcept {
  const std::uint32_t length = static_cast<std::uint32_t>(body.size() + 8);
  std::vector<std::uint8_t> out(12);
  for(unsigned i = 0; i < 4; ++i) out[i] = static_cast<std::uint8_t>(length >> ((3 - i) * 8));
  for(unsigned i = 0; i < 8; ++i) out[4 + i] = static_cast<std::uint8_t>(id >> ((7 - i) * 8));
  out.insert(out.end(), body.begin(), body.end());
  return send_all(fd, out.data(), out.size());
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
  w::bytes body(buf.begin() + 8, buf.end());
  return {id, std::move(body)};
}

void pump(client::Service& svc) {
  for(int i = 0; i < 8; ++i) (void)svc.drive();
}
} // namespace

int main() {
  // 1. Pure Jacquard state machine checks
  {
    domain::LocalHostChannelLifecycle ch;
    assert(ch.state() == domain::LocalHostChannelLifecycle::State::Opening);
    assert(ch.attach());
    assert(ch.open());
    assert(!ch.handle_closed());
    assert(ch.fail());
    assert(ch.closing_or_joined());
    assert(!ch.joined());
    assert(ch.handle_closed());
    assert(ch.joined());
  }
  {
    domain::LocalHostClientState st(2, 3);
    assert(st.submit(false));
    assert(st.submit(false));
    assert(!st.submit(false)); // capacity 2 reached
    assert(st.submit(true));   // cleanup allowed up to cleanup_limit
    assert(!st.submit(true));
    assert(st.admitted());
    assert(st.rejected());
    assert(st.event_settled());
    assert(st.close());
    assert(!st.join(false)); // requires physical channel join
    assert(st.join(true));
    assert(st.closed());
  }

  // 2. End-to-end Portal Typed RPC roundtrip over socketpair
  char dir_tpl[] = "/tmp/pal-lhc-XXXXXX";
  char* dir_raw = ::mkdtemp(dir_tpl);
  assert(dir_raw != nullptr);
  std::string out_dir(dir_raw);

  int pair[2]{-1, -1};
  assert(::socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0);

  rpc::router router;
  assert(router.define<LocalRpcSubmit>([](LocalCommand cmd) -> std::string {
    if(cmd.operation == "bad") return "rejected by server";
    return {};
  }) == w::errc::ok);

  {
    client::Service svc(pair[0], 100, 200, out_dir);
    assert(svc.transport_status() == 0);
    assert(svc.is_open());

    // Submit accepted request #1
    LocalCommand cmd1{};
    cmd1.request = 1;
    cmd1.operation = "run";
    cmd1.shell = "/bin/bash";
    cmd1.text = "echo ok";
    auto r1 = svc.submit(std::move(cmd1), false);
    assert(r1.code == 0);
    assert(svc.inflight_count() == 1);
    assert(svc.awaiting_count() == 1);
    pump(svc);

    auto [wire_id1, req_body1] = recv_frame(pair[1]);
    assert(wire_id1 == 2);
    w::bytes resp1;
    assert(router.dispatch_into(req_body1, resp1, client::wire_limits()) == w::errc::ok);
    assert(send_frame(pair[1], wire_id1, std::move(resp1)));
    pump(svc);
    assert(svc.awaiting_count() == 0);
    assert(svc.inflight_count() == 1);

    // Send LocalEvent settling request #1 with valid session & path
    LocalEvent ev1{};
    ev1.request = 1;
    ev1.session = 105;
    ev1.output = 106;
    ev1.event_kind = "snapshot";
    ev1.status = "exited";
    ev1.has_returncode = true;
    ev1.returncode = 0;
    ev1.stdout_path = out_dir + "/out.txt";
    w::bytes ev_bytes;
    assert(w::encode_into<w::record<LocalEvent>>(ev1, ev_bytes) == w::errc::ok);
    assert(send_frame(pair[1], 0, std::move(ev_bytes)));
    pump(svc);
    assert(svc.inflight_count() == 0);

    auto drained = svc.drain();
    assert(drained.code == 0 && !drained.lost);
    assert(drained.events.size() == 1);
    assert(!drained.events[0].rejection);
    assert(drained.events[0].event.session == 105);
    assert(drained.events[0].event.status == "exited");

    // Submit rejected request #2
    LocalCommand cmd2{};
    cmd2.request = 2;
    cmd2.operation = "bad";
    auto r2 = svc.submit(std::move(cmd2), false);
    assert(r2.code == 0);
    pump(svc);
    auto [wire_id2, req_body2] = recv_frame(pair[1]);
    assert(wire_id2 == 3);
    w::bytes resp2;
    assert(router.dispatch_into(req_body2, resp2, client::wire_limits()) == w::errc::ok);
    assert(send_frame(pair[1], wire_id2, std::move(resp2)));
    pump(svc);
    assert(svc.inflight_count() == 0);
    assert(svc.awaiting_count() == 0);

    auto d2 = svc.drain();
    assert(d2.events.size() == 1);
    assert(d2.events[0].rejection);
    assert(d2.events[0].request_id == 2);
    assert(d2.events[0].error == "rejected by server");

    // Path escape triggers protocol failure & disconnect
    LocalEvent bad_ev{};
    bad_ev.request = 0;
    bad_ev.session = 105;
    bad_ev.stdout_path = "/etc/passwd";
    w::bytes bad_bytes;
    assert(w::encode_into<w::record<LocalEvent>>(bad_ev, bad_bytes) == w::errc::ok);
    assert(send_frame(pair[1], 0, std::move(bad_bytes)));
    pump(svc);
    assert(!svc.is_open());
    auto d3 = svc.drain();
    assert(d3.lost);
    assert(d3.lost_error.find("escapes") != std::string::npos);

    assert(svc.close_transport() == 0);
  }

  ::close(pair[0]);
  ::close(pair[1]);
  std::error_code ec;
  std::filesystem::remove_all(out_dir, ec);
  return 0;
}
