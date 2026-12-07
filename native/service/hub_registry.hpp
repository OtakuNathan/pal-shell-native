#pragma once
#include "native/domain/hub_registry.hpp"
#include <cstdint>
#include <lease/lease.hpp>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pal::shell::service::hub_registry {
struct TargetEntry {
  std::int64_t target = 0;
  std::string name;
  std::string shortcut;
  std::string worker_id;
  std::string binding;
  bool direct_local_unix = false;
};

struct ResolveReply {
  bool ok = false;
  std::int64_t target = 0;
  std::string target_name;
  std::string worker_id;
  std::string binding;
  std::string error_code;
  std::string error_message;
};

inline std::string json_quote(std::string_view text) {
  std::string out;
  out.reserve(text.size() + 2);
  out.push_back('"');
  for(unsigned char ch : text) {
    if(ch == '"' || ch == '\\') {
      out.push_back('\\');
      out.push_back(static_cast<char>(ch));
    } else if(ch == '\n') {
      out.append("\\n");
    } else if(ch == '\r') {
      out.append("\\r");
    } else if(ch == '\t') {
      out.append("\\t");
    } else {
      out.push_back(static_cast<char>(ch));
    }
  }
  out.push_back('"');
  return out;
}

inline bool ascii_decimal(std::string_view s) noexcept {
  if(s.empty()) return false;
  for(unsigned char ch : s) {
    if(ch < '0' || ch > '9') return false;
  }
  return true;
}

class Service {
  struct State {
    domain::HubRegistryLifecycle lifecycle{};
    std::map<std::int64_t, TargetEntry> targets;
    std::set<std::string> shortcuts;
    std::optional<std::int64_t> local_privilege_target;
  };

  std::unique_ptr<State> state_;
  lease::access::exclusive_access<State> owner_;

  static ResolveReply ok_reply(TargetEntry const& t) { return {true, t.target, t.name, t.worker_id, t.binding, {}, {}}; }

public:
  Service() : state_(std::make_unique<State>()), owner_(lease::access::make_rw(*state_)) {}
  Service(Service const&) = delete;
  Service& operator=(Service const&) = delete;

  // Return codes: 0=ok, 1=invalid_state, 2=invalid_target, 3=duplicate_target, 4=duplicate_shortcut
  int add_target(TargetEntry entry) {
    return owner_.write([&](State& s) -> int {
      if(s.lifecycle.state() != domain::HubRegistryLifecycle::State::Configuring) return 1;
      if(entry.target <= 0 || entry.binding.empty()) return 2;
      if(s.targets.contains(entry.target)) return 3;
      if(!entry.shortcut.empty() && s.shortcuts.contains(entry.shortcut)) return 4;
      if(!s.lifecycle.add_target()) return 1;
      if(!entry.shortcut.empty()) s.shortcuts.insert(entry.shortcut);
      const auto id = entry.target;
      s.targets.emplace(id, std::move(entry));
      return 0;
    });
  }

  int upsert_target(TargetEntry entry) {
    return owner_.write([&](State& s) -> int {
      if(entry.target <= 0 || entry.binding.empty()) return 2;
      if(s.lifecycle.state() == domain::HubRegistryLifecycle::State::Configuring) {
        if(!s.lifecycle.add_target()) return 1;
      } else if(s.lifecycle.open()) {
        if(!s.lifecycle.upsert_target()) return 1;
      } else {
        return 1;
      }
      auto existing = s.targets.find(entry.target);
      if(existing != s.targets.end() && !existing->second.shortcut.empty()) { s.shortcuts.erase(existing->second.shortcut); }
      if(!entry.shortcut.empty()) s.shortcuts.insert(entry.shortcut);
      const auto id = entry.target;
      s.targets.insert_or_assign(id, std::move(entry));
      return 0;
    });
  }

  // Return codes: 0=ok, 1=invalid_state, 2=invalid_id, 3=not_direct_local_unix
  int set_local_privilege_target(std::int64_t target_id) {
    return owner_.write([&](State& s) -> int {
      if(s.lifecycle.state() != domain::HubRegistryLifecycle::State::Configuring) return 1;
      if(target_id <= 0) return 2;
      auto it = s.targets.find(target_id);
      if(it == s.targets.end() || !it->second.direct_local_unix) return 3;
      s.local_privilege_target = target_id;
      return 0;
    });
  }

  bool freeze() noexcept {
    return owner_.write([](State& s) noexcept { return s.lifecycle.freeze(); });
  }

  bool begin_dispatch() noexcept {
    return owner_.write([](State& s) noexcept { return s.lifecycle.begin_dispatch(); });
  }

  bool end_dispatch() noexcept {
    return owner_.write([](State& s) noexcept { return s.lifecycle.end_dispatch(); });
  }

  bool begin_close() noexcept {
    return owner_.write([](State& s) noexcept {
      if(s.lifecycle.closed()) return true;
      return s.lifecycle.begin_close();
    });
  }

  bool finish_close() noexcept {
    return owner_.write([](State& s) noexcept {
      if(s.lifecycle.closed()) return true;
      return s.lifecycle.finish_close();
    });
  }

  bool closed() const noexcept {
    return owner_.borrow_ro().read([](State const& s) noexcept { return s.lifecycle.closed(); });
  }

  std::uint32_t active() const noexcept {
    return owner_.borrow_ro().read([](State const& s) noexcept { return s.lifecycle.active(); });
  }

  std::optional<std::int64_t> local_privilege_target() const noexcept {
    return owner_.borrow_ro().read([](State const& s) noexcept { return s.local_privilege_target; });
  }

  ResolveReply resolve_id(std::int64_t id) const {
    return owner_.borrow_ro().read([&](State const& s) -> ResolveReply {
      auto it = s.targets.find(id);
      if(it == s.targets.end()) {
        return {false, 0, {}, {}, {}, "invalid_target", "Target is not configured. Use an exact name, shortcut or JSON integer ID from list_targets."};
      }
      return ok_reply(it->second);
    });
  }

  ResolveReply resolve_alias(std::string alias) const {
    return owner_.borrow_ro().read([&](State const& s) -> ResolveReply {
      if(alias.empty()) {
        return {false, 0, {}, {}, {}, "invalid_target", "Target is not configured. Use an exact name, shortcut or JSON integer ID from list_targets."};
      }
      const bool numeric = ascii_decimal(alias);
      std::vector<TargetEntry const*> matches;
      TargetEntry const* numeric_hint = nullptr;
      for(auto const& [id, entry] : s.targets) {
        if(alias == entry.name || (!entry.shortcut.empty() && alias == entry.shortcut)) {
          matches.push_back(&entry);
        } else if(numeric && alias == std::to_string(id)) {
          numeric_hint = &entry;
        }
      }
      if(matches.size() == 1) return ok_reply(*matches[0]);
      if(matches.empty() && numeric_hint != nullptr) {
        return {false,
                0,
                {},
                {},
                {},
                "invalid_target",
                "Target ID " + std::to_string(numeric_hint->target) + " was supplied as a string. Pass the JSON integer " +
                    std::to_string(numeric_hint->target) + " or exact name " + json_quote(numeric_hint->name) + "."};
      }
      if(matches.size() > 1) return {false, 0, {}, {}, {}, "ambiguous_target", "Target alias is ambiguous"};
      return {false, 0, {}, {}, {}, "invalid_target", "Target is not configured. Use an exact name, shortcut or JSON integer ID from list_targets."};
    });
  }

  ResolveReply resolve_local_privilege() const {
    return owner_.borrow_ro().read([&](State const& s) -> ResolveReply {
      if(!s.local_privilege_target) { return {false, 0, {}, {}, {}, "privilege_unconfigured", "Local privilege requires a configured same-machine worker"}; }
      auto it = s.targets.find(*s.local_privilege_target);
      if(it == s.targets.end()) { return {false, 0, {}, {}, {}, "privilege_unconfigured", "Local privilege requires a configured same-machine worker"}; }
      return ok_reply(it->second);
    });
  }

  bool verify_binding(std::int64_t target_id, std::string binding) const {
    return owner_.borrow_ro().read([&](State const& s) -> bool {
      auto it = s.targets.find(target_id);
      if(it == s.targets.end()) return false;
      return binding.empty() || it->second.binding == binding;
    });
  }
};
} // namespace pal::shell::service::hub_registry
