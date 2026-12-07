#include "native/domain/wire_dfa.hpp"
#include <cassert>

int main() {
  using pal::shell::domain::WireDfa;

  // 1. Happy path: AwaitHello -> AwaitAuth -> Multiplexed -> monotonic requests -> Close
  {
    WireDfa dfa(1024);
    assert(dfa.state() == WireDfa::State::AwaitHello);
    assert(dfa.on_hello(32));
    assert(dfa.state() == WireDfa::State::AwaitAuth);
    assert(dfa.on_auth(true, 64));
    assert(dfa.multiplexed());
    assert(dfa.on_request(1, 128));
    assert(dfa.last_request_id() == 1);
    assert(dfa.on_request(5, 256));
    assert(dfa.last_request_id() == 5);
    assert(dfa.on_response(5, 64));
    assert(dfa.on_push(48));
    dfa.close();
    assert(dfa.closed());
    assert(!dfa.on_request(6, 16));
  }

  // 2. Request before handshake is rejected fail-closed
  {
    WireDfa dfa(1024);
    assert(!dfa.on_request(1, 16));
    assert(dfa.rejected());
    assert(!dfa.on_hello(16));
  }

  // 3. Auth failure rejects fail-closed
  {
    WireDfa dfa(1024);
    assert(dfa.on_hello(16));
    assert(!dfa.on_auth(false, 16));
    assert(dfa.rejected());
    assert(!dfa.on_auth(true, 16));
  }

  // 4. Non-monotonic request ID and oversized frame reject fail-closed
  {
    WireDfa dfa(256);
    assert(dfa.on_hello(16));
    assert(dfa.on_auth(true, 16));
    assert(dfa.on_request(10, 64));
    assert(!dfa.on_request(10, 64));
    assert(dfa.rejected());
  }
  {
    WireDfa dfa(256);
    assert(dfa.on_hello(16));
    assert(dfa.on_auth(true, 16));
    assert(!dfa.on_request(1, 257));
    assert(dfa.rejected());
  }
  {
    WireDfa grant;
    assert(grant.on_grant(128));
    assert(!grant.multiplexed());
    assert(!grant.on_request(1, 32));
    assert(grant.rejected());
  }
  {
    WireDfa grant;
    assert(grant.on_grant(128));
    assert(!grant.on_grant(128));
    assert(grant.rejected());
  }
  return 0;
}
