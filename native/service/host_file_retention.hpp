#pragma once
#include "native/domain/host_file_scope.hpp"
#include <lease/lease.hpp>
#include <algorithm>
#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace pal::shell::service::host_file_retention {

struct LiveItem {
  std::string operation_id;
  std::string manifest_json;
  bool operator==(LiveItem const&) const noexcept = default;
};

struct UnresolvedItem {
  std::string action;
  std::string call_id;
};

struct CallRecord {
  std::string key;
  std::string operation_id;
  std::string turn;
};

struct ScopeView {
  bool present = false;
  bool needs_sync = false;
  std::string key;
  std::string scope;
  std::int64_t target = 0;
  std::string target_name;
  std::string worker_id;
  std::string binding;
  std::string epoch;
  std::string lifetime;
  std::int64_t revision = 0;
  std::int64_t acked = -1;
  bool closed = false;
  std::map<std::string, LiveItem> live;
  std::vector<std::string> pending;
  std::map<std::string, UnresolvedItem> unresolved;
  bool has_visible = false;
  std::vector<std::string> visible;
  std::vector<std::string> garbage;
  std::vector<std::string> receipt_releases;
};

struct ReleaseLists {
  std::vector<std::string> garbage;
  std::vector<std::string> receipt_releases;
};

struct Snapshot {
  std::vector<ScopeView> scopes;
  std::map<std::string, CallRecord> calls;
};

class Service {
  struct Scope {
    std::string scope;
    std::int64_t target = 0;
    std::string target_name;
    std::string worker_id;
    std::string binding;
    std::string epoch;
    std::string lifetime;
    domain::HostFileScopeLifecycle lifecycle;
    std::map<std::string, LiveItem> live;
    std::vector<std::string> pending;
    std::map<std::string, UnresolvedItem> unresolved;
    std::optional<std::vector<std::string>> visible;
    std::vector<std::string> garbage;
    std::vector<std::string> receipt_releases;

    ScopeView view(std::string key) const {
      ScopeView out;
      out.present = true;
      out.needs_sync = lifecycle.dirty();
      out.key = std::move(key);
      out.scope = scope;
      out.target = target;
      out.target_name = target_name;
      out.worker_id = worker_id;
      out.binding = binding;
      out.epoch = epoch;
      out.lifetime = lifetime;
      out.revision = lifecycle.revision();
      out.acked = lifecycle.acked();
      out.closed = lifecycle.closed();
      out.live = live;
      out.pending = pending;
      out.unresolved = unresolved;
      out.has_visible = visible.has_value();
      if(visible) out.visible = *visible;
      out.garbage = garbage;
      out.receipt_releases = receipt_releases;
      return out;
    }
  };

  struct Inventory {
    std::map<std::string, Scope> scopes;
    std::map<std::string, CallRecord> calls;
  };
  Inventory state_;
  lease::access::exclusive_access<Inventory> owner_{lease::access::make_rw(state_)};

  static bool set_visible_impl(Scope& s, bool has_visible, std::vector<std::string> visible) {
    if(has_visible) std::sort(visible.begin(), visible.end());
    std::optional<std::vector<std::string>> next = has_visible ? std::optional<std::vector<std::string>>(std::move(visible)) : std::nullopt;
    if(s.visible == next) return false;
    s.visible = std::move(next);
    (void)s.lifecycle.update_visible();
    return true;
  }

public:
  Service() = default;
  Service(Service const&) = delete;
  Service& operator=(Service const&) = delete;

  bool has_work() const noexcept {
    return owner_.borrow_ro().read([](Inventory const& inv) noexcept {
      for(auto const& [k, s] : inv.scopes) {
        if(!s.unresolved.empty() || !s.pending.empty()) return true;
      }
      return false;
    });
  }

  std::vector<std::string> dirty_keys() const {
    return owner_.borrow_ro().read([](Inventory const& inv) {
      std::vector<std::string> out;
      for(auto const& [k, s] : inv.scopes) {
        if(s.lifecycle.dirty() || !s.garbage.empty() || !s.receipt_releases.empty()) out.push_back(k);
      }
      return out;
    });
  }

  std::string open_scope(std::string key, std::string scope_id, std::int64_t target, std::string target_name, std::string worker_id, std::string binding,
                         std::string epoch, std::string lifetime) {
    return owner_.write([&](Inventory& inv) -> std::string {
      auto found = inv.scopes.find(key);
      if(found != inv.scopes.end()) {
        if(found->second.lifecycle.closed() && found->second.unresolved.empty()) {
          std::string retired_key = key + ":retired:" + found->second.scope;
          Scope old = std::move(found->second);
          inv.scopes.erase(found);
          inv.scopes.emplace(retired_key, std::move(old));
          for(auto& [cid, call] : inv.calls) {
            if(call.key == key) call.key = retired_key;
          }
        } else {
          return found->second.scope;
        }
      }
      Scope fresh;
      fresh.scope = scope_id;
      fresh.target = target;
      fresh.target_name = std::move(target_name);
      fresh.worker_id = std::move(worker_id);
      fresh.binding = std::move(binding);
      fresh.epoch = std::move(epoch);
      fresh.lifetime = std::move(lifetime);
      inv.scopes.emplace(std::move(key), std::move(fresh));
      return scope_id;
    });
  }

  std::vector<std::string> set_visible_for_lifetime(std::string lifetime, bool has_visible, std::vector<std::string> visible) {
    return owner_.write([&](Inventory& inv) {
      std::vector<std::string> dirty;
      for(auto& [k, s] : inv.scopes) {
        if(s.lifetime == lifetime && !s.lifecycle.closed()) {
          if(set_visible_impl(s, has_visible, visible)) dirty.push_back(k);
        }
      }
      return dirty;
    });
  }

  bool set_visible_for_scope(std::string key, bool has_visible, std::vector<std::string> visible) {
    return owner_.write([&](Inventory& inv) {
      auto found = inv.scopes.find(key);
      if(found == inv.scopes.end()) return false;
      return set_visible_impl(found->second, has_visible, std::move(visible));
    });
  }

  std::string first_unresolved(std::string key) const {
    return owner_.borrow_ro().read([&](Inventory const& inv) -> std::string {
      auto found = inv.scopes.find(key);
      if(found == inv.scopes.end() || found->second.unresolved.empty()) return {};
      return found->second.unresolved.begin()->first;
    });
  }

  bool mark_unresolved(std::string key, std::string oid, std::string action, std::string call_id) {
    return owner_.write([&](Inventory& inv) {
      auto found = inv.scopes.find(key);
      if(found == inv.scopes.end()) return false;
      found->second.unresolved[std::move(oid)] = {std::move(action), std::move(call_id)};
      return true;
    });
  }

  bool clear_unresolved(std::string key, std::string oid, bool drop_pending) {
    return owner_.write([&](Inventory& inv) {
      auto found = inv.scopes.find(key);
      if(found == inv.scopes.end()) return false;
      found->second.unresolved.erase(oid);
      if(drop_pending) {
        auto& pend = found->second.pending;
        auto it = std::find(pend.begin(), pend.end(), oid);
        if(it != pend.end()) {
          pend.erase(it);
          (void)found->second.lifecycle.discard();
        }
      }
      return true;
    });
  }

  std::int64_t begin_call(std::string key, std::string oid, std::string call_id, std::string turn) {
    return owner_.write([&](Inventory& inv) -> std::int64_t {
      auto found = inv.scopes.find(key);
      if(found == inv.scopes.end()) return -1;
      if(!found->second.lifecycle.stage()) return -1;
      found->second.pending.push_back(oid);
      inv.calls[std::move(call_id)] = {std::move(key), std::move(oid), std::move(turn)};
      return found->second.lifecycle.revision();
    });
  }

  std::int64_t scope_revision(std::string key) const noexcept {
    return owner_.borrow_ro().read([&](Inventory const& inv) noexcept -> std::int64_t {
      auto found = inv.scopes.find(key);
      return found == inv.scopes.end() ? -1 : found->second.lifecycle.revision();
    });
  }

  // 0 = ok, 1 = no active scope, 2 = immutable conflict, 3 = not pending
  int commit(std::string scope_id, std::string oid, std::string result_id, std::string manifest_json) {
    return owner_.write([&](Inventory& inv) -> int {
      Scope* target = nullptr;
      for(auto& [k, s] : inv.scopes) {
        if(s.scope == scope_id) {
          target = &s;
          break;
        }
      }
      if(!target || target->lifecycle.closed()) return 1;
      LiveItem item{oid, std::move(manifest_json)};
      auto existing = target->live.find(result_id);
      if(existing != target->live.end()) { return existing->second == item ? 0 : 2; }
      auto it = std::find(target->pending.begin(), target->pending.end(), oid);
      if(it == target->pending.end()) return 3;
      if(!target->lifecycle.commit()) return 3;
      target->pending.erase(it);
      target->live.emplace(std::move(result_id), std::move(item));
      return 0;
    });
  }

  std::string discard_call(std::string call_id) {
    return owner_.write([&](Inventory& inv) -> std::string {
      auto call_it = inv.calls.find(call_id);
      if(call_it == inv.calls.end()) return {};
      auto scope_it = inv.scopes.find(call_it->second.key);
      if(scope_it == inv.scopes.end()) return {};
      auto& pend = scope_it->second.pending;
      auto it = std::find(pend.begin(), pend.end(), call_it->second.operation_id);
      if(it == pend.end()) return {};
      pend.erase(it);
      (void)scope_it->second.lifecycle.discard();
      return call_it->second.key;
    });
  }

  CallRecord call_info(std::string call_id) const {
    return owner_.borrow_ro().read([&](Inventory const& inv) -> CallRecord {
      auto found = inv.calls.find(call_id);
      return found == inv.calls.end() ? CallRecord{} : found->second;
    });
  }

  std::vector<std::string> retire_results_for_lifetime(std::string lifetime, std::vector<std::string> result_ids) {
    return owner_.write([&](Inventory& inv) {
      std::vector<std::string> dirty;
      for(auto& [k, s] : inv.scopes) {
        if(s.lifetime != lifetime) continue;
        bool changed = false;
        for(auto const& rid : result_ids) {
          if(s.live.erase(rid) > 0) changed = true;
        }
        if(changed) {
          s.lifecycle.force_revision_bump(s.pending.size(), s.live.size());
          dirty.push_back(k);
        }
      }
      return dirty;
    });
  }

  std::vector<std::string> retire_result_globally(std::string result_id, std::string scope_filter) {
    return owner_.write([&](Inventory& inv) {
      std::vector<std::string> dirty;
      for(auto& [k, s] : inv.scopes) {
        if(!scope_filter.empty() && s.scope != scope_filter) continue;
        if(s.live.erase(result_id) > 0) {
          (void)s.lifecycle.retire_result();
          dirty.push_back(k);
        }
      }
      return dirty;
    });
  }

  std::vector<std::string> retire_scopes(bool has_lifetime, std::string lifetime) {
    return owner_.write([&](Inventory& inv) {
      std::vector<std::string> dirty;
      for(auto& [k, s] : inv.scopes) {
        if(s.lifecycle.closed()) continue;
        if(has_lifetime && s.lifetime != lifetime) continue;
        if(s.lifecycle.close_scope()) {
          s.live.clear();
          s.pending.clear();
          dirty.push_back(k);
        }
      }
      return dirty;
    });
  }

  void add_garbage(std::string key, std::string blob) {
    owner_.write([&](Inventory& inv) {
      auto found = inv.scopes.find(key);
      if(found == inv.scopes.end()) return;
      auto& g = found->second.garbage;
      if(std::find(g.begin(), g.end(), blob) == g.end()) g.push_back(std::move(blob));
    });
  }

  void remove_garbage(std::string key, std::string blob) {
    owner_.write([&](Inventory& inv) {
      auto found = inv.scopes.find(key);
      if(found == inv.scopes.end()) return;
      auto& g = found->second.garbage;
      auto it = std::find(g.begin(), g.end(), blob);
      if(it != g.end()) g.erase(it);
    });
  }

  void add_receipt_release(std::string key, std::string oid) {
    owner_.write([&](Inventory& inv) {
      auto found = inv.scopes.find(key);
      if(found == inv.scopes.end()) return;
      auto& r = found->second.receipt_releases;
      if(std::find(r.begin(), r.end(), oid) == r.end()) r.push_back(std::move(oid));
    });
  }

  void remove_receipt_release(std::string key, std::string oid) {
    owner_.write([&](Inventory& inv) {
      auto found = inv.scopes.find(key);
      if(found == inv.scopes.end()) return;
      auto& r = found->second.receipt_releases;
      auto it = std::find(r.begin(), r.end(), oid);
      if(it != r.end()) r.erase(it);
    });
  }

  ReleaseLists pending_releases(std::string key) const {
    return owner_.borrow_ro().read([&](Inventory const& inv) -> ReleaseLists {
      auto found = inv.scopes.find(key);
      if(found == inv.scopes.end()) return {};
      return {found->second.garbage, found->second.receipt_releases};
    });
  }

  ScopeView scope_view(std::string key) const {
    return owner_.borrow_ro().read([&](Inventory const& inv) -> ScopeView {
      auto found = inv.scopes.find(key);
      if(found == inv.scopes.end()) return {};
      return found->second.view(found->first);
    });
  }

  bool confirm_sync(std::string key, std::int64_t revision) {
    return owner_.write([&](Inventory& inv) {
      auto found = inv.scopes.find(key);
      if(found == inv.scopes.end()) return false;
      return found->second.lifecycle.ack_sync(revision);
    });
  }

  std::vector<std::string> reconcile_history(std::vector<std::string> present_ids) {
    std::set<std::string> keep(present_ids.begin(), present_ids.end());
    return owner_.write([&](Inventory& inv) {
      std::vector<std::string> dirty;
      for(auto& [k, s] : inv.scopes) {
        for(auto it = s.live.begin(); it != s.live.end();) {
          if(!keep.contains(it->first)) it = s.live.erase(it);
          else ++it;
        }
        std::vector<std::string> kept_pending;
        for(auto const& oid : s.pending) {
          if(s.unresolved.contains(oid)) kept_pending.push_back(oid);
        }
        s.pending = std::move(kept_pending);
        s.lifecycle.force_revision_bump(s.pending.size(), s.live.size());
        dirty.push_back(k);
      }
      return dirty;
    });
  }

  Snapshot snapshot_all() const {
    return owner_.borrow_ro().read([](Inventory const& inv) {
      Snapshot out;
      out.scopes.reserve(inv.scopes.size());
      for(auto const& [k, s] : inv.scopes) out.scopes.push_back(s.view(k));
      out.calls = inv.calls;
      return out;
    });
  }

  void restore_all(Snapshot snap) {
    owner_.write([&](Inventory& inv) {
      inv.scopes.clear();
      inv.calls = std::move(snap.calls);
      for(auto& item : snap.scopes) {
        Scope s;
        s.scope = std::move(item.scope);
        s.target = item.target;
        s.target_name = std::move(item.target_name);
        s.worker_id = std::move(item.worker_id);
        s.binding = std::move(item.binding);
        s.epoch = std::move(item.epoch);
        s.lifetime = std::move(item.lifetime);
        s.live = std::move(item.live);
        s.pending = std::move(item.pending);
        s.unresolved = std::move(item.unresolved);
        if(item.has_visible) s.visible = std::move(item.visible);
        s.garbage = std::move(item.garbage);
        s.receipt_releases = std::move(item.receipt_releases);
        s.lifecycle.restore_counts(item.revision, s.pending.size(), s.live.size(), item.closed);
        inv.scopes.emplace(std::move(item.key), std::move(s));
      }
    });
  }
};
} // namespace pal::shell::service::host_file_retention
