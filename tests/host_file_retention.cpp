#include "native/service/host_file_retention.hpp"
#include <cassert>

using namespace pal::shell;
namespace retention = service::host_file_retention;

int main() {
  // 1. Pure Jacquard HostFileScopeLifecycle tests
  {
    domain::HostFileScopeLifecycle lc;
    assert(!lc.closed() && lc.revision() == 0 && lc.acked() == -1 && lc.dirty());
    assert(!lc.commit());
    assert(!lc.discard());
    assert(!lc.retire_result());
    assert(lc.stage() && lc.pending() == 1 && lc.revision() == 1);
    assert(lc.commit() && lc.pending() == 0 && lc.live() == 1 && lc.revision() == 2);
    assert(lc.ack_sync(2) && !lc.dirty());
    assert(!lc.ack_sync(3));
    assert(lc.retire_result() && lc.live() == 0 && lc.revision() == 3 && lc.dirty());
    assert(lc.close_scope() && lc.closed() && lc.revision() == 4);
    assert(!lc.stage() && !lc.commit());
    assert(lc.ack_sync(4) && !lc.dirty());
  }

  // 2. HostFileRetention service tests
  retention::Service svc;
  assert(!svc.has_work());
  auto s1 = svc.open_scope("k1", "scope-1", 1, "box", "w1", "b1", "ep1", "life-1");
  assert(s1 == "scope-1");
  auto rev = svc.begin_call("k1", "op-1", "call-1", "turn-1");
  assert(rev == 1 && svc.has_work());
  assert(svc.commit("scope-1", "op-1", "res-1", "{\"kind\":\"file\"}") == 0);
  // Idempotent commit succeeds
  assert(svc.commit("scope-1", "op-1", "res-1", "{\"kind\":\"file\"}") == 0);
  // Mutated manifest rejected as immutable
  assert(svc.commit("scope-1", "op-1", "res-1", "{\"kind\":\"other\"}") == 2);
  // Unknown op rejected as not pending
  assert(svc.commit("scope-1", "op-missing", "res-2", "{}") == 3);
  assert(!svc.has_work());

  auto view = svc.scope_view("k1");
  assert(view.present && view.needs_sync && view.revision == 2 && view.live.size() == 1);
  assert(svc.confirm_sync("k1", 2));
  assert(!svc.scope_view("k1").needs_sync);

  // Close scope -> clears live & pending, bumps revision
  auto closed_dirty = svc.retire_scopes(true, "life-1");
  assert(closed_dirty.size() == 1 && closed_dirty[0] == "k1");
  assert(svc.scope_view("k1").closed && svc.scope_view("k1").live.empty());
  assert(svc.commit("scope-1", "op-1", "res-3", "{}") == 1);

  // Opening same key after clean close migrates old key to :retired:scope-1
  auto s2 = svc.open_scope("k1", "scope-2", 1, "box", "w1", "b1", "ep1", "life-1");
  assert(s2 == "scope-2");
  assert(svc.scope_view("k1:retired:scope-1").present);
  assert(svc.call_info("call-1").key == "k1:retired:scope-1");

  // Snapshot & restore resets acked to -1
  auto snap = svc.snapshot_all();
  retention::Service restored;
  restored.restore_all(std::move(snap));
  assert(restored.scope_view("k1").present && restored.scope_view("k1").acked == -1);
  assert(restored.scope_view("k1").needs_sync);
  return 0;
}
